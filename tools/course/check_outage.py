"""4.5-01 停掉临时 MinIO，代理只在真实 connect 被拒绝时返回 503。"""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import http.client
import os
import threading
import time


def check_outage(port,path,auth,relay,sql,require,await_sql,version,data,pid,tmp,request):
    fixed=path+"?version_id="+version
    idle="SELECT 1 WHERE NOT EXISTS(SELECT 1 FROM read_leases)"
    prefix=tmp/"outage.part"

    def get(url,offset=None):
        conn=http.client.HTTPConnection("127.0.0.1",port,timeout=8)
        headers={"Authorization":auth,"Connection":"close"}
        if offset is not None:
            headers["Range"]=f"bytes={offset}-"
        conn.request("GET",url,headers=headers)
        return conn.getresponse()

    def unavailable():
        with get(path) as response:
            require(response.status==503 and not response.getheader("X-Version-Id") and
                    not response.read(),f"src/download.hpp 首片失败预期 503，实际 {response.status}")

    def barrier(n):
        relay.block_read=len(relay.reads)+n
        relay.blocked,relay.resume_get=threading.Event(),threading.Event()

    # 先模拟一次暂时短读。重试不能推进游标，首片半截内容绝不能混入 HTTP 输出。
    before=len(relay.reads)
    relay.mode="truncate-once"
    with get(fixed,17) as response:
        require(response.status==206 and response.read()==data[17:],"暂时短读重试时重复或遗漏字节")
    require(relay.mode=="" and relay.reads[before:before+2]==[("bytes=17-65535",206,65519)]*2,
            "未重试相同片内范围")
    await_sql(sql,idle)
    barrier(2)
    with get(path) as response:
        require(response.status==200 and response.getheader("X-Version-Id")==version and
                int(response.getheader("Content-Length"))==len(data),"未获得完整文件响应头")
        try:
            require(relay.blocked.wait(2),"第二片未抵达代理")
            start=time.monotonic()
            old_pid=relay.shutdown_origin()
        finally:
            relay.resume_get.set()
        try:
            response.read()
            raise AssertionError("0.6 源站停止却未短读")
        except http.client.IncompleteRead as error:
            require(error.partial==data[:131072],"短读前缀错误或混入第二套 HTTP 状态行")
            with prefix.open("wb") as target:
                target.write(error.partial)
                target.flush()
                os.fsync(target.fileno())
    await_sql(sql,idle)
    require(len(relay.refused)==3 and len({p for _,p in relay.refused})==1,
            f"src/object_store.cpp 第三片预期共 3 次尝试，实际 {len(relay.refused)}，./check 4.5 hint")
    unavailable()
    require(len(relay.refused)==5,"连续第五次上游失败应熔断")
    for _ in range(3):
        unavailable()
    require(len(relay.refused)==5,"Open 期间仍在访问 MinIO")
    require(request("/api/v1/tenants/1/folders/root",200,auth)["name"]=="/","降级误伤目录服务")
    await_sql(sql,idle)
    new_pid=relay.restart_origin()
    require(new_pid!=old_pid,"未重启 MinIO")
    # 冷却时间是契约的一部分。另用代理屏障证明探测已进入，不能仅靠定时推测并发。
    time.sleep(max(0,relay.refused[-1][0]+5.1-time.monotonic()))
    offset=prefix.stat().st_size
    before=len(relay.reads)
    barrier(1)
    with ThreadPoolExecutor(1) as pool:
        probe=pool.submit(get,fixed,offset)
        try:
            require(relay.blocked.wait(2),"Half-Open 未放行探测")
            unavailable()
            require(len(relay.reads)==before+1,"Half-Open 放行多个探测")
        finally:
            relay.resume_get.set()
        with probe.result() as response:
            require(response.status==206 and response.getheader("X-Version-Id")==version and
                    response.getheader("Content-Range")==f"bytes {offset}-{len(data)-1}/{len(data)}",
                    "0.6 恢复版本或范围错误")
            with prefix.open("ab") as target:
                target.write(response.read())
    digest=hashlib.sha256(prefix.read_bytes()).hexdigest()
    require(digest==hashlib.sha256(data).hexdigest() and
            sum(n for _,_,n in relay.reads[before:])==len(data)-offset,"续传哈希或回源量错误")
    await_sql(sql,idle)
    print(f"通过 0.6 API {pid} MinIO {old_pid}→{new_pid}，真实拒绝 3+2 次，短读 {offset} B，"
          f"头前 503，目录 200，单探测 206，租约归零，恢复 {time.monotonic()-start:.3f}s，SHA256 {digest}")

    # 4.5-02 每条流在第一片等待。用独立客户端逐个确认进入屏障，排除连接队列拥塞。
    # 等所有租约删除后才释放屏障，证明取消清理无需等待成功返回或 4 秒超时。
    relay.arrivals=threading.Semaphore(0)
    relay.release_all=threading.Event()
    relay.mode="saturate"
    clients=[]
    try:
        for i in range(16):
            conn=http.client.HTTPConnection("127.0.0.1",port,timeout=3)
            clients.append(conn)
            conn.request("GET",path,headers={"Authorization":auth})
            require(relay.arrivals.acquire(timeout=2),f"第 {i+1} 个下载未进入屏障")
        require(sql("SELECT count(*) FROM read_leases")=="16","下载与租约数量不一致")
        reads=len(relay.reads)
        with get(path) as busy:
            require(busy.status==503 and b"busy" in busy.read() and len(relay.reads)==reads,
                    "第 17 个下载应在回源前被拒绝")
        for conn in clients:
            conn.close()
        await_sql(sql,idle)
    finally:
        relay.mode=""
        relay.release_all.set()
        for conn in clients:
            conn.close()
    with get(fixed,0) as resumed:
        require(resumed.status==206 and resumed.read()==data,"取消后无法再次下载")
    await_sql(sql,idle)
    print("通过 4.5 并发 16，额外请求 503，屏障放行前取消并释放全部租约，重新下载成功")
