"""3.4a 教学验收。所有 SQL 都在 check_http 的一次性 PostgreSQL 集群中执行。"""
import sys

HINTS = [
    ("把上限与三类占用分别列出。一个负数可以把超额的正数抵消，所以只检查总和够吗？",
     "租户编号可直接作主键。用列约束保护每个计数器，表级 CHECK 保护总量，求和前可转 numeric 防止 BIGINT 溢出。"),
    ("分别考虑谁持有这笔预留，以及两个线程是否在抢同一片。两种身份需要不同的约束。",
     "用 gen_random_uuid() 分配持有者身份，逻辑唯一键只包含 tenant_id、upload_id、part_number。两个时间默认值可共用 CURRENT_TIMESTAMP。"),
    ("同一个 Key 能否跨用户复用？把占位与完成两种合法状态列成真值表。",
     "唯一约束不含请求参数。用 IS NULL 和 IS NOT NULL 明确区分两种状态，再用 jsonb_typeof 检查对象类型。CHECK 会放过 UNKNOWN。"),
    ("清理线程不知道租户 ID，只知道当前时间。哪个字段应该排在索引最左侧？",
     "两个过期表各建一个以 expires_at 开头的普通 B-tree。不要用 now() 构造随时间变化的部分索引谓词。用 COMMENT ON TABLE 和 COMMENT ON COLUMN 补齐说明。"),
]


