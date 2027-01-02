"""Black-box acceptance. All keys, sockets, data and logs belong to this run."""
import base64
import hashlib
import uuid
from concurrent.futures import ThreadPoolExecutor
import contextlib
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess as sp
import sys
import tempfile
import time
import urllib.error
import urllib.request

ROOT = Path(__file__).resolve().parents[2]
SERVER = Path(sys.argv[1]).resolve()
STAGE = sys.argv[2]
BASELINE = STAGE=="4.5" and sys.argv[3:]==["baseline"]
CACHE = sys.argv[3] if len(sys.argv)>3 and sys.argv[3].startswith(("5.","6.","7.","8.")) else None
HTTP = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def require(ok, detail):
    if not ok:
        raise AssertionError(f"{CACHE or STAGE} · {detail}")


def run(*args, data=None, env=None):
    return sp.run(args, input=data, env=env, check=True, stdout=sp.PIPE).stdout


def encode(data):
    return base64.urlsafe_b64encode(data).rstrip(b"=")


def token(key, **changes):
    claims = dict(sub="42", iss="mooncake-auth", aud="mooncake-disk", exp=int(time.time()) + 300)
    claims.update(changes)
    message = encode(b'{"alg":"RS256","typ":"JWT"}') + b"." + encode(json.dumps(claims).encode())
    signature = run("openssl", "dgst", "-sha256", "-sign", key, data=message)
    return (message + b"." + encode(signature)).decode()


@contextlib.contextmanager
def postgres(tmp, env):
    if STAGE not in ("2.2", "2.3", "2.4", "2.5", "3.1", "3.2a", "3.2", "3.3", "3.4a", "3.4", "4.1", "4.2", "4.3", "4.4", "4.5"):
        yield None
        return
    pg = shutil.which("pg_config")
    if not pg:
        pg = next((p for p in (Path("/opt/homebrew/opt/postgresql@17/bin/pg_config"),
                               Path("/usr/local/opt/postgresql@17/bin/pg_config")) if p.exists()), None)
    require(pg, "需要带 initdb 的 PostgreSQL，设置 PATH 后复验")
    bindir = Path(run(pg, "--bindir").decode().strip())
    cluster = tmp / "pg"
    env.update(PGHOST=str(tmp), PGDATABASE="postgres", PGUSER="mcd_test", PGPORT="5432", LC_ALL="C")
    run(bindir / "initdb", "-D", cluster, "--no-locale", "-E", "UTF8", "-U", "mcd_test",
        "--auth-local=trust", "--auth-host=reject", env=env)
    ctl = [bindir / "pg_ctl", "-D", cluster, "-w"]
    extra = " -c shared_preload_libraries=pg_stat_statements" if BASELINE or CACHE else ""
    run(*ctl, "-l", tmp / "postgres.log", "-o", f"-k {tmp} -c listen_addresses='' -p 5432"+extra,
        "start", env=env)
    try:
        def sql(statement):
            return run(bindir / "psql", "-XqAt", "-v", "ON_ERROR_STOP=1", "-c", statement,
                       env=env).decode().strip()
        @contextlib.contextmanager
        def gate():
            # 独立控制会话，关闭 stdin 会释放会话锁，即使验收失败也能清理。
            with sp.Popen([bindir / "psql", "-XqAt", "-v", "ON_ERROR_STOP=1"], env=env,
                          stdin=sp.PIPE, stdout=sp.PIPE, text=True) as control:
                control.stdin.write("SELECT pg_advisory_lock(2304); SELECT 'ready';\n")
                control.stdin.flush()
                try:
                    require(control.stdout.readline() == "\n" and control.stdout.readline().strip() == "ready",
                            "未获得测试屏障")
                    yield
                finally:
                    control.stdin.close()
                    control.wait(timeout=3)
        sql.gate = gate
        if BASELINE or CACHE:
            sql("CREATE EXTENSION pg_stat_statements")
        for script in ["001_create_tenant_members.sql", "005_create_tenants.sql", "006_tenant_lifecycle.sql", "007_folders.sql"]:
            sql((ROOT / "sql" / script).read_text())
        if STAGE in ("2.4", "2.5", "3.1", "3.2a", "3.2", "3.3", "3.4a", "3.4", "4.1", "4.2", "4.3", "4.4", "4.5"):
            sql((ROOT / "sql/009_uploads.sql").read_text())
        if STAGE in ("2.4", "2.5", "3.1", "3.2", "3.3", "3.4a", "3.4", "4.1", "4.2", "4.3", "4.4", "4.5"):
            sql((ROOT / "sql/010_upload_verification.sql").read_text())
            sql((ROOT / "sql/011_publish.sql").read_text())
        if STAGE in ("3.1", "3.2", "3.3", "3.4", "4.1", "4.2", "4.3", "4.4", "4.5"):
            # 仅测试库有默认 1 GiB，生产的套餐由部署侧配置。
            sql("ALTER DATABASE postgres SET mooncake.default_quota_bytes='1073741824'")
            for migration in ("012_quota_idempotency.sql","013_quota_accounting.sql"):
                sql((ROOT / "sql" / migration).read_text())
            if STAGE.startswith("4."):
                sql((ROOT / "sql/014_read_leases.sql").read_text())
        yield sql
    finally:
        run(*ctl, "-m", "fast", "stop", env=env)


def request(path, status, auth=None, body=None, media="application/json", method=None, key=None):
    headers = {"Content-Type": media}
    if key is not None:
        headers["Idempotency-Key"] = key
    if auth:
        headers["Authorization"] = auth
    if isinstance(body, dict):
        body = json.dumps(body).encode()
    req = urllib.request.Request(url + path, body, headers, method=method)
    try:
        response = HTTP.open(req, timeout=6)
    except urllib.error.HTTPError as error:
        response = error
    with response:
        require(response.status == status, f"{path} 预期 {status}，实际 {response.status}，检查 src/main.cpp")
        if status == 401:
            require(response.headers.get("WWW-Authenticate") == "Bearer", "缺少 Bearer challenge")
        if status == 204:
            require(response.read() == b"", "删除成功不应携带 JSON")
            return
        return json.load(response)


