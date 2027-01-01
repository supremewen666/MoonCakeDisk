"""Stage 5 的 Redis 进程只在本次临时目录内存活，禁止对外部实例清库。"""

import contextlib
import os
from pathlib import Path
import shutil
import socket
import subprocess as sp
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[2]


class Redis:
    def __init__(self, tmp):
        self.tmp = tmp
        self.bin = Path(os.getenv("REDIS_BIN_DIR", ROOT / "build/stage5/redis-7.2.7/src"))
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))
            self.port = str(s.getsockname()[1])

    def tool(self, name):
        return self.bin / name if (self.bin / name).is_file() else shutil.which(name) or name

    def cli(self, *args):
        return sp.check_output(
            [self.tool("redis-cli"), "-p", self.port, "--raw", *args], text=True, timeout=2, stderr=sp.DEVNULL
        ).removesuffix("\n")

    def start(self):
        self.proc = sp.Popen(
            [
                self.tool("redis-server"),
                "--bind",
                "127.0.0.1",
                "--port",
                self.port,
                "--dir",
                str(self.tmp),
                "--save",
                "",
                "--appendonly",
                "no",
                "--maxmemory",
                "32mb",
                "--maxmemory-policy",
                "allkeys-lru",
            ],
            stdout=sp.DEVNULL,
        )
        for _ in range(100):
            if self.proc.poll() is not None:
                break
            try:
                if f"process_id:{self.proc.pid}\n" in self.cli("info", "server"):
                    print("Redis", self.proc.pid, self.port, flush=True)
                    return
            except (sp.CalledProcessError, sp.TimeoutExpired):
                pass
            time.sleep(0.02)
        raise RuntimeError("5.1 Redis PID 校验失败")

    def stop(self):
        self.proc.terminate()
        self.proc.wait(3)


@contextlib.contextmanager
def isolated(tmp):
    redis = Redis(tmp)
    try:
        redis.start()
        yield redis
    finally:
        if hasattr(redis, "proc"):
            redis.stop()


if __name__ == "__main__":
    if sys.argv[-1] in ("hint", "hint2"):
        first, second = [
            ("租户是键的一部分", "redis.cpp 检查绝对期限"),
            ("权限必须逐次复核", "pg_store.cpp 提交后按固定布局读取"),
            ("区分过期与驱逐", "观察 PTTL 到 -2"),
            ("缺失必须有代次", "重新核对当前 UUID"),
            ("分离工作与等待者", "按键登记，锁外加载"),
            ("抖动不能保证上限", "用信号量限制切片 SQL"),
            ("提交点决定新版", "锁后用新快照读指针"),
            ("停机后保护主库", "冷却后只允许一个探测"),
        ][int(sys.argv[1][-1]) - 1]
        print(first, second if sys.argv[-1] == "hint2" else "")
        sys.exit(0)
    with tempfile.TemporaryDirectory() as tmp, isolated(tmp) as redis:
        if sys.argv[1:] == ["negative"]:
            for value in ("tenant1", "tenant2"):
                redis.cli("SET", "same", value)
            actual = redis.cli("GET", "same")
            if actual != "tenant1":
                raise AssertionError(f"5.1 无租户维度，期望 tenant1，实际 {actual}")
        binary = ROOT / "build/dev/check_redis"
        env = {k: v for k, v in os.environ.items() if not k.startswith("MCD_")}
        env.update(MCD_REDIS_PORT=redis.port)
        sp.run([binary, "healthy"], env=env, check=True)
        redis.cli("CLIENT", "PAUSE", "300")
        sp.run([binary, "timeout"], env=env, check=True)
        redis.stop()
        sp.run([binary, "offline"], env=env, check=True)


