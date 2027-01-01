"""Stage 5 短窗口筛选。每条样本都保留状态与耗时，拒绝计入分母。"""

from collections import Counter
import concurrent.futures
import contextlib
import http.client
import json
import math
import random
import time
import uuid

from baseline import sample


def scan(cache, port, path, auth, origin, sql, require, await_sql, version, data, pid, upload):
    fixed = path + "?version_id=" + version
    idle = "SELECT 1 WHERE NOT EXISTS(SELECT FROM read_leases)"
    # 每组 200 次请求中单独发布十个已校验文件，避免发布改变读样本的版本。
    # 时间起点取 HTTP 发出前，另记开放到达下客户端排队时间。
    for concurrency, rate in ((4, 0), (16, 0), (64, 0), (16, 400)):
        rng = random.Random(28133)
        jobs = (
            [("latest", path, 0, 1)] * 100
            + [("cross", fixed, 32768, 98304)] * 60
            + [("full", fixed, 0, len(data))] * 30
        )
        for i in range(10):
            candidate = upload(b"p", name=f"probe-{concurrency}-{rate}-{i}")
            jobs.append(("publish", candidate + "/publish", 0, 0))
        rng.shuffle(jobs)
        origin.mode = "benchmark"
        # 五片小文件的随机单字节读，对比切片键和整清单键的驻留成本。
        if concurrency == 4:
            for k in cache.cli("KEYS", f"mcd:1:1:p:*:{version}:*").splitlines():
                cache.cli("DEL", k)
            jobs = [("random", fixed, x, x + 1) for x in rng.choices(range(len(data)), k=100)] + jobs

        def client(job, scheduled):
            kind, url, left, right = job
            headers = {"Authorization": auth}
            method, body = "GET", None
            if kind == "publish":
                method, body = "POST", b'{"base_version_id":null}'
                headers.update({"Content-Type": "application/json", "Idempotency-Key": str(uuid.uuid4())})
            elif kind != "full":
                headers["Range"] = f"bytes={left}-{right - 1}"
            start = time.monotonic()
            with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=6)) as conn:
                try:
                    conn.request(method, url, body, headers)
                    with conn.getresponse() as r:
                        first = r.read(1)
                        ttfb = time.monotonic() - start
                        payload = first + r.read()
                        end = time.monotonic()
                        if r.status != 503:
                            if kind == "publish":
                                require(
                                    r.status == 201 and json.loads(payload)["data"]["version_number"] == 1,
                                    f"发布失败 {r.status}",
                                )
                            else:
                                require(
                                    r.status == (200 if kind == "full" else 206)
                                    and r.getheader("X-Version-Id") == version
                                    and payload == data[left:right],
                                    f"压测错版或正文错误 {kind} {r.status}",
                                )
                        return [
                            kind,
                            r.status,
                            round(ttfb * 1000, 3),
                            round((end - start) * 1000, 3),
                            round((start - scheduled) * 1000, 3) if rate else 0,
                        ]
                except (OSError, http.client.HTTPException) as error:
                    return [kind, type(error).__name__, 0, round((time.monotonic() - start) * 1000, 3), 0]

        await_sql(sql, idle)
        sql("SELECT pg_stat_statements_reset()")
        before = len(origin.reads)
        cpu, rss = sample(pid)
        redis_cpu, _ = sample(cache.proc.pid)
        begin = time.monotonic()
        with concurrent.futures.ThreadPoolExecutor(concurrency) as pool:
            pending = []
            for i, job in enumerate(jobs):
                scheduled = begin + i / rate if rate else begin
                if rate:
                    time.sleep(max(0, scheduled - time.monotonic()))
                pending.append(pool.submit(client, job, scheduled))
            rows = [p.result() for p in pending]
        elapsed = time.monotonic() - begin
        used, after = sample(pid)
        redis_used, redis_rss = sample(cache.proc.pid)
        await_sql(sql, idle)
        queries = sql("""SELECT sum(calls), coalesce(sum(calls) FILTER
            (WHERE query LIKE '%jsonb_path_query(m.parts,%'),0)
            FROM pg_stat_statements WHERE query NOT LIKE '%pg_stat_statements%'""")
        keys = cache.cli("KEYS", f"mcd:1:1:p:*:{version}:*").splitlines()
        good = [r for r in rows if r[1] in (200, 201, 206)]
        summary = {}
        for kind in sorted(set(r[0] for r in rows)):
            latencies = sorted(r[3] for r in good if r[0] == kind)
            summary[kind] = [len(latencies)] + [
                latencies[math.ceil(len(latencies) * p) - 1] for p in (0.5, 0.95, 0.99) if latencies
            ]
        print(
            "SCAN "
            + json.dumps(
                dict(
                    mode=cache.mode,
                    concurrency=concurrency,
                    rate=rate,
                    seconds=elapsed,
                    qps=len(good) / elapsed,
                    status=dict(Counter(str(r[1]) for r in rows)),
                    latency_ms=summary,
                    sql_all_parts=queries,
                    origin_gets=len(origin.reads) - before,
                    origin_bytes=sum(r[2] for r in origin.reads[before:]),
                    keys=len(keys),
                    resident_bytes=sum(int(cache.cli("MEMORY", "USAGE", k)) for k in keys),
                    api_cpu_pct=(used - cpu) * 100 / elapsed,
                    api_rss_mib=max(rss, after),
                    redis_rss_mib=redis_rss,
                    redis_cpu_pct=(redis_used - redis_cpu) * 100 / elapsed,
                    rows=rows,
                )
            ),
            flush=True,
        )
        require(len(rows) == len(good) + sum(r[1] == 503 for r in rows), "压测存在超时或短读")