def check_tenants(sql, auth, key):
    path = "/api/v1/tenants"
    def counts():
        return sql("SELECT (SELECT count(*) FROM tenants), (SELECT count(*) FROM tenant_members)")
    request(path, 401, body={"name": "fake"})
    request(path, 415, auth, b"{}", "text/plain")
    for body in [b"{", {}, {"name": 42}, {"name": "x", "user_id": 9}, {"name": "x", "role": "admin"},
                 b'{"name":"a","name":"b"}', {"name": "x", "tenant_id": 7}]:
        request(path, 400, auth, body)
    for name, reason in [("   ", "empty_name"), ("月" * 101, "name_too_long"), ("x\x00y", "invalid_name_character")]:
        require(request(path, 400, auth, {"name": name}) == {"error": reason}, reason)
    require(counts() == "0|0", "拒绝的请求不应入库")
    name = "Moon's 月饼"
    created = request(path, 201, auth, {"name": name})
    require(created == {"tenant_id": 1, "name": name, "role": "admin"}, "创建结果字段错误")
    require(sql("SELECT t.name, m.user_id, m.role, t.created_at=m.joined_at FROM tenants t "
                "JOIN tenant_members m USING (tenant_id)") == name + "|42|admin|t", "首位管理员或时间不匹配")
    # 序列不会随事务回滚，因此能证明故障注入点确实执行了。
    sql("""CREATE SEQUENCE attempts;
        CREATE FUNCTION fail_admin() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN
            IF EXISTS (SELECT FROM tenants WHERE tenant_id=NEW.tenant_id AND name='rollback') THEN
                PERFORM nextval('attempts');
                RAISE EXCEPTION 'test fault';
            END IF;
            RETURN NEW;
        END $$;
        CREATE TRIGGER inject BEFORE INSERT ON tenant_members FOR EACH ROW EXECUTE FUNCTION fail_admin()""")
    require(request(path, 503, auth, {"name": "rollback"}) == {"error": "storage_failure"}, "故障映射")
    require(sql("SELECT is_called FROM attempts") == "t", "没有触发第二次写入前故障")
    require(counts() == "1|1" and sql("SELECT name FROM tenants") == name, "事务回滚有残留")
    request(path, 201, auth, {"name": "月" * 100})
    require(counts() == "2|2", "失败后应能再次成功创建")
    request(path, 201, "Bearer " + token(key, sub="91"), {"name": "second"})
    require(sql("SELECT user_id FROM tenant_members JOIN tenants USING(tenant_id) WHERE name='second'") == "91",
            "新企业管理员应来自当前请求")
    print("通过 2.2 · PostgreSQL 创建、参数绑定、身份来源、第二次写入前故障注入、两表回滚、恢复")


def await_sql(sql, query, timeout=2):
    """按数据库可观察到的条件推进，超时即失败，不能靠 sleep 猜测先后。"""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        value = sql(query)
        if value:
            return value
        time.sleep(.025)
    raise AssertionError("等待超时 " + query)


def race(sql, first, second):
    # 控制连接占用测试专用的 advisory lock。第一笔业务事务在触发器里等待，
    # 此时它已持有被测企业或目录的行锁。第二笔业务事务必须被第一笔阻塞，才能放行第一笔。
    with ThreadPoolExecutor(max_workers=2) as executor:
        with sql.gate():
            a = executor.submit(first)
            pid = int(await_sql(sql, """SELECT pid FROM pg_stat_activity
                WHERE application_name='mooncakedisk' AND wait_event='advisory'"""))
            b = executor.submit(second)
            other = int(await_sql(sql, f"""SELECT pid FROM pg_stat_activity
                WHERE application_name='mooncakedisk' AND {pid}=ANY(pg_blocking_pids(pid))"""))
            require(pid != other, "竞争请求必须使用不同连接")
            print(f"已观察到 PostgreSQL PID {other} 等待 {pid}")
        return a.result(), b.result()


def check_members(sql, auth, key):
    base = "/api/v1/tenants"
    tenant = base + "/1"
    path = tenant + "/members"
    ordinary = "Bearer " + token(key, sub="43")
    def member(uid, role="member"):
        return {"user_id": uid, "role": role}
    request(path, 401, body=member(43))
    request(path, 400, auth, member(43, "superadmin"))
    request(path, 400, auth, dict(member(43), actor_id=42))
    request(path, 400, auth, member(-1))
    request(base + "/99999/members", 404, auth, member(43))
    result = request(path, 201, auth, member(43))
    require(result == {"code": 0, "message": "success", "data": dict(member(43), tenant_id=1)},
            "添加成员的响应契约不匹配")
    old = sql("SELECT role,joined_at FROM tenant_members WHERE tenant_id=1 AND user_id=43")
    request(path, 409, auth, member(43, "admin"))
    require(old.startswith("member|") and old == sql(
        "SELECT role,joined_at FROM tenant_members WHERE tenant_id=1 AND user_id=43"), "冲突不能改角色和时间")
    request(path, 403, ordinary, member(44, "admin"))
    request(tenant, 403, ordinary, method="DELETE")
    request(path, 201, auth, member(44, "admin"))
    require(sql("SELECT role FROM tenant_members WHERE tenant_id=1 AND user_id=44") == "admin", "管理员未写入")
    request(base + "/4/members", 403, auth, member(45))
    require(sql("SELECT count(*) FROM tenant_members WHERE user_id=45") == "0", "禁止跨企业写入")
    # 两个触发器只存在于临时数据库。不允许通过 HTTP 请求触发生产故障注入。
    sql("""CREATE FUNCTION pause_write() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN PERFORM pg_advisory_xact_lock(2304); RETURN NEW; END $$;
           CREATE TRIGGER pause_add BEFORE INSERT ON tenant_members FOR EACH ROW
           WHEN (NEW.user_id=777) EXECUTE FUNCTION pause_write();
           CREATE TRIGGER pause_delete BEFORE UPDATE ON tenants FOR EACH ROW
           WHEN (NEW.status='deleting') EXECUTE FUNCTION pause_write()""")
    for add_first in (True, False):
        tid = request(base, 201, auth, {"name": "race"})["tenant_id"]
        dest = base + "/" + str(tid)
        # 超过单批上限，验证后台清理可以接续。只在自己的临时库构造数据。
        sql(f"INSERT INTO tenant_members SELECT {tid},i,'member',now() FROM generate_series(200,301) i")
        def add():
            return request(dest + "/members", 201 if add_first else 404, auth, member(777))
        def remove():
            return request(dest, 202, auth, method="DELETE")
        race(sql, add, remove) if add_first else race(sql, remove, add)
        request(dest + "/members", 404, auth, member(778))
        request(dest, 404, auth, method="DELETE")
        await_sql(sql, f"""SELECT 1 FROM tenants WHERE tenant_id={tid} AND status='deleted'
                  AND deleted_at>=deletion_requested_at""", timeout=7)
        require(sql(f"SELECT count(*) FROM tenant_members WHERE tenant_id={tid}") == "0", "解散后残留成员")
    require(sql("SELECT count(*) FROM tenant_members WHERE tenant_id=1") == "3", "其他企业被误清理")
    require(int(sql("SELECT count(*) FROM pg_stat_activity WHERE application_name='mooncakedisk'")) <= 2,
            "进程超过连接预算")
    print("通过 2.3 · 角色与冲突、跨租户拒绝、双向锁等待、分批清理和连接预算")


