"""Black-box acceptance. All keys, sockets, data and logs belong to this run."""
import base64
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
HTTP = urllib.request.build_opener(urllib.request.ProxyHandler({}))


def require(ok, detail):
    if not ok:
        raise AssertionError(f"{STAGE} · {detail}")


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
    if STAGE not in ("2.2", "2.3", "2.4", "2.5"):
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
    run(*ctl, "-l", tmp / "postgres.log", "-o", f"-k {tmp} -c listen_addresses='' -p 5432",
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
        for script in ["001_create_tenant_members.sql", "005_create_tenants.sql", "006_tenant_lifecycle.sql", "007_folders.sql"]:
            sql((ROOT / "sql" / script).read_text())
        yield sql
    finally:
        run(*ctl, "-m", "fast", "stop", env=env)


def request(path, status, auth=None, body=None, media="application/json", method=None):
    headers = {"Content-Type": media}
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


def check_api(server, key, other_key, sql):
    for _ in range(100):
        require(server.poll() is None, "服务提前退出")
        try:
            require(request("/health", 200) == {"status": "ok"}, "健康检查响应错误")
            break
        except urllib.error.URLError:
            time.sleep(.05)
    else:
        raise RuntimeError("2.1e · 服务未就绪")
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
        if STAGE in ("2.3", "2.4", "2.5"):
            check_members(sql, auth, key)
        if STAGE in ("2.4", "2.5"):
            check_folders(sql, auth, key)


with tempfile.TemporaryDirectory(prefix="mcd-", dir="/tmp") as directory:
    tmp = Path(directory)
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PG", "MCD_"))}
    key, other_key, public = tmp / "key", tmp / "other", tmp / "public"
    for path in [key, other_key]:
        run("openssl", "genrsa", "-out", path, "2048")
    run("openssl", "rsa", "-in", key, "-pubout", "-out", public)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    env.update(MCD_PORT=str(port), MCD_PUBLIC_KEY=str(public))
    url = f"http://127.0.0.1:{port}"
    with postgres(tmp, env) as database:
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