def verify(
    cache,
    stage,
    port,
    path,
    auth,
    stranger,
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
    upload,
):
    import http.client

    fixed = path + "?version_id=" + version
    cli = cache.cli
    idle = "SELECT 1 WHERE NOT EXISTS(SELECT FROM read_leases)"

    def get(index=0, target=fixed, user=auth, expected=206):
        with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=5)) as conn:
            conn.request("GET", target, headers={"Authorization": user, "Range": f"bytes={index}-{index}"})
            with conn.getresponse() as r:
                body = r.read()
                if expected:
                    require(r.status == expected, f"5.x GET {index} 期望 {expected} 实际 {r.status}")
                if r.status == 206:
                    require(
                        body == data[index : index + 1] and r.getheader("X-Version-Id") == version,
                        "5.2 片内裁剪或版本不符",
                    )
                elif r.status == 416:
                    require(r.getheader("Content-Range") == f"bytes */{len(data)}", "416 长度错误")
                else:
                    require(not r.getheader("X-Version-Id"), "错误泄漏版本")
                return r.status

    def counts():
        return list(
            map(
                int,
                sql("""SELECT
            coalesce(sum(calls) FILTER (WHERE query LIKE '%jsonb_path_query(m.parts,%'),0),
            coalesce(sum(calls) FILTER (WHERE query LIKE '%WITH RECURSIVE ancestors(%'),0),
            coalesce(sum(calls) FILTER (WHERE query LIKE '%jsonb_array_length(m.parts)%'),0),
            sum(calls) FROM pg_stat_statements WHERE query NOT LIKE '%pg_stat_statements%'""").split("|"),
            )
        )

    if getattr(cache, "benchmark", False):
        from baseline import measure
        from cache_benchmark import scan

        origin.mode = "benchmark"
        print("MODE", cache.mode, flush=True)
        try:
            scan(cache, port, path, auth, origin, sql, require, await_sql, version, data, pid, upload)
            measure(
                port,
                path,
                auth,
                origin,
                sql,
                require,
                await_sql,
                version,
                data,
                pid,
                cached=cache.mode != "off",
                cache=cache,
            )
        finally:
            origin.mode = ""
        return

    if stage.startswith("6."):
        from check_local import verify_local
        return verify_local(cache,stage,port,path,auth,stranger,request,require,await_sql,sql,origin,
                            version,data,file,folder,pid,env)
    await_sql(sql, idle)
    sql("SELECT pg_stat_statements_reset()")
    get()
    get(73)
    result = counts()
    print("5.2 parts/acl/layout/all", result, flush=True)
    require(
        result[0] == 1 and result[1] >= 2 and result[2] == 2,
        f"5.2 src/pg_store.cpp 两次授权、一次切片，实际 {result}",
    )
    manifest = sql(f"SELECT manifest_id FROM file_versions WHERE version_id='{version}'")
    prefix = f"mcd:1:1:p:{file}:{version}:{manifest}:"
    key = prefix + "0:0"
    require(int(cli("PTTL", key)) > 0, "5.2 未回填正键")
    acl = f"/api/v1/tenants/1/folders/{folder}/acl/91"
    request(acl, 200, auth, {"permission": "read"}, method="PUT")
    get(user=stranger)
    request(acl, 200, auth, {"permission": "deny"}, method="PUT")
    before = len(origin.events)
    get(user=stranger, expected=404)
    get(len(data), expected=416)
    require(len(origin.events) == before, "撤权或越界仍访问对象")
    saved = cli("GET", key)
    # 从另一片拷贝完整且摘要正确的值，验证校验和还绑定了目标键。
    get(65536)
    swapped = cli("GET", prefix + "1:1")
    require(swapped and saved != swapped, "5.2 错键样本无效")
    for bad in ("bad", saved[:-3], "z" * 33000, swapped):
        cli("SET", key, bad)
        n = counts()[0]
        get()
        require(counts()[0] == n + 1 and cli("GET", key) == saved, "损坏值未回源修复")
    if stage == "5.2":
        return
    cli("PEXPIRE", key, "80")
    limit = time.monotonic() + 2
    while cli("PTTL", key) != "-2":
        require(time.monotonic() < limit, "5.3 未实际过期")
    n = counts()[0]
    get()
    require(counts()[0] == n + 1 and int(cli("PTTL", key)) > 0, "5.3 过期后未恰好加载一次")
    print("5.3 PTTL=-2，切片 SQL +1")
    if stage == "5.3":
        return
    import uuid

    missing = str(uuid.uuid4())
    url = path + "?version_id=" + missing
    await_sql(sql, idle)
    sql("SELECT pg_stat_statements_reset()")
    for _ in range(5):
        get(target=url, expected=404)
    result = counts()
    print("5.4 parts/acl/layout/all", result, flush=True)
    require(result[2] == 1, f"5.4 重复缺失预期布局一次，实际 {result}")
    negative = f"mcd:1:1:n:{file}:{missing}:{version}"
    late = cli("GET", negative)
    require(late and int(cli("PTTL", negative)) > 0, "5.4 负项未落到 Redis")
    # 临时库固定下一版 UUID，复用同一清单并触发真实生命周期登记。重放旧命名空间写。
    sql(f"""BEGIN; UPDATE files SET current_version_id='{missing}' WHERE tenant_id=1 AND file_id={file};
        INSERT INTO file_versions(tenant_id,file_id,version_id,version_number,manifest_id,created_by)
        VALUES(1,{file},'{missing}',9,'{manifest}',42);
        UPDATE tenant_quotas SET published_bytes=published_bytes+{len(data)} WHERE tenant_id=1; COMMIT""")
    cli("SET", negative, late, "PX", "5000")
    with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=5)) as conn:
        conn.request("GET", url, headers={"Authorization": auth})
        with conn.getresponse() as r:
            require(
                r.status == 200 and r.getheader("X-Version-Id") == missing and r.read() == data,
                "5.4 迟到旧负项遮蔽新版本",
            )
    print("5.4 重放旧负项，新建版本全文正确")
    if stage == "5.4":
        return
    obj = sql(f"SELECT parts->0->>'object_id' FROM upload_manifests WHERE manifest_id='{manifest}'")
    for merge in ("0", "1"):
        cli("DEL", key)
        sql("SELECT pg_stat_statements_reset()")
        test = sp.run(
            [ROOT / "build/dev/check_flight", manifest, key, obj],
            env=dict(env, MCD_REDIS_MERGE=merge),
            timeout=8,
        )
        require(test.returncode == (0 if merge == "1" else 1), "5.5 合并或关闭合并负例失败")
        require(counts()[0] == 1, "5.5 实际切片 SQL 不为一次")

    # 仅在隔离库中给切片 SQL 安装屏障。布局查询仍可执行，主库的 pg_stat_activity
    # 与 read_leases 分别证明阻塞发生、HTTP 请求确实重叠并各自持租。
    sql("""ALTER TABLE upload_manifests RENAME TO raw_manifests;
        CREATE FUNCTION hold_slice(x jsonb) RETURNS jsonb LANGUAGE plpgsql VOLATILE AS $$
        BEGIN IF current_query() LIKE '%jsonb_path_query(m.parts,%' THEN
            PERFORM pg_advisory_xact_lock(2304); END IF; RETURN x; END $$;
        CREATE VIEW upload_manifests AS SELECT tenant_id,manifest_id,upload_id,verification_revision,
            file_size_bytes,sha256,hold_slice(parts) AS parts FROM raw_manifests""")
    import concurrent.futures as futures

    blocked = """SELECT count(*) FROM pg_stat_activity WHERE application_name='mooncakedisk'
               AND wait_event='advisory' AND query LIKE '%jsonb_path_query(m.parts,%'"""

    def burst(multi):
        await_sql(sql, idle)
        sql("SELECT pg_stat_statements_reset()")
        with futures.ThreadPoolExecutor(24) as pool:
            with sql.gate():
                first = pool.submit(get)
                await_sql(sql, blocked + " HAVING count(*)=1")
                pending = [
                    pool.submit(get, (i % 4 + 1) * 65536 if multi else i, fixed, auth, None)
                    for i in range(23)
                ]
                if multi:
                    await_sql(sql, "SELECT 1 FROM read_leases GROUP BY version_id HAVING count(*)>=2")
                    futures.wait(pending, timeout=0.35)
                else:
                    await_sql(sql, "SELECT 1 FROM read_leases GROUP BY version_id HAVING count(*)=16")
                    futures.wait(pending, timeout=0.2)
                peak = int(sql(blocked))
                slots = int(sql("SELECT count(*) FROM read_leases"))
            statuses = [f.result() for f in [first, *pending]]
        await_sql(sql, idle)
        print(
            "5.6" if multi else "5.5",
            "HTTP",
            pid,
            "206",
            statuses.count(206),
            "503",
            statuses.count(503),
            "slots",
            slots,
            "blocked",
            peak,
            "parts",
            counts()[0],
            flush=True,
        )
        require(set(statuses) == {206, 503} and peak == 1 and slots <= 16, "回源超限或未观察到拒绝")
        if not multi:
            require(slots == 16 and counts()[0] == 1, "同键合并或槽位峰值不符")

    # 真正断开首个客户端。第二人已独立持租，仍必须收到自己的偏移，
    # 若第一人退出时误取消了整组，留下的请求会得到 503。
    await_sql(sql, idle)
    cli("DEL", key)
    sql("SELECT pg_stat_statements_reset()")
    with futures.ThreadPoolExecutor(1) as pool:
        with sql.gate(), socket.create_connection(("127.0.0.1", port), timeout=3) as leader:
            leader.sendall(
                (
                    f"GET {fixed} HTTP/1.1\r\nHost: localhost\r\nAuthorization: {auth}\r\n"
                    "Range: bytes=0-0\r\n\r\n"
                ).encode()
            )
            await_sql(sql, blocked + " HAVING count(*)=1")
            other = pool.submit(get, 73)
            await_sql(sql, "SELECT 1 FROM read_leases GROUP BY version_id HAVING count(*)=2")
            leader.close()
        require(other.result() == 206 and counts()[0] == 1, "5.5 首个客户端断开影响其他等待者")
    await_sql(sql, idle)
    print("5.5 HTTP 首个等待者主动断连，另一等待者偏移 73 正确")
    cli("DEL", key)
    burst(False)
    if stage == "5.5":
        return
    keys = [prefix + f"{i}:{i}" for i in range(5)]
    for i in range(5):
        get(i * 65536)
    ttl = [int(cli("PTTL", k)) for k in keys]
    require(min(ttl) > 0, "热点未预热")
    # 同一绝对过期时间，逐键验证实际消失。
    expiry = str(int(time.time() * 1000) + 400)
    for k in keys:
        require(cli("PEXPIREAT", k, expiry) == "1", "5.6 同步失效设置失败")
    limit = time.monotonic() + 2
    while cli("EXISTS", *keys) != "0":
        require(time.monotonic() < limit, "5.6 同步过期未触发")
    print("5.6 TTL", ttl, "expiry", expiry)
    burst(True)
    # 先让已获租请求等在切片 SQL，再由主库明确撤销其租约。续租线程应能
    # 使用另一条连接，并在屏障释放之前关闭流，不能向 MinIO 发出 GET。
    sql("CREATE OR REPLACE FUNCTION lease_ms() RETURNS integer LANGUAGE sql AS $$ SELECT 900 $$")
    cli("DEL", key)
    await_sql(sql, idle)
    before = len(origin.events)
    with futures.ThreadPoolExecutor(1) as pool, sql.gate():
        pending = pool.submit(get, 0, fixed, auth, 503)
        await_sql(sql, blocked + " HAVING count(*)=1")
        require(sql("DELETE FROM read_leases RETURNING 1") == "1", "5.6 未命中等待中的独立租约")
        start = time.monotonic()
        pending.result(timeout=1.2)
        elapsed = time.monotonic() - start
        require(elapsed < 0.8, "等待失租未及时终止")
        await_sql(sql, "SELECT 1 WHERE NOT EXISTS(" + blocked.replace("count(*)", "1") + ")", timeout=0.5)
        print("等待失租，头前 503，SQL 已取消", round(elapsed, 3), "s")
    require(len(origin.events) == before, "失租后仍读取对象")
    sql("CREATE OR REPLACE FUNCTION lease_ms() RETURNS integer LANGUAGE sql AS $$ SELECT 30000 $$")
    if stage != "5.8":
        return
    get()
    n = counts()[0]
    get()
    require(counts()[0] == n and cli("EXISTS", key) == "1", "5.8 停机前未命中")
    print("5.8 stop", cache.proc.pid, time.time(), flush=True)
    cache.stop()
    try:
        with socket.create_connection(("127.0.0.1", int(cache.port)), timeout=0.2):
            raise AssertionError("5.8 Redis 仍可连")
    except ConnectionRefusedError:
        pass
    for _ in range(3):
        burst(True)
    start = time.monotonic()
    cache.start()
    limit = start + 3
    while True:
        get()
        if cli("EXISTS", key) == "1":
            break
        require(time.monotonic() < limit, "5.8 Redis 未恢复回填")
    n = counts()[0]
    get()
    elapsed = time.monotonic() - start
    require(counts()[0] == n and elapsed < 3, "5.8 恢复后未重新命中")
    await_sql(sql, idle)
    print("5.8 恢复命中", round(elapsed, 3), "s, leases=0", flush=True)

    # 先在热键下阻断权威定位。缓存永远无权替代主库，再单独确认保留期已过时不读对象。
    before = len(origin.events)
    sql("ALTER TABLE files RENAME TO unavailable_files")
    try:
        get(target=path, expected=503)
    finally:
        sql("ALTER TABLE unavailable_files RENAME TO files")
    sql(f"UPDATE version_lifetime SET retain_until=read_clock() WHERE tenant_id=1 AND version_id='{version}'")
    get(expected=410)
    require(cli("EXISTS", key) == "1" and len(origin.events) == before, "热键绕过权威状态")
    require(not cli("KEYS", f"mcd:1:1:n:{file}:{version}:*"), "410 被误写为负项")
    print("5.8 主库定位受阻 503，固定过期版 410，无对象读取")