def check_folders(sql, admin, key):
    # 第 2.3 关已让用户 43 加入企业 1。企业 4 属于另一名管理员 91。
    member = "Bearer " + token(key, sub="43")
    other = "Bearer " + token(key, sub="91")
    base = "/api/v1/tenants/1/folders/"
    root = base + "root"
    request(root, 401)
    first = request(root, 200, member)
    require(first["name"] == "/" and request(base + str(first["id"]), 200, admin) == first, "根别名错误")
    foreign = request("/api/v1/tenants/4/folders/root", 200, other)
    require(first != foreign, "不同企业共享根 ID")
    request(root, 404, other)

    def child(parent, name, status=201, auth=member):
        return request(parent + "/children", status, auth, {"name": name})

    def acl(folder, perm, status=200, auth=admin):
        return request(folder + "/acl/43", status, auth, {"permission": perm}, method="PUT")

    def snapshot():
        return sql("SELECT id,tenant_id,parent_id,name FROM folders ORDER BY id")

    before = snapshot()
    for name in ["", " ", ".", "..", "x/y", "x\x00y", "月"*256]:
        child(root, name, 400)
    request(root + "/children", 400, member, {"name": "bad", "user_id": 42})
    request(root + "/children", 415, member, b"x", "text/plain")
    # 已知其他租户的目录 ID 时，拼入自己企业 URL 也不能成功。
    for folder in [base + str(foreign["id"]), base + "999999"]:
        require(request(folder, 404, admin) == {"error": "folder_not_found"}, "越界与不存在响应不一致")
        child(folder, "bad", 404, admin)
    child(root, "bad", 404, other)
    require(snapshot() == before, "非法请求修改了目录")

    finance = child(root, "Finance")
    parent = base + str(finance["id"])
    require(child(root, "Finance", 200) == finance, "同名应复用并返回相同 ID")
    require(child(root, "finance") != finance, "同级名称应区分大小写")
    report = child(parent, "公开报表")
    target = base + str(report["id"])
    require(request(target, 200, member) == report, "读取结果错误")
    acl(parent, "deny", 403, member)
    acl(target, "write")
    acl(parent, "deny")
    before = snapshot()
    request(target, 404, member)
    child(root, "Finance", 404)
    child(target, "forbidden", 404)
    require(request(target, 200, admin) == report, "本企业管理员无法读取")
    acl(parent, "read")
    request(target, 200, member)
    child(target, "forbidden", 403)
    child(root, "Finance", 403)
    acl(parent, "inherit")
    acl(target, "deny")
    child(parent, "公开报表", 404)
    require(snapshot() == before, "受限目录出现新增")
    acl(target, "inherit")
    child(target, "恢复写入")

    # 验证首个插入者持有父行，第二个请求在它提交后返回已有 ID。
    sql("""CREATE TRIGGER pause_folder BEFORE INSERT ON folders FOR EACH ROW
           WHEN (NEW.name='race-folder') EXECUTE FUNCTION pause_write()""")
    a, b = race(sql, lambda: child(root, "race-folder"), lambda: child(root, "race-folder", 200))
    require(a == b and sql("SELECT count(*) FROM folders WHERE name='race-folder'") == "1", "重复创建")

    # 前两个写入已经成功，第三步根创建失败时仍必须全量回滚。
    sql("""CREATE FUNCTION fail_root() RETURNS trigger LANGUAGE plpgsql AS $$
        BEGIN IF EXISTS (SELECT FROM tenants JOIN tenant_members USING(tenant_id)
            WHERE tenant_id=NEW.tenant_id AND name='root_fault') THEN
            RAISE EXCEPTION 'root fault'; END IF; RETURN NEW; END $$;
        CREATE TRIGGER inject_root BEFORE INSERT ON folders FOR EACH ROW EXECUTE FUNCTION fail_root()""")
    counts = "SELECT (SELECT count(*) FROM tenants),(SELECT count(*) FROM tenant_members),(SELECT count(*) FROM folders)"
    before = sql(counts)
    request("/api/v1/tenants", 503, admin, {"name": "root_fault"})
    require(sql(counts) == before, "建根失败却残留企业、成员或目录")
    # 解散后立即隐藏，后台需处理多层目录及 ACL，其他企业不受影响。
    before = snapshot()
    tid = request("/api/v1/tenants", 201, admin, {"name": "cleanup"})["tenant_id"]
    dest = f"/api/v1/tenants/{tid}"
    request(dest + "/members", 201, admin, {"user_id": 43, "role": "member"})
    folder = dest + "/folders/root"
    nested = child(folder, "nested")
    acl(folder, "read")
    request(dest, 202, admin, method="DELETE")
    request(folder, 404, admin)
    child(folder, "late", 404, admin)
    await_sql(sql, f"SELECT 1 FROM tenants WHERE tenant_id={tid} AND status='deleted'", timeout=7)
    require(snapshot() == before and sql(f"SELECT count(*) FROM folder_acl WHERE tenant_id={tid}") == "0",
            "清理漏删或跨租户误删")
    print("通过 2.4 · 建根回滚、跨租户、ACL 继承、同名竞争、大小写与后台清理")


    if STAGE == "2.5":
        check_deletion(sql, admin, member, other, base, first, foreign, child, acl)


