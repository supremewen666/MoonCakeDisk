"""3.4 只用真实 PostgreSQL 与 HTTP 观察事务边界。触发器只安装在隔离集群内。"""
import concurrent.futures
import subprocess as sp
import urllib.error
import hashlib
import json
import socket
import time
import uuid


def check_accounting(sql, auth, member, request, require, await_sql, race, port, storage,
                     server, wait_ready, binary, tmp, env):
    root = "/api/v1/tenants/1"
    folder = request(root + "/folders/root/children", 201, auth, {"name": "quota"})["id"]
    key = str(uuid.uuid4())
    members = root + "/members"
    data = dict(user_id=91, role="member")
    first = request(members, 201, auth, data, key=key)
    require(first == request(members, 201, auth, data, key=key), "成员操作未重放")
    request(members, 409, auth, dict(user_id=92, role="member"), key=key)
    sql("UPDATE tenant_quotas SET quota_limit_bytes=4 WHERE tenant_id=1")

    def balance(published, uploading, reserved=0):
        row = sql("""SELECT published_bytes,uploading_bytes,reserved_bytes
                   FROM tenant_quotas WHERE tenant_id=1""")
        require(row == f"{published}|{uploading}|{reserved}", f"配额期望 {published}|{uploading}|{reserved} 实际 {row}")
        require(row == sql("SELECT published_bytes,uploading_bytes,reserved_bytes FROM quota_facts WHERE tenant_id=1"),
                "聚合和明细不一致")

    def create(owner=auth):
        path = root + "/uploads/" + str(uuid.uuid4())
        request(path,201,owner,dict(folder_id=folder,filename="menu.pdf",file_size_bytes=4,part_size_bytes=4),
                method="PUT")
        return path

    def put(path, status=201, owner=auth):
        return request(path+"/parts/0",status,owner,b"abcd","application/octet-stream","PUT")

    def verify(path, owner=auth):
        request(path+"/complete",202,owner,dict(file_sha256=hashlib.sha256(b"abcd").hexdigest()))
        await_sql(sql,f"""SELECT 1 FROM upload_sessions WHERE tenant_id=1
            AND upload_id='{path.split('/')[-1]}' AND verification_status='verified'""",timeout=5)

    def publish(path, base, token, status=201, owner=auth):
        return request(path+"/publish",status,owner,dict(base_version_id=base),key=token)

    # 控制首个预留事务尚未提交，另一个合法上传必须等待。失败方不能创建任何物理对象。
    a, b = create(), create()
    sql("""CREATE FUNCTION pause_quota() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN PERFORM pg_advisory_xact_lock(2304); RETURN NEW; END $$;
           CREATE TRIGGER pause AFTER INSERT ON quota_reservations FOR EACH ROW EXECUTE FUNCTION pause_quota()""")
    _, rejected = race(sql,lambda:put(a),lambda:put(b,409))
    require(rejected["code"]=="QUOTA_EXCEEDED" and len(list(storage.iterdir()))==1, "超卖或失败方落盘")
    sql("DROP TRIGGER pause ON quota_reservations")
    put(a,200)
    balance(0,4)
    verify(a)
    publish(a,None,"broken",400)
    # 相同 Key 用在不同操作、不同用户的请求中必须彼此独立。
    created = publish(a,None,key)
    v1 = created["data"]["version_id"]
    require(publish(a,None,key)==created, "创建重放不一致")
    balance(4,0)
    sql("UPDATE tenant_quotas SET quota_limit_bytes=128 WHERE tenant_id=1")

    # 模拟磁盘迟到的 Worker，强制预留在提交后立即失效，不需要 sleep 10 秒。
    sql("""CREATE FUNCTION expire_token() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN NEW.created_at=now()-interval '12 seconds'; NEW.expires_at=now()-interval '2 seconds';
           RETURN NEW; END $$;
           CREATE TRIGGER expire BEFORE INSERT ON quota_reservations FOR EACH ROW EXECUTE FUNCTION expire_token()""")
    require(put(b,409)["code"]=="RESERVATION_EXPIRED", "旧令牌仍能确认分片")
    sql("DROP TRIGGER expire ON quota_reservations")
    balance(4,0)
    require(len(list(storage.iterdir()))==1, "确认失败的对象未清理")
    put(b)
    verify(b)
    balance(4,4)
    print("通过 3.4 · 满额重传、并发超卖保护、过期 UUID、跨操作键作用域")

    # 先让保存快照失败。指针、版本、配额和占位应全部回滚。
    k2 = str(uuid.uuid4())
    sql("""CREATE FUNCTION drop_result() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN RETURN NULL; END $$;
           CREATE TRIGGER skip BEFORE UPDATE ON idempotency_records FOR EACH ROW EXECUTE FUNCTION drop_result()""")
    publish(b,v1,k2,503)
    sql("DROP TRIGGER skip ON idempotency_records")
    require(sql(f"SELECT count(*) FROM idempotency_records WHERE idempotency_key='{k2}'")=="0","遗留占位")
    require(sql("SELECT current_version_id FROM files WHERE tenant_id=1")==v1, "快照失败后指针未回滚")
    balance(4,4)

    sql("""CREATE TRIGGER pause AFTER INSERT ON idempotency_records
           FOR EACH ROW EXECUTE FUNCTION pause_quota()""")
    first, second = race(sql,lambda: publish(b,v1,k2),lambda: publish(b,v1.upper(),k2))
    require(first==second, "同键竞争响应不一致")
    sql("DROP TRIGGER pause ON idempotency_records")
    require(publish(a,v1,k2,409)["error"]=="idempotency_conflict","同键不同会话未拒绝")
    require(publish(b,None,k2,409)["error"]=="idempotency_conflict","同键不同基准未拒绝")
    require(publish(b,v1,str(uuid.uuid4()))==first,"换键重放失败")
    balance(8,0)
    print("通过 3.4 · 快照写失败回滚、真实并发同键仲裁、规范化、异参冲突与业务兜底")

    def prepared(owner=auth):
        path = create(owner)
        put(path,owner=owner)
        verify(path,owner)
        return path

    current = first["data"]["version_id"]
    stale_path = prepared()
    stale_key = str(uuid.uuid4())
    stale = publish(stale_path,v1,stale_key,409)
    require(stale["code"]=="STALE_VERSION", "应保留确定性版本冲突")
    for number in range(3,8):
        record = publish(prepared(),current,str(uuid.uuid4()))["data"]
        require(record["version_number"]==number,"历史版本不连续")
        current = record["version_id"]
    require(publish(stale_path,v1,stale_key,409)==stale,"版本变化后未重放首次冲突")
    balance(28,4)

    # 0.2 保持连接但不读响应。从独立事务确认 v8 已提交后关闭 socket，模拟客户端丢失响应。
    path = prepared(member)
    payload = json.dumps(dict(base_version_id=current)).encode()
    start = time.monotonic()
    with socket.create_connection(("127.0.0.1",port),timeout=3) as sock:
        sock.sendall((f"POST {path}/publish HTTP/1.1\r\nHost: localhost\r\nAuthorization: {member}\r\n"
                      f"Idempotency-Key: {key}\r\nContent-Type: application/json\r\n"
                      f"Content-Length: {len(payload)}\r\nConnection: close\r\n\r\n").encode()+payload)
        original = json.loads(await_sql(sql,f"""SELECT response_body FROM idempotency_records
            WHERE tenant_id=1 AND user_id=91 AND operation='publish' AND idempotency_key='{key}'
            AND response_status=201"""))
    require(original["data"]["version_number"]==8, "未能确认首次 v8 提交")
    balance(32,4)
    require(publish(path,current,key,owner=member)==original, "丢响应后返回了其他版本")
    balance(32,4)
    require(sql("SELECT count(*) FROM file_versions WHERE tenant_id=1")=="8","重复产生版本")
    print(f"通过 0.2 发布阶段 · v8 提交后丢弃响应，同键恢复原始结果，配额只转一次，耗时 {time.monotonic()-start:.3f}s")
    v9 = publish(stale_path,original["data"]["version_id"],str(uuid.uuid4()))["data"]
    require(v9["version_number"]==9,"新键未允许用户确认新基准")
    sql(f"""UPDATE idempotency_records SET created_at=now()-interval '25 hours',expires_at=now()-interval '1 hour'
            WHERE tenant_id=1 AND user_id=91 AND idempotency_key='{key}'""")
    require(publish(path,current,key,owner=member)==original,"过期重放没有返回 v8")
    request(f"{root}/folders/{folder}/acl/91",200,auth,dict(permission="deny"),method="PUT")
    publish(path,current,key,404,member)
    balance(36,0)

    # 注入超时会话、无人回收的旧预留和过期幂等键。等待独立后台轮次，不能依靠再次访问触发。
    idle = create()
    put(idle)
    sql(f"""UPDATE upload_sessions SET created_at=now()-interval '8 days' WHERE upload_id='{idle.split('/')[-1]}';
        UPDATE tenant_quotas SET reserved_bytes=reserved_bytes+3 WHERE tenant_id=1;
        INSERT INTO quota_reservations(tenant_id,upload_id,part_number,reserved_bytes,created_at,expires_at)
            VALUES(1,gen_random_uuid(),0,3,now()-interval '20 seconds',now()-interval '10 seconds');
        UPDATE idempotency_records SET created_at=now()-interval '25 hours',expires_at=now()-interval '1 hour'
            WHERE idempotency_key='{k2}'""")
    await_sql(sql,f"""SELECT 1 FROM tenant_quotas WHERE tenant_id=1 AND uploading_bytes=0 AND reserved_bytes=0
        AND NOT EXISTS(SELECT FROM idempotency_records WHERE idempotency_key='{k2}')""",timeout=6)
    balance(36,0)
    print("通过 3.4 · 24 小时后业务兜底、重放复核 ACL、过期预留与未发布会话回收")

    # F6 在占位完成、业务尚未执行时终止整个服务。会话与配额都必须保持原样。
    crash = prepared()
    token = str(uuid.uuid4())
    sql("""CREATE TRIGGER pause AFTER INSERT ON idempotency_records
           FOR EACH ROW EXECUTE FUNCTION pause_quota()""")
    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool, sql.gate():
        task = pool.submit(publish, crash, v9["version_id"], token)
        pid = int(await_sql(sql, """SELECT pid FROM pg_stat_activity WHERE
            application_name='mooncakedisk' AND wait_event='advisory'"""))
        start = time.monotonic()
        server.kill()
        server.wait(timeout=3)
    try:
        task.result()
    except (ConnectionError, urllib.error.URLError):
        pass
    else:
        raise AssertionError("占位阶段终止进程后意外收到成功响应")
    await_sql(sql,f"SELECT 1 WHERE NOT EXISTS(SELECT FROM pg_stat_activity WHERE pid={pid})")
    sql("DROP TRIGGER pause ON idempotency_records")
    require(sql(f"SELECT count(*) FROM idempotency_records WHERE idempotency_key='{token}'")=="0", "遗留占位")
    balance(36,4)
    # 在另一个租户注入一字节差异，重启后的首次后台对账应告警且不改写账面。
    other = int(sql("SELECT min(tenant_id) FROM tenants WHERE tenant_id<>1"))
    sql(f"UPDATE tenant_quotas SET published_bytes=1 WHERE tenant_id={other}")
    log = tmp / "quota-audit.log"
    with log.open("w") as output, sp.Popen([binary],cwd=tmp,env=env,stdout=output,stderr=sp.STDOUT) as restarted:
        try:
            wait_ready(restarted)
            require(publish(crash,v9["version_id"],token)["data"]["version_number"]==10, "占位回滚后重试失败")
            balance(40,0)
            print(f"通过 F6 · API PID {server.pid} 占位后终止，恢复耗时 {time.monotonic()-start:.3f}s")
            # 等到至少一轮定时维护实际执行，日志可在服务关闭时刷新。
            sql(f"""UPDATE idempotency_records SET created_at=now()-interval '2 days',
                    expires_at=now()-interval '1 day' WHERE idempotency_key='{token}'""")
            await_sql(sql,f"SELECT 1 WHERE NOT EXISTS(SELECT FROM idempotency_records WHERE idempotency_key='{token}')",5)
        finally:
            restarted.terminate()
    require(f"quota_drift tenant_id={other}" in log.read_text(), "未观察到对账告警")
    require(sql(f"SELECT published_bytes FROM tenant_quotas WHERE tenant_id={other}")=="1", "对账不应自动修复")
    print("通过 F10 · 单快照发现差异，只告警不改账")
