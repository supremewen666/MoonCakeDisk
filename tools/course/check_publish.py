"""3.3 使用隔离的真实 PG、对象和 HTTP。测试 SQL 只拼接本夹具生成的标识。"""
import concurrent.futures
import hashlib
import urllib.error
import subprocess as sp
import time
import uuid


def check_publish(server, sql, auth, member, request, require, await_sql, race, wait_ready, binary, tmp, env):
    root = "/api/v1/tenants/1"
    request(root + "/members", 201, auth, {"user_id": 91, "role": "member"})

    def folder(name):
        return request(root + "/folders/root/children", 201, auth, {"name": name})["id"]

    public, private = folder("public"), folder("private")

    def upload(name="menu.pdf", owner=auth, verify=True):
        path = root + "/uploads/" + str(uuid.uuid4())
        content = uuid.uuid4().bytes
        request(path, 201, owner, dict(folder_id=public, filename=name, file_size_bytes=16,
                                      part_size_bytes=16), method="PUT")
        if verify:
            request(path + "/parts/0", 201, owner, content, "application/octet-stream", "PUT")
            request(path + "/complete", 202, owner, dict(file_sha256=hashlib.sha256(content).hexdigest()))
            await_sql(sql, f"SELECT 1 FROM upload_sessions WHERE {where(path)} AND verification_status='verified'")
        return path

    def where(path):
        return "tenant_id=1 AND upload_id='" + path.split("/")[-1] + "'"

    def publish(path, base=None, status=201, owner=auth):
        return request(path + "/publish", status, owner, dict(base_version_id=base))

    def check_head(file_id, version, count):
        state = sql(f"""SELECT f.current_version_id,count(*),max(v.version_number)
            FROM files f JOIN file_versions v USING(tenant_id,file_id)
            WHERE f.tenant_id=1 AND f.file_id={file_id} GROUP BY f.current_version_id""")
        require(state == f"{version}|{count}|{count}", f"当前指针、历史数量或最大序号错误 {state}")

    pending = upload(verify=False)
    for body in [{}, dict(base_version_id=7), dict(base_version_id="v7"), dict(base_version_id=None, user_id=42),
                 b'{"base_version_id":null,"base_version_id":null}']:
        request(pending + "/publish", 400, auth, body)
    request(pending + "/publish", 415, auth, b"{}", "text/plain")
    publish(pending, status=401, owner=None)
    publish(pending, status=409)
    publish(pending, status=404, owner=member)
    publish(pending.replace("tenants/1", "tenants/2"), status=404)
    expired = upload()
    sql(f"UPDATE upload_sessions SET created_at=now()-interval '8 days' WHERE {where(expired)}")
    publish(expired, status=410)
    require(sql("SELECT count(*) FROM files") == "0", "非法请求创建了文件")

    # 在独立事务构造历史，检验目录下同名定位及按 UUID 反查版本的实际执行计划。
    print(sql("""BEGIN;
        INSERT INTO files(tenant_id,folder_id,filename,current_version_id)
            SELECT 88,1,i::text,gen_random_uuid() FROM generate_series(1,10000) i;
        INSERT INTO file_versions(tenant_id,file_id,version_id,version_number,manifest_id,created_by)
            SELECT tenant_id,file_id,current_version_id,1,gen_random_uuid(),42 FROM files WHERE tenant_id=88;
        ANALYZE files;
        ANALYZE file_versions;
        EXPLAIN SELECT file_id FROM files WHERE tenant_id=88 AND folder_id=1 AND filename='999';
        EXPLAIN SELECT f.file_id,f.folder_id,v.version_number FROM file_versions v
            JOIN files f USING(tenant_id,file_id) WHERE v.tenant_id=88 AND v.version_id=
              (SELECT current_version_id FROM files WHERE tenant_id=88 AND folder_id=1 AND filename='999');
        ROLLBACK;"""))

    # 只有最后一个业务写入完成才暂停。race 验证不同连接之间真实存在阻塞关系。
    sql("""CREATE FUNCTION hold_publish() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN PERFORM pg_advisory_xact_lock(2304); RETURN NEW; END $$;
           CREATE TRIGGER pause_publish AFTER UPDATE OF publish_status ON upload_sessions
           FOR EACH ROW EXECUTE FUNCTION hold_publish()""")
    first, other = upload(), upload()
    created, lost = race(sql, lambda: publish(first), lambda: publish(other, status=409))
    require(lost["code"] == "NAME_TAKEN" and created["data"]["version_number"] == 1, "同名创建冲突错误")
    require(publish(first) == created, "首次创建重放不一致")
    request(f"{root}/folders/{public}", 409, auth, method="DELETE")
    file_id = created["data"]["file_id"]
    current = created["data"]["version_id"]
    check_head(file_id, current, 1)
    # 同一次更新的并发重放应返回完全相同的响应。
    a, b = race(sql, lambda: publish(other, current), lambda: publish(other, current))
    require(a == b, "并发重放产生不同版本")
    current = a["data"]["version_id"]
    for number in range(3, 8):
        data = publish(upload(), current)["data"]
        require(data["version_number"] == number, "版本序号不连续")
        current = data["version_id"]
    check_head(file_id, current, 7)
    print("通过 3.3 · 认证、跨租户、过期、首次创建竞争、非空目录保护、同会话重放及 v7 构造")

    # 0.1 确认进程已经完成三个写操作，再终止 API。数据库必须保留 v7 和已验证候选。
    winner, loser = upload(), upload()
    # F1 模拟指针切换成功但版本写入零行。确认处理程序检查 RETURNING 结果。
    sql("""CREATE FUNCTION skip_version() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN RETURN NULL; END $$;
           CREATE TRIGGER skip BEFORE INSERT ON file_versions FOR EACH ROW EXECUTE FUNCTION skip_version()""")
    require(publish(winner, current, 503)["error"] == "storage_failure", "版本写入零行未报告失败")
    sql("DROP TRIGGER skip ON file_versions")
    check_head(file_id, current, 7)

    with concurrent.futures.ThreadPoolExecutor(max_workers=1) as pool, sql.gate():
        future = pool.submit(publish, winner, current)
        pid = int(await_sql(sql, """SELECT pid FROM pg_stat_activity WHERE
            application_name='mooncakedisk' AND wait_event='advisory'"""))
        check_head(file_id, current, 7)
        start = time.monotonic()
        server.kill()
        server.wait(timeout=3)
    try:
        future.result()
    except (ConnectionError, urllib.error.URLError):
        pass
    else:
        raise AssertionError("被终止的 API 意外响应成功")
    await_sql(sql, f"SELECT 1 WHERE NOT EXISTS(SELECT FROM pg_stat_activity WHERE pid={pid})")
    check_head(file_id, current, 7)
    require(sql(f"""SELECT publish_status,verification_status FROM upload_sessions
                     WHERE {where(winner)}""") == "unpublished|verified", "崩溃留下半发布会话")
    with sp.Popen([binary], cwd=tmp, env=env) as restarted:
        try:
            wait_ready(restarted)
            # 原请求重试与另一个合法基准竞争。阻塞者释放后失败方必须看到赢家的 UUID。
            ok, failed = race(sql, lambda: publish(winner, current),
                              lambda: publish(loser, current, 409))
            v8 = ok["data"]["version_id"]
            require(failed["code"] == "STALE_VERSION" and failed["data"] ==
                    dict(current_version_id=v8, current_version_number=8), "冲突响应没有当前版本")
            check_head(file_id, v8, 8)
            require(sql(f"""SELECT count(*) FROM file_versions JOIN upload_manifests USING(tenant_id,manifest_id)
                           WHERE version_id='{v8}' AND upload_id='{winner.split("/")[-1]}'""") == "1",
                    "正式版本引用了错误清单")
            print(f"通过 0.1 发布阶段 · API PID {server.pid} 提交前终止，恢复并确认唯一 v8 耗时 {time.monotonic()-start:.3f}s")
            v9 = publish(loser, v8)["data"]["version_id"]
            require(publish(winner, current.upper()) == ok, "当前已是 v9，仍须重放 v8")
            publish(winner, v9, 409)
            publish(winner, None, 409)
            require(request(winner, 200, auth)["data"]["publish_status"] == "published", "GET 缺少发布结果")
            check_head(file_id, v9, 9)
            sql("DROP TRIGGER pause_publish ON upload_sessions")

            # 文件移动接口尚未接入。测试事务模拟移动并持锁，让发布先读到旧路径，等待后再复核。
            path = upload(owner=member)
            acl = f"{root}/folders/{private}/acl/91"
            request(acl, 200, auth, dict(permission="deny"), method="PUT")
            sql("""CREATE TRIGGER pause_move AFTER UPDATE OF folder_id ON files
                   FOR EACH ROW EXECUTE FUNCTION hold_publish()""")
            move = f"""SET application_name='mooncakedisk';
                UPDATE files SET folder_id={private},filename='new.pdf' WHERE tenant_id=1 AND file_id={file_id}"""
            race(sql, lambda: sql(move), lambda: publish(path, v9, 404, member))
            check_head(file_id, v9, 9)
            request(acl, 200, auth, dict(permission="read"), method="PUT")
            publish(path, v9, 403, member)
            request(acl, 200, auth, dict(permission="write"), method="PUT")
            request(f"{root}/folders/{public}/acl/91", 200, auth, dict(permission="deny"), method="PUT")
            v10 = publish(path, v9, owner=member)["data"]["version_id"]
            check_head(file_id, v10, 10)
            request(acl, 200, auth, dict(permission="deny"), method="PUT")
            publish(path, v9, 404, member)
            require(sql(f"SELECT filename FROM files WHERE tenant_id=1 AND file_id={file_id}") == "new.pdf",
                    "上传时的旧名称覆盖了重命名结果")
            print("通过 3.3 · 原结果重放、异参拒绝、移动竞争、目录重新鉴权和撤权后重放")
        finally:
            restarted.terminate()