def check_deletion(sql, admin, member, other, base, first, foreign, child, acl):
    """复用 2.4 的真实 HTTP 夹具。只在临时库里创建故障触发器。"""
    root = base + "root"

    def remove(path, status, auth=member):
        return request(path, status, auth, method="DELETE")

    def create(name):
        return base + str(child(root, name)["id"])

    def snapshot():
        # 同时比较全部企业的目录和权限，防止失败后只恢复目录却丢掉 ACL。
        return sql("SELECT id,tenant_id,parent_id,name FROM folders ORDER BY id"), sql("SELECT tenant_id,folder_id,user_id,permission FROM folder_acl ORDER BY 1,2,3")

    def intact():
        # 关联条件包含企业编号，跨租户误挂也会被识别为孤儿。
        require(not sql("""SELECT c.id FROM folders c WHERE c.parent_id IS NOT NULL
            AND NOT EXISTS (SELECT FROM folders p WHERE p.tenant_id=c.tenant_id AND p.id=c.parent_id)"""),
            "出现孤儿目录或跨租户引用")
        require(not sql("""SELECT a.folder_id FROM folder_acl a WHERE NOT EXISTS
            (SELECT FROM folders f WHERE f.tenant_id=a.tenant_id AND f.id=a.folder_id)"""), "残留 ACL")

    # D 方案覆盖创建者降权、祖先只读、隐藏优先，以及根的两种寻址方式。
    parent = create("protected")
    target = base + str(child(parent, "owned")["id"])
    acl(target, "read")
    before = snapshot()
    remove(target, 401, None)
    remove(target, 403)
    remove(root, 403, admin)
    remove(base + str(first["id"]), 403, admin)
    remove(target, 404, other)
    remove(base + str(foreign["id"]), 404, admin)
    child(base + str(foreign["id"]), "foreign", 404, admin)
    require(snapshot() == before, "越权修改目录或 ACL")
    acl(target, "write")
    acl(parent, "read")
    remove(target, 403)
    acl(parent, "deny")
    remove(parent, 404)
    acl(parent, "inherit")
    require(remove(parent, 409) == {"error": "folder_not_empty"}, "非空错误映射不符")
    remove(target, 204)
    remove(target, 404)
    remove(parent, 204)
    intact()

    # AFTER 保证已实际写入，屏障释放后才允许提交或抛错。触发器只匹配下方测试名称。
    sql("""CREATE FUNCTION hold_folder() RETURNS trigger LANGUAGE plpgsql AS $$
        DECLARE label text;
        BEGIN
          IF TG_OP='DELETE' THEN label := OLD.name; ELSE label := NEW.name; END IF;
          PERFORM pg_advisory_xact_lock(2304);
          IF label IN ('abort-insert','abort-delete') THEN RAISE EXCEPTION 'test rollback'; END IF;
          RETURN NULL;
        END $$;
        CREATE TRIGGER hold_insert AFTER INSERT ON folders FOR EACH ROW
          WHEN (NEW.name IN ('commit-insert','abort-insert')) EXECUTE FUNCTION hold_folder();
        CREATE TRIGGER hold_delete AFTER DELETE ON folders FOR EACH ROW
          WHEN (OLD.name IN ('commit-delete','abort-delete')) EXECUTE FUNCTION hold_folder()""")

    # 创建先提交。等待者必须用新快照发现子目录，不能沿用加锁前的判空结果。
    parent = create("insert-first")
    created, _ = race(sql, lambda: child(parent, "commit-insert"), lambda: remove(parent, 409))
    require(child(parent, "commit-insert", 200) == created, "创建结果丢失")
    intact()

    # 删除先提交。等待者不得复活旧 ID 或留下没有父行的目录。
    parent = create("commit-delete")
    race(sql, lambda: remove(parent, 204), lambda: child(parent, "too-late", 404))
    request(parent, 404, admin)
    require(not sql("SELECT id FROM folders WHERE name='too-late'"), "删除后仍创建")
    intact()

    # 创建失败后，等待删除的连接应看到空目录并正常提交。
    before = snapshot()
    parent = create("rollback-insert")
    race(sql, lambda: child(parent, "abort-insert", 503), lambda: remove(parent, 204))
    require(snapshot() == before, "创建回滚后出现残留")
    intact()

    # 删除失败后，等待创建的连接应能写入。保留只读规则验证 ACL 也被恢复。
    parent = create("abort-delete")
    acl(parent, "read")
    before = snapshot()
    _, retried = race(sql, lambda: remove(parent, 503, admin),
                      lambda: child(parent, "retry", 201, admin))
    remove(parent, 403)
    remove(base + str(retried["id"]), 204, admin)
    require(snapshot() == before, "删除回滚丢失目录或权限")
    intact()
    print("通过 2.5 · D 权限、根保护、非空冲突、双向提交与双向回滚、引用完整性")


