"""4.1 仅代理真实 MinIO 流量。代理记录路径及注入故障，绝不代替存储。"""
import concurrent.futures
import contextlib
import hashlib
import http.client
import http.server
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess as sp
import threading
import time
import urllib.error
import uuid


@contextlib.contextmanager
def minio(tmp, env):
    binary = os.getenv("MINIO_BIN") or shutil.which("minio") or str(Path("build/dev/bin/minio").resolve())
    if not binary or not Path(binary).is_file():
        raise SystemExit("4.1 待验：需要真实 minio，设置 MINIO_BIN 后重试")
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    user, secret = uuid.uuid4().hex, uuid.uuid4().hex
    bucket = "mcd-" + uuid.uuid4().hex
    host = f"127.0.0.1:{port}"
    def launch():
        return sp.Popen([binary, "server", str(tmp/"minio"), "--address", host], cwd=tmp,
                  env=dict(PATH=os.environ["PATH"], HOME=str(tmp), MINIO_BROWSER="off",
                           MINIO_ROOT_USER=user, MINIO_ROOT_PASSWORD=secret))

    process = launch()
    def shutdown():
        process.terminate()
        try:
            process.wait(5)
        except sp.TimeoutExpired:
            process.kill()
            process.wait(5)
        return process.pid

    def restart():
        nonlocal process
        if process.poll() is None:
            raise RuntimeError("MinIO 未停止")
        process=launch()
        sp.run(["curl","-fsS","--noproxy","*","--retry","5","--retry-connrefused",
                "--max-time","5",f"http://{host}/minio/health/ready"],check=True,stderr=sp.PIPE)
        return process.pid

    with contextlib.ExitStack() as stack:
        stack.callback(shutdown)
        for _ in range(150):
            if process.poll() is not None:
                raise RuntimeError("4.1 MinIO 启动失败")
            try:
                with socket.create_connection(("127.0.0.1", port), timeout=.2):
                    break
            except OSError:
                time.sleep(.05)
        sp.run(["curl","-fsS","--noproxy","*","--retry","4","--max-time","8","--aws-sigv4",
                "aws:amz:us-east-1:s3","-K","-","-X","PUT",f"http://{host}/{bucket}"],
               input=f'user = "{user}:{secret}"\n',text=True,check=True)

        class Relay(http.server.BaseHTTPRequestHandler):
            # 压测期间每条下游连接复用一条上游连接。逐片短连接会耗尽 macOS 临时端口。
            # 故障夹具仍使用独立连接，以便观察真实的 connect 拒绝。
            def handle(self):
                with contextlib.closing(http.client.HTTPConnection(host,timeout=5)) as upstream:
                    self.upstream=upstream
                    super().handle()

            def log_message(self, *args):
                pass

            def forward(self):
                length = int(self.headers.get("Content-Length",0))
                data = self.rfile.read(length)
                if relay.mode=="benchmark":
                    self.protocol_version="HTTP/1.1"
                    self.close_connection=False
                    manager=contextlib.nullcontext(self.upstream)
                else:
                    self.close_connection=True
                    self.upstream.close()
                    manager=contextlib.closing(http.client.HTTPConnection(host,timeout=5))
                with manager as conn:
                    headers = dict(self.headers)
                    if self.command=="PUT" and relay.mode=="deny":
                        # 修改签名后的对象路径，要求真实源站拒绝此写入。
                        path = self.path + "-invalid"
                    else:
                        path = self.path
                    try:
                        conn.request(self.command,path,data,headers)
                    except ConnectionRefusedError:
                        # 只把真实上游拒绝转换成网关 503。记录失败尝试，不伪造成功字节。
                        relay.refused.append((time.monotonic(),self.path))
                        self.send_error(503)
                        return
                    resp = conn.getresponse()
                    payload = resp.read()
                    relay.events.append((self.command,self.path,resp.status))
                    if self.command=="PUT" and relay.mode=="hold":
                        relay.barrier.wait(timeout=3)
                        if not relay.release.wait(timeout=3):
                            raise RuntimeError("慢 PUT 屏障超时")
                    if self.command=="PUT" and relay.mode in ("drop","corrupt"):
                        self.close_connection=True
                        return
                    if self.command=="GET" and relay.mode=="corrupt" and payload:
                        payload = bytes([payload[0]^1])+payload[1:]
                    held=False
                    if self.command=="GET":
                        relay.reads.append((self.headers.get("Range"),resp.status,len(payload)))
                        if relay.mode=="saturate":
                            held=True
                            relay.arrivals.release()
                            if not relay.release_all.wait(5):
                                raise RuntimeError("4.5 并发屏障未释放")
                        elif len(relay.reads)==getattr(relay,"block_read",None):
                            held=True
                            relay.blocked.set()
                            if not relay.resume_get.wait(5):
                                raise RuntimeError("4.3 第三片未放行")
                    self.send_response(200 if relay.mode=="ignored" else resp.status)
                    if resp.getheader("Content-Range"):
                        value = resp.getheader("Content-Range")
                        self.send_header("Content-Range","bytes 0-0/1" if relay.mode=="wrong-range" else value)
                    self.send_header("Content-Length",resp.getheader("Content-Length") if self.command=="HEAD" else str(len(payload)))
                    if self.close_connection:
                        self.send_header("Connection","close")
                    self.end_headers()
                    if self.command=="GET" and relay.mode=="truncate-once":
                        # 保持原 Content-Length，只发半个分片。下一次必须重新取相同范围。
                        relay.mode=""
                        self.wfile.write(payload[:len(payload)//2])
                        self.close_connection=True
                        return
                    try:
                        self.wfile.write(payload)
                    except (BrokenPipeError,ConnectionResetError):
                        # 失租或取消时客户端可能先于屏障放行关闭上游连接。
                        if not held:
                            raise
                        self.close_connection=True

            do_GET = do_PUT = do_HEAD = forward

        with http.server.ThreadingHTTPServer(("127.0.0.1",0),Relay) as relay:
            relay.mode, relay.events, relay.reads = "", [], []
            relay.shutdown_origin, relay.restart_origin, relay.refused = shutdown, restart, []
            thread = threading.Thread(target=relay.serve_forever,daemon=True)
            thread.start()
            env.update(MCD_S3_ENDPOINT=f"http://127.0.0.1:{relay.server_port}",MCD_S3_BUCKET=bucket,
                       MCD_S3_REGION="us-east-1",MCD_S3_ACCESS_KEY=user,MCD_S3_SECRET_KEY=secret)
            try:
                yield relay
            finally:
                relay.shutdown()
                thread.join()


def check_storage(server, sql, auth, stranger, request, require, await_sql, wait_ready, binary, tmp, env, origin, ranges=False, resume=False, race=None, leases=False, outage=False, baseline=False, cache=None, stage=None):
    root = "/api/v1/tenants/1"
    folder = request(root+"/folders/root/children",201,auth,{"name":"remote"})["id"]
    port = int(env["MCD_PORT"])

    def upload(data, mode="", name="menu.bin", chunk=65536):
        uid = str(uuid.uuid4())
        path = root+"/uploads/"+uid
        request(path,201,auth,dict(folder_id=folder,filename=name,file_size_bytes=len(data),
                                   part_size_bytes=chunk),method="PUT")
        origin.mode=mode
        before = len(origin.events)
        for i in range(0,len(data),chunk):
            request(path+f"/parts/{i//chunk}",503 if mode=="deny" else 201,auth,
                    data[i:i+chunk],"application/octet-stream","PUT")
            if mode=="deny":
                require(origin.events[before:][0][2]==403,"未触发远端 PUT 拒绝")
                require(sql(f"SELECT count(*) FROM upload_parts WHERE upload_id='{uid}'")=="0","失败写入登记了分片")
                origin.mode=""
                request(path+"/publish",409,auth,dict(base_version_id=None))
                return
        request(path+"/complete",202,auth,dict(file_sha256=hashlib.sha256(data).hexdigest()))
        expected = "failed" if mode=="corrupt" else "verified"
        await_sql(sql,f"SELECT 1 FROM upload_sessions WHERE upload_id='{uid}' AND verification_status='{expected}'")
        origin.mode=""
        events = origin.events[before:]
        if mode:
            require(any(m=="HEAD" and s==200 for m,_,s in events),"未观察到丢响应后的 HEAD")
        if mode=="corrupt":
            require(sql(f"SELECT verification_error FROM upload_sessions WHERE upload_id='{uid}'")=="part_corrupt",
                    "同长度错误内容未识别")
            request(path+"/publish",409,auth,dict(base_version_id=None))
        return path

    def read(file, data, version):
        start = len(origin.events)
        with contextlib.closing(http.client.HTTPConnection("127.0.0.1",port,timeout=8)) as conn:
            conn.request("GET",root+f"/files/{file}/content",headers={"Authorization":auth})
            resp = conn.getresponse()
            body = resp.read()
            require(resp.status==200 and resp.getheader("X-Version-Id")==version,
                    f"下载状态或版本错误 {resp.status}")
            require(len(body)==len(data) and hashlib.sha256(body).digest()==hashlib.sha256(data).digest(),
                    f"src/download.hpp 预期 {len(data)} 字节，实际 {len(body)} 或摘要不符")
        events = origin.events[start:]
        require(len(events)==(len(data)+65535)//65536 and all(m=="GET" and "/tenants/1/chunks/" in p
                and s==200 for m,p,s in events),f"回源证据不符 {events}")

    small = request(upload(b"",name="empty")+"/publish",201,auth,dict(base_version_id=None))["data"]
    read(small["file_id"],b"",small["version_id"])
    current = None
    total = 0
    for n in range(1,8):
        v7 = bytes([n,0,255])* (50000 if n==7 else n)
        total += len(v7)
        path = upload(v7,"drop" if n==7 else "")
        result = request(path+"/publish",201,auth,dict(base_version_id=current))["data"]
        current,file = result["version_id"],result["file_id"]
    if stage and stage.startswith(("7.", "8.")):
        from check_cluster import cluster
        return cluster(stage, server, binary, tmp, env, cache, origin, sql, auth, stranger,
                       root, folder, upload, file, current, total, v7, require, await_sql)
    # 复用应用查询，加入一万份背景清单观察租户过滤与索引。数据仅在本事务内可见。
    query = (Path(__file__).resolve().parents[2]/"sql/download_current.sql").read_text()
    part_query = (Path(__file__).resolve().parents[2]/"sql/download_parts.sql").read_text()
    manifest = sql(f"SELECT manifest_id FROM file_versions WHERE version_id='{current}' AND tenant_id=1")
    # 与生产代码嵌入同一份 SQL。用已被替换的版本观察主键定位，不硬编码优化器选型。
    history_plan = ""
    if resume:
        history = (Path(__file__).resolve().parents[2]/"sql/download_version.sql").read_text()
        previous = sql(f"SELECT version_id FROM file_versions WHERE tenant_id=1 AND file_id={file} AND version_number=6")
        history_plan = f"""PREPARE history(bigint,bigint,bigint,uuid) AS {history};
            SELECT '4.3 EXPLAIN history';
            EXPLAIN (ANALYZE, BUFFERS) EXECUTE history(1,{file},{folder},'{previous}');"""
    print(sql(f"""BEGIN;
        INSERT INTO files(tenant_id,folder_id,filename,current_version_id)
            SELECT 88,1,i::text,gen_random_uuid() FROM generate_series(1,10000) i;
        INSERT INTO file_versions(tenant_id,file_id,version_id,version_number,manifest_id,created_by)
            SELECT tenant_id,file_id,current_version_id,1,gen_random_uuid(),42 FROM files WHERE tenant_id=88;
        INSERT INTO upload_manifests(tenant_id,manifest_id,upload_id,verification_revision,file_size_bytes,sha256,parts)
            SELECT tenant_id,manifest_id,gen_random_uuid(),1,0,decode(repeat('00',32),'hex'),'[]'::jsonb
            FROM file_versions WHERE tenant_id=88;
        ANALYZE files; ANALYZE file_versions; ANALYZE upload_manifests;
        EXPLAIN (ANALYZE, BUFFERS) SELECT current_version_id FROM files
            WHERE tenant_id=1 AND file_id={file} AND folder_id={folder} FOR SHARE;
        EXPLAIN (ANALYZE, BUFFERS) SELECT 1 FROM file_versions
            WHERE tenant_id=1 AND file_id={file} AND version_id='00000000-0000-0000-0000-000000000000';
        PREPARE download(bigint,bigint,bigint) AS {query};
        EXPLAIN (ANALYZE, BUFFERS) EXECUTE download(1,{file},{folder});
        PREPARE parts(bigint,uuid,int,int) AS {part_query};
        EXPLAIN (ANALYZE, BUFFERS) EXECUTE parts(1,'{manifest}',1,2);
        {history_plan}
        ROLLBACK;"""))
    content = root+f"/files/{file}/content"
    start = len(origin.events)
    request(content,401)
    request(content,404,stranger)
    request(content.replace("tenants/1","tenants/2"),404,auth)
    require(len(origin.events)==start,"越权请求触发了回源")
    request(root+"/members",201,auth,{"user_id":91,"role":"member"})
    request(root+f"/folders/{folder}/acl/91",200,auth,{"permission":"deny"},method="PUT")
    request(content,404,stranger)
    require(len(origin.events)==start,"目录 ACL 拒绝后仍触发 GET")
    read(file,v7,current)

    if ranges:
        from check_range import check_range
        check_range(port,content,root+f"/files/{small['file_id']}/content",v7,current,auth,stranger,origin,require)

    # 两个 PUT 都已落到源站，但 HTTP 响应还没放行。此时读取上传进度必须成功。
    slow = root+"/uploads/"+str(uuid.uuid4())
    request(slow,201,auth,dict(folder_id=folder,filename="slow.bin",file_size_bytes=2,
                               part_size_bytes=1),method="PUT")
    origin.mode="hold"
    origin.barrier,origin.release=threading.Barrier(3),threading.Event()
    with concurrent.futures.ThreadPoolExecutor(3) as workers:
        tasks=[workers.submit(request,slow+"/parts/"+str(i),201,auth,b"x","application/octet-stream","PUT")
               for i in range(2)]
        try:
            origin.barrier.wait(timeout=3)
            workers.submit(request,slow,200,auth).result(timeout=2)
            require(all(not f.done() for f in tasks),"PUT 屏障意外释放")
        finally:
            origin.release.set()
        for f in tasks:
            f.result()
    origin.mode=""
    print("通过 4.1 两个慢 PUT 同时等待，进度查询在放行前完成")
    upload(b"denied","deny")
    upload(b"bad","corrupt")
    read(file,v7,current)
    print("通过 4.1 空文件、权限隔离、远端拒写、PUT 丢响应与延迟校验")

    v8 = bytes(range(256))*1101
    candidate = upload(v8)
    key = str(uuid.uuid4())
    params = dict(base_version_id=current)

    def publish():
        return request(candidate+"/publish",201,auth,params,key=key)

    # 先观察会话已执行发布写入并等待 advisory lock，再杀进程，避免碰运气。
    sql("""CREATE FUNCTION pause_commit() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN PERFORM pg_advisory_xact_lock(2304); RETURN NEW; END $$;
           CREATE TRIGGER pause_commit AFTER UPDATE OF publish_status ON upload_sessions
           FOR EACH ROW EXECUTE FUNCTION pause_commit()""")
    with concurrent.futures.ThreadPoolExecutor(1) as pool, sql.gate():
        future = pool.submit(publish)
        pid = int(await_sql(sql,"SELECT pid FROM pg_stat_activity WHERE application_name='mooncakedisk' AND wait_event='advisory'"))
        start = time.monotonic()
        server.kill()
        server.wait(4)
    try:
        future.result()
    except (ConnectionError,urllib.error.URLError):
        pass
    else:
        raise AssertionError("0.1 未中断发布请求")
    await_sql(sql,f"SELECT 1 WHERE NOT EXISTS (SELECT FROM pg_stat_activity WHERE pid={pid})")
    require(sql(f"SELECT current_version_id FROM files WHERE file_id={file}")==current,"0.1 新版提前可见")
    require(sql("SELECT published_bytes FROM tenant_quotas WHERE tenant_id=1")==str(total),"0.1 提前扣费")
    restart = tmp/"fresh-api"
    restart.mkdir()
    # 单独保存压测期间的服务日志，避免 C++ 缓冲输出插入 Python 的逐请求 JSON 中间。
    with contextlib.ExitStack() as stack:
        output=stack.enter_context((tmp/"api.log").open("wb")) if getattr(cache,"benchmark",False) else None
        second=stack.enter_context(sp.Popen([binary],cwd=restart,env=env,stdout=output))
        try:
            wait_ready(second)
            read(file,v7,current)
            print(f"通过 0.1 API {server.pid} 提交前退出，新进程 {second.pid} 从 MinIO 读回 v7，耗时 {time.monotonic()-start:.3f}s")
            if resume:
                from check_resume import interrupt_v7
                reconnect = interrupt_v7(port,content,root+f"/folders/{folder}/acl/91",auth,stranger,
                                          request,require,origin,tmp,v7,current,small["version_id"],sql,race)
            if cache:
                # 发布前强制保留旧指针，发布路径没有 Redis 写权限。
                pointer=f"mcd:1:1:current:{file}"
                require(cache.cli("SET",pointer,current)=="OK","预置 v7 失败")
                require(cache.cli("ACL","SETUSER","default","-set")=="OK","阻止刷新失败")
            # 让数据库快照证明提交完成，客户端不读取 HTTP 响应。按首次快照验证重放。
            payload = json.dumps(params).encode()
            start = time.monotonic()
            with socket.create_connection(("127.0.0.1",port),timeout=4) as sock:
                sock.sendall((f"POST {candidate}/publish HTTP/1.1\r\nHost: localhost\r\nAuthorization: {auth}\r\n"
                              f"Idempotency-Key: {key}\r\nContent-Type: application/json\r\n"
                              f"Content-Length: {len(payload)}\r\nConnection: close\r\n\r\n").encode()+payload)
                original = json.loads(await_sql(sql,f"""SELECT response_body FROM idempotency_records
                    WHERE tenant_id=1 AND operation='publish' AND user_id=42 AND idempotency_key='{key}'
                    AND response_status=201"""))
            require(original["data"]["version_number"]==8 and publish()==original,"0.2 重放变化")
            require(sql(f"SELECT count(*) FROM file_versions WHERE file_id={file}")=="8","0.2 版本重复")
            require(sql("SELECT published_bytes FROM tenant_quotas WHERE tenant_id=1")==str(total+len(v8)),
                    "0.2 配额重复")
            read(file,v8,original["data"]["version_id"])
            print(f"通过 0.2 API {second.pid} 丢响应，同键恢复唯一 v8，配额一次，耗时 {time.monotonic()-start:.3f}s")
            if cache:
                require(cache.cli("GET",pointer)==current,"5.7 旧指针被刷新")
                require(cache.cli("SET",pointer,"invalid").startswith("NOPERM"),"5.7 刷新未受阻")
                cache.cli("ACL","SETUSER","default","+set")
                # 写拒绝触发熔断，等待冷却期结束，保持 v8 首片冷态。
                time.sleep(.30)
                print("5.7 Redis 保持 v7，首次 latest=v8，重放结算一次")
                from check_cache import verify
                verify(cache,stage,port,content,auth,stranger,request,require,await_sql,sql,origin,
                       original["data"]["version_id"],v8,file,folder,second.pid,env,upload)
            if ranges:
                from check_range import check_offsets
                sample = bytes(range(26))
                sample_path = upload(sample,name="offset.bin",chunk=8)
                item = request(sample_path+"/publish",201,auth,dict(base_version_id=None))["data"]
                check_offsets(port,root+f"/files/{item['file_id']}/content",sample,auth,origin,require)
            if resume:
                reconnect()
            if baseline:
                from baseline import measure
                origin.mode="benchmark"
                try:
                    measure(port,content,auth,origin,sql,require,await_sql,original["data"]["version_id"],v8,second.pid)
                finally:
                    origin.mode=""
            if outage:
                from check_outage import check_outage
                check_outage(port,content,auth,origin,sql,require,await_sql,original["data"]["version_id"],
                             v8,second.pid,tmp,request)
            if leases:
                from check_leases import check_leases
                check_leases(port,content,auth,origin,sql,require,await_sql,race,current,v7,
                             original["data"]["version_id"],v8,second.pid,tmp)
        finally:
            second.terminate()
