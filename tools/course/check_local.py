"""第六关只用独立 Redis 的 GET 次数，不把无切片 SQL 当成本地命中的充分条件。"""

import concurrent.futures
import contextlib
import http.client
import re
import time


def verify_local(
    cache,
    stage,
    port,
    path,
    auth,
    member,
    request,
    require,
    await_sql,
    sql,
    origin,
    version,
    data,
    file,
    folder,
    pid,
    env,
):
    fixed = path + "?version_id=" + version
    idle = "SELECT 1 WHERE NOT EXISTS(SELECT FROM read_leases)"

    def read(offset, user=auth, expected=206):
        with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=5)) as conn:
            conn.request("GET", fixed, headers={"Authorization": user, "Range": f"bytes={offset}-{offset}"})
            with conn.getresponse() as r:
                body = r.read()
                require(r.status == expected, f"6.x offset={offset}, 预期 {expected}，实际 {r.status}")
                if expected == 206:
                    require(
                        r.getheader("X-Version-Id") == version and body == data[offset : offset + 1],
                        "6.2 版本或片内偏移错误",
                    )
                else:
                    require(not r.getheader("X-Version-Id"), "6.2 拒绝时泄漏版本")

    def gets():
        hit = re.search(r"cmdstat_get:calls=(\d+)", cache.cli("INFO", "commandstats"))
        return int(hit[1]) if hit else 0

    def parts():
        return int(
            sql("""SELECT coalesce(sum(calls),0) FROM pg_stat_statements
            WHERE query LIKE '%jsonb_path_query(m.parts,%' AND query NOT LIKE '%pg_stat_statements%'""")
        )

    await_sql(sql, idle)
    sql("SELECT pg_stat_statements_reset()")
    before = gets()
    read(0)
    read(73)
    observed = (gets() - before, parts())
    require(
        observed == (1, 1),
        f"6.2 src/manifest_cache.cpp 同片两读预期 Redis GET/切片 SQL=(1,1)，实际 {observed}",
    )
    # 不直接假定 sleep 后已到期。反复读且观察真实 GET 增量，命中不能无限续期。
    deadline = time.monotonic() + 3
    while gets() == before + 1:
        require(time.monotonic() < deadline, "6.2 本地绝对 TTL 未触发")
        time.sleep(0.025)
        read(99)
    require(gets() == before + 2 and parts() == 1, "6.2 到期未转 Redis，或回源 SQL 增加")
    acl = f"/api/v1/tenants/1/folders/{folder}/acl/91"
    request(acl, 200, auth, {"permission": "read"}, method="PUT")
    read(27, member)
    request(acl, 200, auth, {"permission": "deny"}, method="PUT")
    objects = len(origin.events)
    read(27, member, 404)
    require(len(origin.events) == objects, "6.2 撤权后仍访问对象")
    print("6.2 PID", pid, "冷读与同片热读 GET/SQL=1/1，过期后 2/1，撤权 404", flush=True)
    if stage == "6.3":
        # 首次访问另一片，在真实 SQL 上阻塞。所有等待者各自授租后取消查询，
        # 此时屏障仍关闭，未合并的后继 SQL 会被拦截，不能假装失败广播成功。
        sql("""ALTER TABLE upload_manifests RENAME TO raw_manifests;
            CREATE FUNCTION hold_local(x jsonb) RETURNS jsonb LANGUAGE plpgsql VOLATILE AS $$
            BEGIN IF current_query() LIKE '%jsonb_path_query(m.parts,%' THEN
              PERFORM pg_advisory_xact_lock(2304); END IF; RETURN x; END $$;
            CREATE VIEW upload_manifests AS SELECT tenant_id,manifest_id,upload_id,verification_revision,
              file_size_bytes,sha256,hold_local(parts) AS parts FROM raw_manifests""")
        await_sql(sql, idle)
        blocked = """SELECT pid FROM pg_stat_activity WHERE application_name='mooncakedisk'
                   AND wait_event='advisory' AND query LIKE '%jsonb_path_query(m.parts,%'"""
        with concurrent.futures.ThreadPoolExecutor(8) as pool, sql.gate():
            start = gets()
            jobs = [pool.submit(read, 65536 + i, auth, 503) for i in range(8)]
            backend = int(await_sql(sql, blocked))
            await_sql(sql, "SELECT 1 FROM read_leases HAVING count(*)=8")
            require(sql(f"SELECT pg_cancel_backend({backend})") == "t", "6.3 未注入切片 SQL 异常")
            for job in jobs:
                job.result(timeout=1.5)
            require(gets() == start + 1 and not sql(blocked), "6.3 未合并或泄漏加载者")
        await_sql(sql, idle)
        n = parts()
        read(65536)
        read(65544)
        require(parts() == n + 1 and gets() == start + 2, "6.3 失败后的重试或热读错误")
        print("6.3 pg_cancel_backend", backend, "8 次 503，重试一次切片 SQL，热读成功", flush=True)

    # 让 L1 命中与冷键回源分别覆盖 0.7。验证真正断连、恢复后的 Redis 回填。
    read(15)
    cache.stop()
    n = parts()
    read(16)
    require(parts() == n, "6.2 Redis 停机后热键回源")
    read(131072)
    require(parts() == n + 1, "6.2 Redis 停机后冷键未正确回源")
    start = time.monotonic()
    cache.start()
    pattern = f"mcd:1:1:p:{file}:{version}:*:2:2"
    while not cache.cli("KEYS", pattern):
        require(time.monotonic() - start < 3, "6.2 Redis 恢复没有回填")
        time.sleep(0.025)
        read(131073)
    n = parts()
    previous = gets()
    while gets() == previous:
        require(time.monotonic() - start < 3, "6.2 恢复未命中")
        time.sleep(0.025)
        read(131074)
    require(parts() == n and gets() == previous + 1, "6.2 恢复后未命中真实 Redis")
    print("6.2 Redis 停机冷热键均正确，恢复回填", round(time.monotonic() - start, 3), "s")
    old = sql(
        f"SELECT version_id FROM file_versions WHERE tenant_id=1 AND file_id={file} AND version_number=7"
    )
    # 通过临时库使历史版到期。先读到 L1，再确认生命周期优先于热键。
    fixed = path + "?version_id=" + old
    version = old
    data = bytes([7, 0, 255]) * 50000
    read(0)
    sql(f"UPDATE version_lifetime SET retain_until=read_clock() WHERE tenant_id=1 AND version_id='{old}'")
    objects = len(origin.events)
    read(0, auth, 410)
    require(len(origin.events) == objects, "6.2 过期后仍回源")
    await_sql(sql, idle)
    print("6.2 热缓存历史版到期 410，租约归零")