def check_uploads(server, sql, auth, key):
    """3.1 真实 HTTP 和 PostgreSQL。所有对象、令牌、触发器都属于本次临时库。"""
    base = "/api/v1/tenants/1"
    root = base + "/folders/root"
    folder = request(root + "/children", 201, auth, {"name": "uploads"})["id"]
    session = base + "/uploads/" + str(uuid.uuid4())
    other = base + "/uploads/" + str(uuid.uuid4())
    layout = dict(folder_id=folder, filename="report.pdf", file_size_bytes=10, part_size_bytes=4)
    binary = "application/octet-stream"
    member = "Bearer " + token(key, sub="91")
    request(base + "/members", 201, auth, {"user_id": 91, "role": "member"})

    def create(path, expected=201, data=layout, owner=auth):
        return request(path, expected, owner, data, method="PUT")

    def put(path, index, data, expected=201, owner=auth):
        return request(f"{path}/parts/{index}", expected, owner, data, binary, "PUT")

    def progress(path, missing, size, owner=auth):
        data = request(path, 200, owner)["data"]
        require(data["missing_parts"] == missing and data["received_bytes"] == size and
                data["received_parts"] == data["total_parts"] - len(missing) and
                data["status"] == ("uploading" if missing else "received"), f"进度不一致 {data}")

    def objects():
        # 从数据库读取引用，逐个对照磁盘字节。能发现文件被覆盖、指针悬空和失败对象泄漏。
        rows = sql("SELECT object_id,size_bytes,encode(sha256,'hex') FROM upload_parts").splitlines()
        require(len(rows) == len(list(storage.iterdir())), "检查 src/upload.cpp 的临时对象清理")
        for row in rows:
            name, size, digest = row.split("|")
            body = (storage / name).read_bytes()
            require(len(body) == int(size) and hashlib.sha256(body).hexdigest() == digest, "对象内容损坏")

    request(session, 401)
    create(session, 400, dict(layout, user_id=91))
    create(session, 400, dict(layout, part_size_bytes=0))
    create(session, 400, dict(layout, file_size_bytes=4*65536+1))
    create(session)
    create(session, 200)
    create(session, 409, dict(layout, filename="different"))
    create(other)
    request(session, 404, member)
    create(session, 404, owner=member)
    put(session, 0, b"fake", 404, member)
    # 2.2 的回滚会消耗序列值，测试必须读取实际第二家企业的编号。
    second_id = int(sql("SELECT tenant_id FROM tenants WHERE tenant_id<>1 AND name<>'second'"))
    cross = session.replace("/tenants/1/", f"/tenants/{second_id}/")
    request(cross, 404, auth)
    put(cross, 0, b"fake", 404)
    # 同一操作者在另一个租户复用 UUID，两个租户的进度仍应独立。
    second = request(f"/api/v1/tenants/{second_id}/folders/root", 200, auth)["id"]
    create(cross, data=dict(layout, folder_id=second))
    put(cross, 1, b"fork")
    progress(cross, [0,2], 4)
    put(session, 3, b"0000", 400)
    put(session, 0, b"abc", 400)
    put(session, 2, b"abc", 400)
    request(session + "/parts/1", 415, auth, b"abcd", method="PUT")
    request("/api/v1/tenants", 413, auth, b"x"*8193)
    progress(session, [0,1,2], 0)

    # 末片先到。客户端关闭连接且不读响应，用另一条连接确认实际提交后才重连。
    put(session, 2, b"zz")
    start = time.monotonic()
    with socket.create_connection(("127.0.0.1", port), timeout=3) as sock:
        sock.sendall((f"PUT {session}/parts/0 HTTP/1.1\r\nHost: localhost\r\nAuthorization: {auth}\r\n"
                      f"Content-Type: {binary}\r\nContent-Length: 4\r\nConnection: close\r\n\r\n").encode()
                     + b"a\x00bc")
        await_sql(sql, "SELECT 1 FROM upload_parts WHERE part_number=0")
    progress(session, [1], 6)
    print(f"3.1 · 单实例 Part 0 提交后丢弃响应，重连确认进度耗时 {time.monotonic()-start:.3f}s")
    put(session, 0, b"a\x00bc", 200)
    put(session, 0, b"xxxx", 409)
    progress(other, [0,1,2], 0)

    # 首个 INSERT 已占用唯一键时停住。race 通过 pg_blocking_pids 证明第二条连接真的在等待。
    sql("""CREATE FUNCTION pause_part() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN
               PERFORM pg_advisory_xact_lock(2304);
               RETURN NEW;
           END $$;
           CREATE TRIGGER pause AFTER INSERT ON upload_parts FOR EACH ROW EXECUTE FUNCTION pause_part()""")
    race(sql, lambda: put(session, 1, b"1111"), lambda: put(session, 1, b"2222", 409))
    race(sql, lambda: put(other, 1, b"1111"), lambda: put(other, 1, b"1111", 200))
    sql("DROP TRIGGER pause ON upload_parts")
    progress(session, [], 10)
    progress(other, [0,2], 4)
    put(session, 1, b"1111", 200)
    objects()
    print("3.1 · 乱序、独立会话、同号同内容及异内容竞争通过")

    # 故意让存储根目录不可用，然后在对象已落盘后使 SQL 失败。序列能跨回滚证明注入发生。
    storage.rename(tmp / "offline")
    try:
        put(other, 0, b"0000", 503)
    finally:
        (tmp / "offline").rename(storage)
    sql("""CREATE SEQUENCE part_fault;
           CREATE FUNCTION fail_part() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN
               PERFORM nextval('part_fault');
               RAISE EXCEPTION 'injected';
           END $$;
           CREATE TRIGGER fail AFTER INSERT ON upload_parts FOR EACH ROW EXECUTE FUNCTION fail_part()""")
    put(other, 0, b"0000", 503)
    require(sql("SELECT is_called FROM part_fault") == "t", "未触发落盘后的数据库故障")
    sql("DROP TRIGGER fail ON upload_parts")
    progress(other, [0,2], 4)
    objects()
    put(other, 0, b"0000")

    # 修改隔离夹具的时间戳，避免真实等待七天。检查成功重试不续期及硬上限。
    uid = other.rsplit("/", 1)[1]
    sql(f"UPDATE upload_sessions SET created_at=now()-interval '2 days' WHERE upload_id='{uid}'")
    old = sql(f"SELECT max(stored_at) FROM upload_parts WHERE upload_id='{uid}'")
    put(other, 0, b"0000", 200)
    progress(other, [2], 8)
    require(sql(f"SELECT max(stored_at) FROM upload_parts WHERE upload_id='{uid}'") == old, "重试意外续期")
    sql(f"UPDATE upload_sessions SET created_at=now()-interval '8 days' WHERE upload_id='{uid}'")
    request(other, 410, auth)
    put(other, 2, b"zz", 410)
    idle = base + "/uploads/" + str(uuid.uuid4())
    create(idle)
    sql("UPDATE upload_sessions SET created_at=now()-interval '25 hours' "
        f"WHERE upload_id='{idle.rsplit('/',1)[1]}'")
    request(idle, 410, auth)

    large = base + "/uploads/" + str(uuid.uuid4())
    size = 5 * 1024 * 1024
    create(large, data=dict(layout, file_size_bytes=size, part_size_bytes=size))
    put(large, 0, b"z"*size)
    progress(large, [], size)
    empty = base + "/uploads/" + str(uuid.uuid4())
    create(empty, data=dict(layout, file_size_bytes=0))
    progress(empty, [], 0)
    put(empty, 0, b"x", 400)

    private = base + "/uploads/" + str(uuid.uuid4())
    create(private, owner=member)
    folder_path = f"{base}/folders/{folder}"
    for permission in ("read", "deny", "inherit"):
        request(folder_path + "/acl/91", 200, auth, {"permission": permission}, method="PUT")
        if permission == "read":
            progress(private, [0,1,2], 0, member)
            put(private, 0, b"abcd", 403, member)
        if permission == "deny":
            request(private, 404, member)
    request(folder_path, 204, auth, method="DELETE")
    request(root + "/children", 201, auth, {"name": "uploads"})
    request(private, 404, member)
    put(private, 0, b"abcd", 404, member)
    objects()
    # 新目录和新会话用来验证 SIGKILL。已落盘但未提交时杀掉 API，连接断开即回滚。
    # PostgreSQL 后端可能还在触发器中，故障后等它退出，再检查数据库和重试。
    fresh = request(root + "/children", 201, auth, {"name": "crash"})["id"]
    crash = base + "/uploads/" + str(uuid.uuid4())
    create(crash, data=dict(layout, folder_id=fresh))
    put(crash, 0, b"keep")
    before = set(storage.iterdir())
    sql("CREATE TRIGGER pause AFTER INSERT ON upload_parts FOR EACH ROW EXECUTE FUNCTION pause_part()")
    with ThreadPoolExecutor(max_workers=1) as pool:
        with sql.gate():
            pending = pool.submit(put, crash, 1, b"lost")
            pid = int(await_sql(sql, """SELECT pid FROM pg_stat_activity
                WHERE application_name='mooncakedisk' AND wait_event='advisory'"""))
            orphan, = set(storage.iterdir()) - before
            require(orphan.read_bytes() == b"lost", "崩溃前未见完整的候选对象")
            start = time.monotonic()
            server.kill()
            server.wait(timeout=3)
        try:
            pending.result()
        except (ConnectionError, urllib.error.URLError):
            pass
        else:
            raise AssertionError("故障注入后请求意外成功")
    await_sql(sql, f"SELECT 1 WHERE NOT EXISTS(SELECT FROM pg_stat_activity WHERE pid={pid})")
    sql("DROP TRIGGER pause ON upload_parts")
    with sp.Popen([SERVER], cwd=tmp, env=env) as restarted:
        try:
            wait_ready(restarted)
            progress(crash, [1,2], 4)
            # 3.4 未确认的预留在 SIGKILL 后仍受 10 秒期限保护，推进夹具时钟再重试。
            require(put(crash, 1, b"redo", 409)["code"] == "PART_IN_PROGRESS", "持有者退出后预留不应提前消失")
            sql("UPDATE quota_reservations SET created_at=now()-interval '12 seconds', "
                "expires_at=now()-interval '2 seconds'")
            put(crash, 1, b"redo")
            progress(crash, [2], 8)
            refs = set(sql("SELECT object_id FROM upload_parts").splitlines())
            require({p.name for p in storage.iterdir()} - refs == {orphan.name}, "孤儿对象被错误引用")
            print(f"3.1 · PID {server.pid} 分片提交前终止，重启及重试耗时 {time.monotonic()-start:.3f}s")
            request(base, 202, auth, method="DELETE")
            request(crash, 404, auth)
            put(crash, 2, b"zz", 404)
        finally:
            restarted.terminate()
    # 用独立事务构造一万个片的统计样本。只记录执行计划，避免不同 PG 版本的优化器选择造成误报。
    print(sql("""BEGIN;
        INSERT INTO upload_parts(tenant_id,upload_id,part_number,size_bytes,sha256,object_id)
        SELECT 99,'00000000-0000-4000-8000-000000000001',i,4,decode(repeat('ab',32),'hex'),gen_random_uuid()
        FROM generate_series(0,9999) AS i;
        ANALYZE upload_parts;
        EXPLAIN SELECT max(stored_at) FROM upload_parts
        WHERE tenant_id=99 AND upload_id='00000000-0000-4000-8000-000000000001';
        ROLLBACK;"""))
    print("通过 3.1 · 回滚清理、存储故障、期限、5 MiB、空文件、撤权、目录失效与租户解散")