def check_schema(sql, migration):
    def expect(query, value, detail):
        actual = sql(query)
        if actual != value:
            raise AssertionError(f"{detail}，预期 {value}，实际 {actual or '空结果'}")

    def rejects(statement, detail, condition="check_violation"):
        # 每个反例独立回滚。只有指定类别的异常才计为通过，避免把拼写错误当成约束生效。
        expect(f"""BEGIN;
            DO $$ BEGIN
                {statement};
            EXCEPTION WHEN {condition} THEN
                PERFORM set_config('course.rejected','yes',true);
            END $$;
            SELECT current_setting('course.rejected',true); ROLLBACK;""",
            "yes", detail + "，数据库应拒绝该写入")

    def table(step, name, fields):
        expect(f"SELECT to_regclass('public.{name}') IS NOT NULL", "t",
               f"TODO {step} · 缺少表 {name}")
        columns = sql(f"""SELECT attname,typname,attnotnull FROM pg_attribute a
            JOIN pg_type t ON t.oid=a.atttypid WHERE attrelid='{name}'::regclass
            AND attnum>0 AND NOT attisdropped""")
        actual = {col: (kind, required) for col, kind, required in
                  (row.split('|') for row in columns.splitlines())}
        for field, kind in fields.items():
            wanted = (kind, "f" if field in ("response_status", "response_body") else "t")
            if actual.get(field) != wanted:
                raise AssertionError(f"TODO {step} · {name}.{field} 预期 (PG 类型, 非空) {wanted}，"
                                     f"实际 {actual.get(field, '缺列')}")
        expect(f"SELECT count(*) FROM pg_constraint WHERE conrelid='{name}'::regclass AND contype='f'",
               "0", f"TODO {step} · 沿用项目的无物理外键约定")

    print(f"3.4a · 在临时库的 011 基线上执行 {migration.name}", flush=True)
    sql("INSERT INTO tenants(name) VALUES ('before-012')")
    sql("""INSERT INTO upload_sessions(tenant_id,upload_id,user_id,folder_id,filename,file_size_bytes,part_size_bytes)
           VALUES (1,'00000000-0000-4000-8000-000000000010',42,1,'before',0,4)""")
    snapshot = "SELECT to_jsonb(s) FROM upload_sessions s WHERE tenant_id=1"
    before = sql(snapshot)
    sql(migration.read_text())
    expect(snapshot, before, "迁移不得破坏已有会话")
    expect("SELECT name FROM tenants WHERE tenant_id=1", "before-012", "迁移不得改变旧租户")

    table(1, "tenant_quotas", dict(tenant_id="int8", quota_limit_bytes="int8", published_bytes="int8",
                                   uploading_bytes="int8", reserved_bytes="int8", updated_at="timestamptz"))
    expect("""SELECT count(*) FROM pg_attribute WHERE attrelid='tenant_quotas'::regclass
              AND attname='available_bytes' AND NOT attisdropped""", "0", "TODO 1 · 可用容量应由三个计数器推导")
    quota = "INSERT INTO tenant_quotas(tenant_id,quota_limit_bytes) VALUES (91,10)"
    sql(quota)
    expect("SELECT published_bytes,uploading_bytes,reserved_bytes FROM tenant_quotas WHERE tenant_id=91",
           "0|0|0", "TODO 1 · 新租户默认用量")
    rejects(quota, "TODO 1 · 同一租户重复建账", "unique_violation")
    sql("INSERT INTO tenant_quotas(tenant_id,quota_limit_bytes) VALUES (92,0)")
    for field in ("quota_limit_bytes", "published_bytes", "uploading_bytes", "reserved_bytes"):
        rejects(f"UPDATE tenant_quotas SET {field}=-1 WHERE tenant_id=91", f"TODO 1 · {field} 不得为负")
    sql("UPDATE tenant_quotas SET published_bytes=5,uploading_bytes=3,reserved_bytes=2 WHERE tenant_id=91")
    for field in ("published_bytes", "uploading_bytes", "reserved_bytes"):
        rejects(f"UPDATE tenant_quotas SET {field}={field}+1 WHERE tenant_id=91", f"TODO 1 · {field} 超额 1 字节")
    print("通过 TODO 1 · 租户唯一、零额度、负值、恰好用满和超额")

    times = dict(created_at="timestamptz", expires_at="timestamptz")
    table(2, "quota_reservations", dict(reservation_id="uuid", tenant_id="int8", upload_id="uuid",
                                        part_number="int4", reserved_bytes="int8", **times))
    expect("""SELECT string_agg(a.attname,',') FROM pg_constraint c
              JOIN pg_attribute a ON a.attrelid=c.conrelid
              AND a.attnum=ANY(c.conkey)
              WHERE c.conrelid='quota_reservations'::regclass AND c.contype='p'""",
           "reservation_id", "TODO 2 · 预留主键")
    key = "'00000000-0000-4000-8000-000000000001'"
    other = "'00000000-0000-4000-8000-000000000002'"
    part = "INSERT INTO quota_reservations(tenant_id,upload_id,part_number,reserved_bytes) VALUES "
    sql(part + f"(91,{key},0,1),(92,{key},0,1),(91,{other},0,1),(91,{key},65535,5242880)")
    rejects(part + f"(91,{key},0,2)", "TODO 2 · 同片重复预留", "unique_violation")
    for n, size in [(-1, 1), (65536, 1), (1, 0), (1, 5242881)]:
        rejects(part + f"(91,{key},{n},{size})", f"TODO 2 · 编号 {n}，字节数 {size}")
    expect("""SELECT count(DISTINCT reservation_id),bool_and(abs(extract(epoch FROM expires_at-created_at)-10)<0.1)
              FROM quota_reservations""", "4|t", "TODO 2 · 独立 UUID 与 10 秒 TTL")
    rejects("UPDATE quota_reservations SET expires_at=created_at", "TODO 2 · 零时长")
    print("通过 TODO 2 · 逻辑片隔离、预留身份、片号和大小边界、TTL")

    table(3, "idempotency_records", dict(tenant_id="int8", user_id="int8", operation="text",
          idempotency_key="uuid", request_params="jsonb", response_status="int2", response_body="jsonb", **times))
    record = "INSERT INTO idempotency_records(tenant_id,user_id,operation,idempotency_key,request_params) VALUES "
    for tenant, user, op, token in [(91,42,'publish',key),(92,42,'publish',key),(91,43,'publish',key),
                                    (91,42,'restore',key),(91,42,'publish',other)]:
        sql(record + f"({tenant},{user},'{op}',{token},'{{}}')")
    rejects(record + f"""(91,42,'publish',{key},'{{"new":1}}')""", "TODO 3 · 同键异参也应冲突", "unique_violation")
    expect("""SELECT count(*) FROM idempotency_records WHERE response_status IS NULL AND response_body IS NULL
              AND abs(extract(epoch FROM expires_at-created_at)-86400)<0.1""",
           "5", "TODO 3 · 默认占位和 24 小时 TTL")
    change = "UPDATE idempotency_records SET "
    # 确保上下边界以及 JSON 对象都能通过，不能用永远拒绝 UPDATE 的约束蒙混过关。
    for value in ["operation=''","operation='   '", "request_params='[]'", "request_params='null'", "expires_at=created_at",
                  "response_status=201", "response_body='{}'", "response_status=99,response_body='{}'",
                  "response_status=600,response_body='{}'", "response_status=201,response_body='null'",
                  "response_status=201,response_body='[]'"]:
        rejects(change + value + " WHERE tenant_id=92", "TODO 3 · " + value)
    for code in (100,201,409,599):
        sql(change + f"response_status={code},response_body='{{}}' WHERE tenant_id=92")
    print("通过 TODO 3 · 四维作用域、JSONB 对象、占位、完整响应和 TTL")

    for name in ("tenant_quotas", "quota_reservations", "idempotency_records"):
        expect(f"SELECT length(btrim(obj_description('{name}'::regclass,'pg_class')))>0", "t",
               f"TODO 4 · 缺少 {name} 表注释")
        expect(f"""SELECT string_agg(attname,',') FROM pg_attribute WHERE attrelid='{name}'::regclass
               AND attnum>0 AND NOT attisdropped AND coalesce(btrim(col_description(attrelid,attnum)),'')=''""",
               "", f"TODO 4 · {name} 缺少列注释")
        if name != "tenant_quotas":
            expect(f"""SELECT EXISTS(SELECT FROM pg_index i JOIN pg_class c ON c.oid=i.indexrelid
                JOIN pg_am am ON am.oid=c.relam JOIN pg_attribute a ON a.attrelid=i.indrelid
                AND a.attnum=i.indkey[0] WHERE i.indrelid='{name}'::regclass AND i.indisvalid
                AND i.indpred IS NULL AND am.amname='btree' AND a.attname='expires_at')""",
                "t", f"TODO 4 · {name} 需要以 expires_at 开头的普通 B-tree")
    print("通过 TODO 4 · 过期扫描索引与表列注释")
    # 模拟升级前已有两个正式版本和一个未发布会话。历史分片仍在，不能和版本重复计量。
    sql("""INSERT INTO upload_sessions(tenant_id,upload_id,user_id,folder_id,filename,file_size_bytes,
            part_size_bytes,verification_status,verification_revision,expected_sha256,verified_at,
            publish_status,published_version_id,published_at)
        SELECT 1,gen_random_uuid(),42,1,'menu',n,4,'verified',1,decode(repeat('01',32),'hex'),now(),
            'published',gen_random_uuid(),now() FROM generate_series(2,3) n;
        INSERT INTO upload_sessions(tenant_id,upload_id,user_id,folder_id,filename,file_size_bytes,part_size_bytes)
            VALUES(1,gen_random_uuid(),42,1,'new',4,4);
        INSERT INTO upload_parts(tenant_id,upload_id,part_number,size_bytes,sha256,object_id)
            SELECT 1,upload_id,0,file_size_bytes,decode(repeat('01',32),'hex'),gen_random_uuid()
            FROM upload_sessions WHERE tenant_id=1 AND file_size_bytes>0;
        INSERT INTO upload_manifests(tenant_id,upload_id,verification_revision,file_size_bytes,sha256,parts)
            SELECT 1,upload_id,1,file_size_bytes,expected_sha256,'[]' FROM upload_sessions WHERE publish_status='published';
        INSERT INTO files(tenant_id,folder_id,filename,current_version_id)
            SELECT 1,1,'menu',published_version_id FROM upload_sessions WHERE file_size_bytes=3;
        INSERT INTO file_versions(tenant_id,file_id,version_id,version_number,manifest_id,created_by)
            SELECT 1,1,published_version_id,s.file_size_bytes-1,m.manifest_id,42
            FROM upload_sessions s JOIN upload_manifests m USING(tenant_id,upload_id)""")
    sql(migration.with_name("013_quota_accounting.sql").read_text())
    expect("SELECT published_bytes,uploading_bytes,reserved_bytes FROM tenant_quotas WHERE tenant_id=1",
           "5|4|0", "013 应保留历史版本用量并排除已发布的分片")
    print("通过 013 · 旧租户用量回填")
    print(sql("""BEGIN;
        INSERT INTO quota_reservations(tenant_id,upload_id,part_number,reserved_bytes)
            SELECT 100,gen_random_uuid(),0,1 FROM generate_series(1,10000);
        INSERT INTO idempotency_records(tenant_id,user_id,operation,idempotency_key,request_params)
            SELECT 100,1,'publish',gen_random_uuid(),'{}' FROM generate_series(1,10000);
        ANALYZE quota_reservations;
        ANALYZE idempotency_records;
        EXPLAIN SELECT tenant_id FROM quota_reservations WHERE expires_at<=statement_timestamp()
            ORDER BY expires_at LIMIT 1;
        EXPLAIN SELECT ctid FROM idempotency_records WHERE expires_at<=statement_timestamp()
            ORDER BY expires_at LIMIT 100 FOR UPDATE SKIP LOCKED;
        ROLLBACK;"""))


if __name__ == "__main__":
    for step, (first, second) in enumerate(HINTS, 1):
        print(f"TODO {step} · Hint 1  {first}")
        if sys.argv[1] == "hint2":
            print(f"         Hint 2  {second}")
