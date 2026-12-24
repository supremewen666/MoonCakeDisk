"""4.3 同一 API 重连。由夹具保存已同步前缀，服务端只负责鉴权与版本选择。"""
import contextlib
import hashlib
import http.client
import os
import threading
import time
import uuid


def interrupt_v7(port, path, acl, admin, member, request, require, relay, tmp, data, version, other, sql, race):
    def permission(value):
        request(acl, 200, admin, {"permission": value}, method="PUT")

    permission("read")
    prefix = tmp / "client-v7.part"
    # 在第三片已经抵达代理但还没交给 API 时断开，排除服务器早已发送完整文件的假阳性。
    relay.block_read = len(relay.reads) + 3
    relay.blocked, relay.resume_get = threading.Event(), threading.Event()
    try:
        with contextlib.closing(http.client.HTTPConnection("127.0.0.1",port,timeout=6)) as conn:
            conn.request("GET", path, headers={"Authorization":member})
            with conn.getresponse() as response:
                saved = response.getheader("X-Version-Id")
                require(response.status==200 and saved==version, "甲首次下载未绑定 v7")
                with prefix.open("wb") as target:
                    target.write(response.read(len(data)//2))
                    target.flush()
                    os.fsync(target.fileno())
                require(relay.blocked.wait(3) and not response.isclosed(), "未在第三片发送前触发断线")
    finally:
        relay.resume_get.set()
    offset = prefix.stat().st_size
    require(offset==len(data)//2 and prefix.read_bytes()==data[:offset], "甲的本地前缀错误")
    permission("deny")
    fixed = path+"?version_id="+saved

    def get(url, status, start=offset, token=member):
        before = len(relay.reads)
        headers = {"Range":f"bytes={start}-"}
        if token:
            headers["Authorization"]=token
        with contextlib.closing(http.client.HTTPConnection("127.0.0.1",port,timeout=6)) as conn:
            conn.request("GET",url,headers=headers)
            with conn.getresponse() as response:
                require(response.status==status,
                        f"4.3-01 sql/download_version.sql 输入 {url} offset={start} "
                        f"预期 {status} 实际 {response.status}，检查版本归属与当前 ACL；./check 4.3 hint")
                if status!=206:
                    require(not response.getheader("Content-Range") and not response.getheader("X-Version-Id")
                            and len(relay.reads)==before,"拒绝请求泄露版本或触发回源")
                    return
                require(response.getheader("X-Version-Id")==saved and
                        response.getheader("Content-Range")==f"bytes {start}-{len(data)-1}/{len(data)}" and
                        response.getheader("Content-Length")==str(len(data)-start),
                        "客户端拒绝追加：版本、范围或长度不符")
                tail=response.read()
                require(sum(n for _,_,n in relay.reads[before:])==len(tail),"未精确回源缺失部分")
                return tail

    def reconnect():
        # 乙在相同实例上已读到 v8。撤权时用合法 JWT 请求最新版和旧版都必须拒绝。
        get(fixed,401,token=None)
        get(path,404)
        get(fixed,404)
        get(fixed,404,start=len(data)+1)
        print("4.3 已观察到同一 JWT 撤权后 404，未泄露区间或回源",flush=True)
        permission("read")
        # 撤权先取得企业行独占锁。屏障位于 ACL 写入和 COMMIT 之间，第二条连接
        # 必须真的在等待撤权事务，放行后只能看到已提交的 deny。
        sql("""CREATE FUNCTION hold_revoke() RETURNS trigger LANGUAGE plpgsql AS $$
               BEGIN PERFORM pg_advisory_xact_lock(2304); RETURN NEW; END $$;
               CREATE TRIGGER hold_revoke AFTER UPDATE ON folder_acl
               FOR EACH ROW WHEN (NEW.permission='deny') EXECUTE FUNCTION hold_revoke()""")
        try:
            race(sql, lambda: permission("deny"), lambda: get(fixed,404))
        finally:
            sql("DROP TRIGGER hold_revoke ON folder_acl")
        print("通过 4.3 续传真实等待撤权提交，随后 404 且无回源")
        permission("read")
        get(path+"?version_id",400)
        for value in ("","v7",saved+"&version_id="+saved,saved+"&version%5Fid="+saved):
            get(path+"?version_id="+value,400)
        get(path+"?version_id="+str(uuid.uuid4()),404)
        get(path+"?version_id="+other,404)
        get(fixed.replace("/tenants/1/","/tenants/2/"),404)
        start = time.monotonic()
        tail=get(fixed,206)
        with prefix.open("ab") as target:
            target.write(tail)
        require(hashlib.sha256(prefix.read_bytes()).digest()==hashlib.sha256(data).digest(),
                "0.3 续传后整文件 SHA-256 与 v7 不符")
        print(f"通过 0.3 单实例重连 v7={saved}，前缀 {offset} B，补齐 {len(tail)} B，耗时 {time.monotonic()-start:.3f}s")
        # 先完成断点恢复，再独立检查旧版全量和越界，避免预下载影响恢复观测。
        with contextlib.closing(http.client.HTTPConnection("127.0.0.1",port,timeout=6)) as conn:
            conn.request("GET",fixed,headers={"Authorization":member})
            with conn.getresponse() as reply:
                require(reply.status==200 and reply.getheader("X-Version-Id")==saved and reply.read()==data,
                        "sql/download_version.sql 指定已发布旧版应返回完整 v7")
            before=len(relay.reads)
            conn.request("GET",fixed,headers={"Authorization":member,"Range":f"bytes={len(data)}-"})
            with conn.getresponse() as reply:
                require(reply.status==416 and reply.getheader("Content-Range")==f"bytes */{len(data)}"
                        and not reply.read() and len(relay.reads)==before,"416 必须按 v7 的长度判定")

    return reconnect