def check_complete(server, sql, auth, key):
    """通过真实 HTTP 请求驱动状态机，只借助临时数据库注入故障和观测提交点。"""
    base = "/api/v1/tenants/1"
    folder = request(base + "/folders/root/children", 201, auth, {"name": "complete"})["id"]
    member = "Bearer " + token(key, sub="91")
    request(base + "/members", 201, auth, {"user_id": 91, "role": "member"})
    digest = lambda data: hashlib.sha256(data).hexdigest()

    def create(content=b"abcd", owner=auth, size=4, missing=False):
        path = base + "/uploads/" + str(uuid.uuid4())
        layout = dict(folder_id=folder, filename="f", file_size_bytes=len(content), part_size_bytes=size)
        request(path, 201, owner, layout, method="PUT")
        for offset in reversed(range(0, len(content), size)):
            if missing and offset == 0:
                continue
            request(f"{path}/parts/{offset//size}", 201, owner, content[offset:offset+size],
                    "application/octet-stream", "PUT")
        return path

    def where(path):
        return "tenant_id=1 AND upload_id='" + path.split("/")[-1] + "'"

    def complete(path, sha=digest(b"abcd"), status=202, owner=auth, **extra):
        return request(path + "/complete", status, owner, dict(file_sha256=sha, **extra))

    def settled(path, error=None, revision=1):
        state = "failed" if error else "verified"
        await_sql(sql, f"""SELECT 1 FROM upload_sessions WHERE {where(path)}
            AND verification_status='{state}' AND verification_revision={revision}""", timeout=7)
        count = sql(f"SELECT count(*) FROM upload_manifests WHERE {where(path)}")
        require(count == ("0" if error else "1"), f"{path} {state} 清单数异常 {count}")
        if error:
            require(sql(f"SELECT verification_error FROM upload_sessions WHERE {where(path)}") == error,
                    f"{path} 预期失败码 {error}")

    path = create(missing=True)
    complete(path, status=409)
    for value in [None, "a"*63, "Z"*64, 1]:
        complete(path, value, 400)
    for revision in [-1, None, 1.0, True]:
        complete(path, status=400, expected_revision=revision)
    complete(path, status=400, unknown=1)
    complete(path, status=401, owner=None)
    complete(path, status=404, owner=member)
    complete(path.replace("tenants/1", "tenants/99"), status=404)
    require(request(path, 200, auth)["data"]["verification_revision"] == 0, "缺片或非法输入进入队列")
    for content, size in [(b"", 4), (b"ABCDEFGHIJKL", 4), (b"\x00\xff"*300001, 300000)]:
        path = create(content, size=size)
        before = set(storage.iterdir())
        complete(path, digest(content).upper())
        settled(path)
        complete(path, digest(content), 200)
        complete(path, status=409)
        require(set(storage.iterdir()) == before, "生成了额外的物理副本")
        manifest = json.loads(sql(f"SELECT parts FROM upload_manifests WHERE {where(path)}"))
        actual = b"".join((storage / part["object_id"]).read_bytes() for part in manifest)
        require(actual == content, "清单对象顺序错误")
    print("通过 3.2 · 空文件、乱序、跨缓冲区二进制、短尾、非法输入、缺片和租户边界")

    sql("""CREATE FUNCTION pause_verification() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN PERFORM pg_advisory_xact_lock(2304); RETURN NEW; END $$;
           CREATE TRIGGER pause AFTER UPDATE ON upload_sessions FOR EACH ROW
           WHEN (NEW.verification_revision<>OLD.verification_revision)
           EXECUTE FUNCTION pause_verification()""")
    for same in [True, False]:
        path = create()
        race(sql, lambda: complete(path),
             lambda: complete(path, digest(b"abcd" if same else b"xxxx"), 202 if same else 409))
        settled(path)
    sql("DROP TRIGGER pause ON upload_sessions")
    path = create()
    complete(path, "a"*64)
    settled(path, "digest_mismatch")
    require(request(path, 200, auth)["data"]["verification_error"] == "digest_mismatch", "GET 缺少失败码")
    complete(path, status=409)
    complete(path, expected_revision=1)
    settled(path, revision=2)
    complete(path, status=409, expected_revision=1)
    for damage in [None, b"ab", b"abcde", b"xyzw"]:
        path = create()
        obj = storage / sql(f"SELECT object_id FROM upload_parts WHERE {where(path)}")
        if damage is None:
            obj.unlink()
        else:
            obj.write_bytes(damage)
        complete(path)
        settled(path, "part_corrupt")
        complete(path, status=409, expected_revision=1)
    print("通过 3.2 · 并发重放与冲突、更正摘要、旧轮次、丢失、截断、过长及等长篡改")

    # 在领取事务中暂停，改变权限后放行。最终提交必须重新读取权限。
    path = create(owner=member)
    sql("""CREATE TRIGGER pause AFTER UPDATE ON upload_sessions FOR EACH ROW
           WHEN (NEW.verification_status='verifying') EXECUTE FUNCTION pause_verification()""")
    waiting = "SELECT pid FROM pg_stat_activity WHERE application_name='mooncakedisk' AND wait_event='advisory'"
    with sql.gate():
        complete(path, owner=member)
        await_sql(sql, waiting)
        request(f"{base}/folders/{folder}/acl/91", 200, auth, {"permission": "read"}, method="PUT")
    settled(path, "access_revoked")
    sql("DROP TRIGGER pause ON upload_sessions")

    # 过期会话不因 POST 延寿。硬期限按首次创建计，即使刚刚写过分片也必须拒绝。
    path = create()
    sql(f"UPDATE upload_sessions SET created_at=now()-interval '8 days' WHERE {where(path)}")
    complete(path, status=410)

    # 强制清单写事务回滚，确认自动重试有上限。解除故障后由客户端显式开启下一轮。
    path = create()
    sql("""CREATE FUNCTION fail_manifest() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN RAISE EXCEPTION 'injected'; END $$;
           CREATE TRIGGER fail BEFORE INSERT ON upload_manifests FOR EACH ROW EXECUTE FUNCTION fail_manifest()""")
    complete(path)
    settled(path, "retry_exhausted")
    require(sql(f"SELECT retry_count FROM upload_sessions WHERE {where(path)}") == "2", "重试次数异常")
    sql("DROP TRIGGER fail ON upload_manifests")
    complete(path, expected_revision=1)
    settled(path, revision=2)

    path = create()
    sql("""CREATE TRIGGER pause AFTER INSERT ON upload_manifests FOR EACH ROW
           EXECUTE FUNCTION pause_verification()""")
    with sql.gate():
        complete(path)
        pid = int(await_sql(sql, waiting))
        start = time.monotonic()
        server.kill()
        server.wait(timeout=3)
    await_sql(sql, f"SELECT 1 WHERE NOT EXISTS(SELECT FROM pg_stat_activity WHERE pid={pid})")
    sql("DROP TRIGGER pause ON upload_manifests")
    require(sql(f"SELECT count(*) FROM upload_manifests WHERE {where(path)}") == "0", "崩溃后清单可见")
    with sp.Popen([SERVER], cwd=tmp, env=env) as restarted:
        try:
            wait_ready(restarted)
            settled(path)
            complete(path, status=200)
            elapsed = time.monotonic()-start
            # 在领取后、写结果前使目录及租户分别失效，检查异步路径没有沿用旧授权。
            sql("""CREATE TRIGGER pause AFTER UPDATE ON upload_sessions FOR EACH ROW
                   WHEN (NEW.verification_status='verifying') EXECUTE FUNCTION pause_verification()""")
            for target, code in [(f"{base}/folders/{folder}", 204), (base, 202)]:
                path = create()
                with sql.gate():
                    complete(path)
                    await_sql(sql, waiting)
                    request(target, code, auth, method="DELETE")
                settled(path, "access_revoked")
                if code == 204:
                    folder = request(base + "/folders/root/children", 201, auth, {"name": "complete"})["id"]
            print(f"通过 3.2 · 撤权、过期、目录删除、租户解散、重试耗尽、PID {server.pid} 清单提交前终止，恢复耗时 {elapsed:.3f}s")
        finally:
            restarted.terminate()


