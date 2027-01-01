"""第一阶段单机对照。无生产埋点，SQL 由临时库计数，GET 在真实 MinIO 代理计数。"""
import concurrent.futures
import contextlib
import http.client
import json
import math
import subprocess
import threading
import time

CONCURRENCY, WARMUP, WINDOW = 4, 1, 5


def sample(pid):
    # macOS ps 的 time 是进程累计 CPU 时间。RSS 定时采样，可能漏掉瞬时尖峰。
    cpu, rss = subprocess.check_output(["ps","-p",str(pid),"-o","time=,rss="],text=True).split()
    minutes, seconds = cpu.split(":")
    return int(minutes)*60+float(seconds), int(rss)/1024


def measure(port,path,auth,relay,sql,require,await_sql,version,data,pid,cached=False,cache=None):
    fixed=path+"?version_id="+version
    idle="SELECT 1 WHERE NOT EXISTS(SELECT 1 FROM read_leases)"
    # 两种定位请求只取一个有效字节，另报服务端 SQL 的执行时间，区分端到端和查库。
    def redis_stats():
        if not cache:
            return {}
        lines=cache.cli("INFO","stats").splitlines()
        return {k:int(v) for k,v in (line.split(":") for line in lines if line.startswith("keyspace_"))}

    cold=[]
    for name,url,span,expected,gets in (
            ("latest",path,"bytes=0-0",data[:1],1),
            ("fixed",fixed,"bytes=0-0",data[:1],1),
            ("full",fixed,None,data,5),
            ("cross",fixed,"bytes=32768-98303",data[32768:98304],2)):
        headers={"Authorization":auth}
        if span:
            headers["Range"]=span

        def run(seconds):
            # 闭环负载，固定每个 worker 一个 HTTP 连接。停止新请求后等在途完成。
            barrier=threading.Barrier(CONCURRENCY+1,timeout=10)
            def client():
                rows=[]
                with contextlib.closing(http.client.HTTPConnection("127.0.0.1",port,timeout=8)) as conn:
                    barrier.wait()
                    while time.monotonic()<until:
                        start=time.monotonic()
                        try:
                            conn.request("GET",url,headers=headers)
                            with conn.getresponse() as r:
                                first=r.read(1)
                                ttfb=time.monotonic()-start
                                payload=first+r.read()
                                valid=(r.status==(206 if span else 200) and
                                       r.getheader("X-Version-Id")==version and payload==expected)
                                rows.append((ttfb,time.monotonic()-start,valid))
                        except (OSError,http.client.HTTPException):
                            rows.append((0,0,False))
                            conn.close()
                return rows

            with concurrent.futures.ThreadPoolExecutor(CONCURRENCY) as pool:
                workers=[pool.submit(client) for _ in range(CONCURRENCY)]
                cpu,peak=sample(pid)
                begin=time.monotonic()
                until=begin+seconds
                barrier.wait()
                while not all(f.done() for f in workers):
                    concurrent.futures.wait(workers,timeout=.1)
                    peak=max(peak,sample(pid)[1])
                elapsed=time.monotonic()-begin
                used=sample(pid)[0]-cpu
                return [row for worker in workers for row in worker.result()],elapsed,used,peak

        warm,*_=run(WARMUP)
        require(warm and all(r[2] for r in warm),f"{name} 预热失败")
        await_sql(sql,idle)
        sql("SELECT pg_stat_statements_reset()")
        before=len(relay.reads)
        initial=redis_stats()
        rows,elapsed,cpu,peak=run(WINDOW)
        redis={k:v-initial[k] for k,v in redis_stats().items()}
        await_sql(sql,idle)
        origin=relay.reads[before:]
        # 保留主库实际计数。最新指针与布局在同一语句中 JOIN，只计一次执行。
        stats=sql("""SELECT kind,sum(calls),round(sum(total_exec_time)::numeric/sum(calls),4)
            FROM (SELECT calls,total_exec_time,CASE
                WHEN query LIKE '%SELECT % FROM files WHERE tenant_id=$1 AND file_id=$2 FOR SHARE%' THEN 'file_lock'
                WHEN query LIKE '%INSERT INTO read_leases(%' THEN 'grant'
                WHEN query LIKE '%WITH RECURSIVE ancestors(%' THEN 'acl'
                WHEN query LIKE '%jsonb_array_length(m.parts)%' AND query LIKE '%f.current_version_id%' THEN 'latest'
                WHEN query LIKE '%jsonb_array_length(m.parts)%' THEN 'fixed'
                WHEN query LIKE '%jsonb_path_query(m.parts,%' THEN 'parts'
            END kind FROM pg_stat_statements WHERE query NOT LIKE '%pg_stat_statements%') q
            WHERE kind IS NOT NULL GROUP BY kind ORDER BY kind""")
        queries={}
        for line in stats.splitlines():
            kind,calls,ms=line.split("|")
            queries[kind]=[int(calls),float(ms)]
        total=int(sql("SELECT coalesce(sum(calls),0) FROM pg_stat_statements WHERE query NOT LIKE '%pg_stat_statements%'"))
        good=[r for r in rows if r[2]]
        require(good,f"{name} 无成功请求")
        def pct(column,p):
            return round(1000*sorted(r[column] for r in good)[math.ceil(len(good)*p)-1],3)
        result=dict(case=name,redis=redis,total_sql=total,cached=cached,concurrency=CONCURRENCY,warmup_s=WARMUP,window_s=WINDOW,
                    elapsed_s=round(elapsed,3),requests=len(rows),errors=len(rows)-len(good),
                    error_pct=round(100*(1-len(good)/len(rows)),3),qps=round(len(good)/elapsed,2),
                    ttfb_p99_ms=pct(0,.99),p50_ms=pct(1,.5),p95_ms=pct(1,.95),p99_ms=pct(1,.99),
                    mib_s=round(len(good)*len(expected)/elapsed/2**20,6),api_cpu_pct=round(cpu/elapsed*100,2),
                    api_rss_sample_peak_mib=round(peak,2),origin_requests=len(origin),
                    origin_bytes=sum(n for _,_,n in origin),sql_calls_mean_ms=queries)
        print("BASELINE "+json.dumps(result,sort_keys=True),flush=True)
        require(len(rows)==len(good) and len(origin)==gets*len(rows) and
                result["origin_bytes"]==len(expected)*len(rows),f"{name} 基线错误或回源量不符")
        if cached:
            if queries.get("parts",[0])[0]:
                cold.append((name,queries["parts"][0]))
            require(all(queries.get(k,[0])[0]==len(rows) for k in
                        ("acl","latest" if name=="latest" else "fixed","grant")),
                    f"{name} 热读计数异常 {queries}")
            continue
        require(all(queries.get(k,[0])[0]==len(rows) for k in
                    ("acl","latest" if name=="latest" else "fixed","parts")),f"{name} 查库计数异常 {queries}")
    require(not cold,f"热读仍有回源 {cold}")
