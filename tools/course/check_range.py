"""独立切片作为期望值，同时核对 MinIO 实际响应，防止整片回源后本地裁剪。"""
import http.client
import contextlib


def check_range(port, path, empty, data, version, auth, denied, relay, require):
    size = len(data)

    def check(header, status, start=0, end=None, target=path, token=auth):
        before = len(relay.reads)
        headers = {"Authorization":token}
        if header is not None:
            headers["Range"] = header
        with contextlib.closing(http.client.HTTPConnection("127.0.0.1", port, timeout=8)) as conn:
            conn.request("GET", target, headers=headers)
            resp = conn.getresponse()
            body = resp.read()
            detail = f"src/download.hpp {header} 预期 {status} 实际 {resp.status}，检查区间与响应头"
            require(resp.status == status, detail)
            reads = relay.reads[before:]
            if status == 503:
                require(reads == [("bytes=1-3",206,3)],"错误响应头注入未触发")
                return
            if status == 404:
                require(not reads and not resp.getheader("Content-Range"),"未授权泄露长度或回源")
                return
            total = size if target == path else 0
            expected = (data[start:end] if target == path else b"") if status != 416 else b""
            require(body == expected, f"{detail} 正文不一致，长度 {len(body)} / {len(expected)}")
            require(resp.getheader("Content-Length")==str(len(expected)) and not resp.chunked,
                    f"{detail} 长度头错误 {resp.getheaders()}")
            require(resp.getheader("Accept-Ranges")=="bytes",detail)
            content = None
            if status==206:
                content = f"bytes {start}-{start+len(expected)-1}/{total}"
            if status==416:
                content = f"bytes */{total}"
            require(resp.getheader("Content-Range")==content, f"{detail} 应为 {content}")
            if target==path and status in (200,206):
                require(resp.getheader("X-Version-Id")==version,"版本漂移")
            # 枚举所有分片做集合交集，避免照搬服务端的整除定位算法。
            want = []
            for left in range(0,total,65536):
                right = min(total,left+65536)
                a,b = max(start,left),min(start+len(expected),right)
                if a < b:
                    want.append((f"bytes={a-left}-{b-left-1}",206,b-a) if (a,b)!=(left,right)
                                else (None,200,b-a))
            require(reads==want,f"{detail} 实际回源 {reads}，预期 {want}")

    check("bytes=0-0",206,0,1)
    check(None,200)
    check(None,200,target=empty)
    check("bytes=0-0",416,target=empty)
    check("bytes=-1",416,target=empty)
    check("bytes=65536-131071",206,65536,131072)
    check("bytes=65535-65536",206,65535,65537)
    check("bytes=65530-131078",206,65530,131079)
    check("bytes=131072-",206,131072)
    check("bytes=-17",206,size-17)
    check("bytes=-0",416)
    check(f"bytes={size-1}-",206,size-1)
    check(f"bytes={size}-",416)
    check("bytes=1-"+("9"*80),206,1)
    check("bytes=-"+("9"*80),206)
    check("bytes="+("9"*80)+"-",416)
    check("bytes=0-18446744073709551615",206)
    check("BYTES=0002-0006",206,2,7)
    for invalid in ("bytes=9-1","bytes=-","bytes=a-5","items=0-1","bytes=0-1,4-6"):
        check(invalid,200)
    check(f"bytes={size}-",404,token=denied)
    relay.mode="wrong-range"
    try:
        check("bytes=1-3",503)
        relay.mode="ignored"
        check("bytes=1-3",503)
    finally:
        relay.mode=""
    print("通过 4.2 单区间、首尾、整片、跨片、超长整数、空文件、ACL、源站响应与精确字节数")


def check_offsets(port, path, data, auth, relay, require):
    # 教学例子 [6,21) 拆为 2 + 8 + 5 字节。复用同一连接，额外的 chunked
    # 结束帧会污染下一个 HTTP 状态行，单次连接的测试无法发现这类错误。
    with contextlib.closing(http.client.HTTPConnection("127.0.0.1",port,timeout=6)) as conn:
        conn.connect()
        original = conn.sock
        for begin, end in [(6,21),(0,8),(8,16),(23,26),(25,26),(0,26)]:
            start = len(relay.reads)
            headers = {"Authorization":auth, "Range":f"bytes={begin}-{end-1}"}
            if end==26 and begin==0:
                headers["Connection"]="close"
            conn.request("GET",path,headers=headers)
            resp = conn.getresponse()
            require(resp.status==206 and resp.read()==data[begin:end],f"片内映射错误 [{begin},{end})")
            if "Connection" not in headers:
                require(conn.sock is original,"连接被提前关闭")
            if begin==6:
                require(relay.reads[start:]==[("bytes=6-7",206,2),(None,200,8),("bytes=0-4",206,5)],
                        f"跨片读取实际 {relay.reads[start:]}")
    print("通过 4.2 复用连接连续读取，文件偏移 6、长度 15 精确回源 2+8+5")