def wait_ready(server):
    for _ in range(100):
        require(server.poll() is None, "服务提前退出")
        try:
            require(request("/health", 200) == {"status": "ok"}, "健康检查响应错误")
            break
        except urllib.error.URLError:
            time.sleep(.05)
    else:
        raise RuntimeError("2.1e · 服务未就绪")


def check_api(server, key, other_key, sql):
    wait_ready(server)
    print("通过 2.1e · Drogon HTTP /health")
    if STAGE == "2.1e":
        return
    # 2.1f 和 2.1g 走同一条真实路由。先验证过滤器能拒绝无效凭证，再测试成功响应。
    me = "/api/v1/me"
    for bad in [None, "Basic invalid", "Bearer broken", "Bearer " + token(other_key),
                "Bearer " + token(key, exp=1), "Bearer " + token(key, aud="mail"),
                "Bearer " + token(key, sub="0")]:
        require(request(me, 401, bad) == {"error": "unauthorized"}, "认证错误响应应统一")
    print("通过 2.1f · AuthFilter 7 种拒绝路径")
    if STAGE == "2.1f":
        return
    auth = "Bearer " + token(key)
    # 两次请求只换令牌，不换路径。返回值必须随各自的 sub 变化，防止硬编码用户 ID。
    require(request(me, 200, auth) == {"user_id": 42}, "JWT sub 应为 42")
    require(request(me, 200, "bEaReR   " + token(key, sub="91")) == {"user_id": 91}, "请求身份污染")
    print("通过 2.1g · GET /api/v1/me 多身份")
    if sql:
        check_tenants(sql, auth, key)
        if STAGE in ("4.1", "4.2", "4.3", "4.4", "4.5"):
            from check_storage import check_storage
            check_storage(server, sql, auth, "Bearer " + token(key, sub="91"), request,
                          require, await_sql, wait_ready, SERVER, tmp, env, origin, ranges=not CACHE and STAGE in ("4.2", "4.3", "4.4", "4.5"),
                          resume=not CACHE and STAGE in ("4.3", "4.4", "4.5"), race=race, leases=not CACHE and STAGE in ("4.4", "4.5"),
                          outage=STAGE=="4.5" and not CACHE, baseline=BASELINE, cache=cache, stage=CACHE)
        if STAGE == "3.1":
            check_uploads(server, sql, auth, key)
        if STAGE == "3.2":
            check_complete(server, sql, auth, key)
        if STAGE == "3.4":
            from check_accounting import check_accounting
            check_accounting(sql, auth, "Bearer " + token(key, sub="91"), request, require,
                             await_sql, race, port, storage, server, wait_ready, SERVER, tmp, env)
        if STAGE == "3.3":
            from check_publish import check_publish
            check_publish(server, sql, auth, "Bearer " + token(key, sub="91"), request,
                          require, await_sql, race, wait_ready, SERVER, tmp, env)
        if STAGE in ("2.3", "2.4", "2.5"):
            check_members(sql, auth, key)
        if STAGE in ("2.4", "2.5"):
            check_folders(sql, auth, key)


