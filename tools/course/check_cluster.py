"""B2 隔离集群。端口、进程、私钥和测试屏障都归本轮临时目录所有。"""

import contextlib
import hashlib
import http.client as http
import json
import os
import socket
import subprocess as sp
import threading
import time
import uuid


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def stop(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(4)
        except sp.TimeoutExpired:
            proc.kill()
            proc.wait()


def connect(port, tls=None):
    if tls:
        return http.HTTPSConnection("127.0.0.1", port, context=tls, timeout=5)
    return http.HTTPConnection("127.0.0.1", port, timeout=5)


def exchange(port, path, auth=None, tls=None, body=None, **headers):
    if auth:
        headers["Authorization"] = auth
    if body is not None:
        headers["Content-Type"] = "application/json"
    with contextlib.closing(connect(port, tls)) as conn:
        conn.request("GET" if body is None else "POST", path, body, headers)
        response = conn.getresponse()
        return response.status, response.headers, response.read()


def ready(proc, port, tls=None):
    end = time.monotonic() + 4
    last = None
    while proc.poll() is None and time.monotonic() < end:
        try:
            last = exchange(port, "/health", tls=tls)[0]
            if last == 200:
                return
        except OSError as error:
            last = error
        time.sleep(0.02)
    raise RuntimeError(f"进程 {proc.pid} 在 {port} 未就绪 {last}")


def cluster(
    stage,
    server,
    binary,
    tmp,
    env,
    cache,
    origin,
    sql,
    auth,
    stranger,
    root,
    folder,
    upload,
    file,
    current,
    total,
    v7,
    require,
    await_sql,
):
    a, b = int(env["MCD_PORT"]), free_port()
    path = root + f"/files/{file}/content"
    fixed = path + "?version_id=" + current
    with contextlib.ExitStack() as stack:

        def launch(port):
            work = tmp / str(port)
            work.mkdir(exist_ok=True)
            proc = sp.Popen([binary], cwd=work, env=dict(env, MCD_PORT=str(port), MCD_VERIFIER="0"))
            stack.callback(stop, proc)
            ready(proc, port)
            return proc

        if stage == "7.1":
            # 让 A 的校验停在真实 MinIO GET。审计已提交的状态迁移，避免 B 重领后
            # 状态又变回 verifying，单次 SELECT 恰好漏掉中间的 pending。
            import concurrent.futures

            sql("""CREATE TABLE b2_moves (old_status text, new_status text);
                   CREATE FUNCTION b2_audit() RETURNS trigger LANGUAGE plpgsql AS $$
                   BEGIN INSERT INTO b2_moves VALUES (OLD.verification_status, NEW.verification_status);
                   RETURN NEW; END $$;
                   CREATE TRIGGER audit_worker AFTER UPDATE OF verification_status ON upload_sessions
                   FOR EACH ROW EXECUTE FUNCTION b2_audit()""")
            origin.blocked, origin.resume_get = threading.Event(), threading.Event()
            origin.block_read = len(origin.reads) + 1
            with concurrent.futures.ThreadPoolExecutor(1) as pool:
                pending = pool.submit(upload, b"single-worker", name="owner.bin")
                try:
                    require(origin.blocked.wait(3), "7.1 未进入正在校验的 GET")
                    require(
                        sql("SELECT count(*) FROM upload_sessions WHERE verification_status='verifying'")
                        == "1",
                        "7.1 缺少正在校验的会话",
                    )
                    peer = launch(b)
                    exchange(b, "/api/v1/me", auth)
                finally:
                    origin.resume_get.set()
                pending.result(timeout=5)
            moves = sql("SELECT count(*) FROM b2_moves WHERE old_status='verifying' AND new_status='pending'")
            require(moves == "0", f"7.1 B 启动重置了 A 的校验任务 {moves} 次")
            print("7.1 校验进行中启动 B，verifying 回退次数", moves)
        else:
            peer = launch(b)
        print(stage, "A", server.pid, a, "B", peer.pid, b, flush=True)
        # 91 是企业 4 管理员，在企业 1 没有成员资格。两边都必须重新走权限查询。
        if stage == "7.1":
            status, _, created = exchange(
                a, root + "/folders/root/children", auth, body=b'{"name":"live-peer"}'
            )
            require(status == 201, "双实例在线时 A 未创建目录")
            folder = json.loads(created)["id"]
        directory = root + f"/folders/{folder}"
        for port in (a, b):
            status, _, data = exchange(port, directory, auth)
            require(
                status == 200 and json.loads(data)["name"] == ("live-peer" if stage == "7.1" else "remote"),
                "7.1 目录不可见",
            )
            require(exchange(port, directory, stranger)[0] == 404, "7.1 跨租户目录泄露")
            require(exchange(port, fixed, stranger)[0] == 404, "7.1 越权读版本")
        if stage == "7.1":
            print("7.1 A 创建，B 可见，两端拒绝跨租户访问")
            return

        gateway, tls = a, None
        if stage.startswith("8."):
            from check_gateway import Gateway

            edge = Gateway(stack, tmp, a, b, cache.measure)
            gateway, tls = edge.port, edge.client
            if stage != "8.2":
                return edge.verify(
                    stage, fixed, auth, stranger, v7, current, require, server, peer, launch, cache.measure
                )

        v8 = bytes(range(256)) * 1101
        publish = upload(v8) + "/publish"
        key = str(uuid.uuid4())
        payload = json.dumps({"base_version_id": current}).encode()
        headers = {"Idempotency-Key": key, "Content-Type": "application/json", "Authorization": auth}
        # 只缩短临时库租约。被杀进程不会执行析构，证明恢复不依赖其清理回调。
        sql("CREATE OR REPLACE FUNCTION lease_ms() RETURNS integer LANGUAGE sql AS $$ SELECT 3000 $$")
        prefix = tmp / "persisted"
        if stage != "7.2":
            # 轮询下先观察两次真实路由，下一次必须是 A。第三片被截住后再核实租约。
            if tls:
                edge.before_a(auth, require)
            origin.blocked, origin.resume_get = threading.Event(), threading.Event()
            stack.callback(origin.resume_get.set)
            origin.block_read = len(origin.reads) + 3
            stream = stack.enter_context(contextlib.closing(connect(gateway, tls)))
            stream.request("GET", path, headers={"Authorization": auth})
            response = stream.getresponse()
            require(response.status == 200 and response.getheader("X-Version-Id") == current, "未绑定 v7")
            if tls:
                require(response.getheader("X-Route") == f"127.0.0.1:{a}", "未命中 A")
            with prefix.open("wb") as target:
                target.write(response.read(len(v7) // 2))
                target.flush()
                os.fsync(target.fileno())
            offset = prefix.stat().st_size
            require(offset == 75000 and origin.blocked.wait(2), "第三片未阻塞或落盘长度错误")
            lease = await_sql(sql, f"SELECT lease_id FROM read_leases WHERE version_id='{current}'")
            print(stage, "fsync", offset, "lease", lease, flush=True)

        # 旧指针与真实发布结果冲突。通过服务端回调标记和另一条数据库连接双重确认。
        pointer = f"mcd:1:1:current:{file}"
        require(cache.cli("SET", pointer, current) == "OK", "旧指针设置失败")
        require(
            cache.cli("ACL", "SETUSER", "default", "-set") == "OK"
            and cache.cli("SET", pointer, "invalid").startswith("NOPERM"),
            "未阻断 Redis 刷新",
        )
        (tmp / "arm-publish").touch()
        writer = stack.enter_context(contextlib.closing(connect(a)))
        writer.request("POST", publish, payload, headers)
        snapshot = json.loads(
            await_sql(
                sql,
                f"""SELECT response_body FROM idempotency_records
            WHERE tenant_id=1 AND user_id=42 AND operation='publish' AND idempotency_key='{key}'
            AND response_status=201""",
            )
        )
        marker = tmp / "publish-committed"
        end = time.monotonic() + 1
        while (not marker.exists() or not marker.stat().st_size) and time.monotonic() < end:
            time.sleep(0.005)
        require(marker.exists() and marker.read_text(), "7.2 未进入回复前屏障")
        version = snapshot["data"]["version_id"]
        require(snapshot["data"]["version_number"] == 8, "7.2 版本号错误")
        start = time.monotonic()
        server.kill()
        require(server.wait(2) == -9, "A 未被杀死")
        try:
            writer.getresponse()
            raise AssertionError("7.2 提交响应已发出")
        except (http.RemoteDisconnected, ConnectionResetError):
            pass
        if stage != "7.2":
            origin.resume_get.set()
            try:
                response.read()
                raise AssertionError("未观察到原流短读")
            except http.IncompleteRead as short:
                require(offset + len(short.partial) < len(v7), "原流已完成")
        status, _, body = exchange(b, publish, auth, body=payload, **headers)
        require(status == 201 and json.loads(body) == snapshot, "7.2 重放结果变化")
        require(
            sql(f"""SELECT count(*),count(DISTINCT manifest_id) FROM file_versions
                    WHERE tenant_id=1 AND file_id={file}""")
            == "8|8",
            "版本或清单重复",
        )
        require(
            sql(f"""SELECT ref_count FROM manifest_refs JOIN file_versions USING(tenant_id,manifest_id)
                    WHERE tenant_id=1 AND version_id='{version}'""")
            == "1",
            "重复增加清单引用",
        )
        require(
            sql("SELECT published_bytes FROM tenant_quotas WHERE tenant_id=1") == str(total + len(v8)),
            "重复结算",
        )
        require(cache.cli("GET", pointer) == current, "旧指针已变化")
        require(cache.cli("ACL", "SETUSER", "default", "+set") == "OK", "未恢复 Redis")
        print(
            "7.2",
            marker.read_text(),
            "v8",
            version,
            "bytes",
            total + len(v8),
            "replay_ms",
            round(1000 * (time.monotonic() - start)),
            flush=True,
        )
        target = gateway if tls else b
        if stage != "7.2":
            status, h, tail = exchange(target, fixed, auth, tls, Range=f"bytes={offset}-")
            elapsed = time.monotonic() - start
            require(
                status == 206
                and h["Content-Range"] == f"bytes {offset}-{len(v7) - 1}/{len(v7)}"
                and h["X-Version-Id"] == current
                and int(h["Content-Length"]) == len(tail)
                and prefix.read_bytes() + tail == v7,
                f"{stage} 续传错误 {status} {h}",
            )
            if tls:
                require(h["X-Route"].endswith(f":{b}") and elapsed < 2, "8.2 接管超时")
            print(
                stage,
                "v7",
                hashlib.sha256(prefix.read_bytes() + tail).hexdigest(),
                "route",
                h["X-Route"] or b,
                "resume_ms",
                round(1000 * elapsed),
            )
        status, h, data = exchange(target, path, auth, tls)
        require(status == 200 and h["X-Version-Id"] == version and data == v8, "乙未读到完整 v8")
        if tls:
            require(
                h["X-Route"].endswith(f":{b}") and time.monotonic() - start < 2, "8.2 新请求未及时切换到 B"
            )
            print("8.2 latest", h["X-Route"], h["X-Gateway-Request"])
        denied, deny_headers, _ = exchange(target, fixed, stranger, tls)
        require(
            denied == 404 and not deny_headers["X-Version-Id"] and not deny_headers["Content-Range"],
            "切换后越权",
        )
        if tls:
            require(deny_headers["X-Route"] == f"127.0.0.1:{b}", "冷却期再次调用 A")
        if stage != "7.2":
            await_sql(
                sql, f"SELECT 1 FROM read_leases WHERE lease_id='{lease}' AND expires_at<=read_clock()", 5
            )
        await_sql(sql, "SELECT 1 WHERE NOT EXISTS (SELECT FROM read_leases WHERE expires_at>read_clock())")
        print(
            stage,
            "v8",
            hashlib.sha256(data).hexdigest(),
            "active",
            sql("SELECT count(*) FROM read_leases WHERE expires_at>read_clock()"),
        )