with tempfile.TemporaryDirectory(prefix="mcd-", dir="/tmp") as directory:
    tmp = Path(directory)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PG", "MCD_"))}
    # 3.4a 在独立的 011 基线上验收，未完成的 012 绝不影响旧关。
    if STAGE == "3.4a":
        from check_quota import check_schema
        try:
            with postgres(tmp, env) as database:
                check_schema(database, ROOT / "sql/012_quota_idempotency.sql")
        except (AssertionError, sp.CalledProcessError) as error:
            detail = str(error) if isinstance(error, AssertionError) else "请检查上方 PostgreSQL 报错"
            sys.exit(f"3.4a · {detail}。编辑 sql/012_quota_idempotency.sql，提示 ./check 3.4a hint")
        sys.exit(0)
    # 3.2a 只需要数据库，复用相同的启动和清理流程，无需生成令牌或打开 HTTP 端口。
    if STAGE == "3.2a":
        from check_verification import check_migration
        with postgres(tmp, env) as database:
            check_migration(database, ROOT / "sql/010_upload_verification.sql", require)
        sys.exit(0)
    key, other_key, public = tmp / "key", tmp / "other", tmp / "public"
    for path in [key, other_key]:
        run("openssl", "genrsa", "-out", path, "2048")
    run("openssl", "rsa", "-in", key, "-pubout", "-out", public)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    env.update(MCD_PORT=str(port), MCD_PUBLIC_KEY=str(public))
    url = f"http://127.0.0.1:{port}"
    if STAGE in ("3.1", "3.2", "3.3", "3.4"):
        storage = tmp / "objects"
        storage.mkdir()
        env["MCD_UPLOAD_DIR"] = str(storage)
    from check_storage import minio
    with (minio(tmp,env) if STAGE in ("4.1", "4.2", "4.3", "4.4", "4.5") else contextlib.nullcontext()) as origin, postgres(tmp, env) as database:
        from check_cache import isolated
        with (isolated(tmp) if CACHE else contextlib.nullcontext()) as cache:
            if CACHE:
                env.update(MCD_REDIS_PORT=cache.port, MCD_REDIS_NEGATIVE="1")
                if CACHE.startswith(("6.","7.","8.")):
                    env.update(MCD_REDIS_NEGATIVE="0", MCD_L1_ENTRIES="1024", MCD_L1_TTL_MS="800")
                if CACHE.startswith(("7.","8.")):
                    cache.measure = sys.argv[-1]=="baseline"
                    env["MCD_L1_TTL_MS"]="5000"
                elif sys.argv[-1]=="baseline":
                    env["MCD_REDIS_NEGATIVE"]="0"
                    cache.mode=os.getenv("STAGE5_MODE","merged")
                    if CACHE.startswith("6."):
                        env["MCD_L1_TTL_MS"]="5000"
                        cache.mode="l1"
                    else:
                        require(cache.mode in ("off","redis","merged","whole"),"未知 Stage 5 对照配置")
                    if cache.mode=="off":
                        env.pop("MCD_REDIS_PORT")
                    env["MCD_REDIS_MERGE"]="0" if cache.mode=="redis" else "1"
                    env["MCD_REDIS_WHOLE"]="1" if cache.mode=="whole" else "0"
                    cache.benchmark=True
            server = sp.Popen([SERVER], cwd=tmp, env=env)
            try:
                check_api(server, key, other_key, database)
            finally:
                if server.poll() is None:
                    server.terminate()
                try:
                    server.wait(timeout=5)
                except sp.TimeoutExpired:
                    server.kill()
                    server.wait()
