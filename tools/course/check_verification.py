"""3.2a 迁移验收。所有数据只存在于本次创建的 PostgreSQL 临时集群。"""


def check_migration(sql, migration, require):
    print(f"3.2a · {migration.name} · 旧会话升级与校验状态约束", flush=True)
    # 通过 3.1 原有列集合写入会话。无物理外键，夹具只构造迁移涉及的两张表。
    insert = """INSERT INTO upload_sessions
        (tenant_id,upload_id,user_id,folder_id,filename,file_size_bytes,part_size_bytes)
        VALUES (1,gen_random_uuid(),42,10,'report.pdf',4,4)"""
    sql(insert)
    sql("""INSERT INTO upload_parts(tenant_id,upload_id,part_number,size_bytes,sha256,object_id)
           SELECT tenant_id,upload_id,0,4,decode(repeat('ab',32),'hex'),gen_random_uuid()
           FROM upload_sessions""")
    snapshot = """SELECT s.tenant_id,s.upload_id,s.user_id,s.folder_id,s.filename,s.file_size_bytes,
        s.part_size_bytes,s.created_at,p.part_number,p.size_bytes,p.sha256,p.object_id,p.stored_at
        FROM upload_sessions s JOIN upload_parts p USING(tenant_id,upload_id)"""
    original = sql(snapshot)
    sql(migration.read_text())
    require(sql(snapshot) == original, "迁移改变了旧会话或分片引用")
    columns = sql("""SELECT attname FROM pg_attribute
        WHERE attrelid='upload_sessions'::regclass AND attnum>0 AND NOT attisdropped
          AND length(trim(col_description(attrelid,attnum)))>0""").splitlines()
    needed = {"verification_status", "verification_revision", "expected_sha256",
              "verification_error", "retry_count", "next_retry_at", "verified_at"}
    missing = sorted(needed.difference(columns))
    require(not missing, f"sql/{migration.name} 缺少字段或列注释 {missing}")
    sql(insert)
    require(sql("""SELECT count(*) FROM upload_sessions WHERE verification_status='not_requested'
        AND verification_revision=0 AND expected_sha256 IS NULL AND verification_error IS NULL
        AND retry_count=0 AND next_retry_at IS NULL AND verified_at IS NULL""") == "2",
        "已有会话和旧格式新建会话都应处于初始状态")

    # 每个样本独立回滚。以下内容全部是固定测试常量，绝不拼接客户端请求值。
    active = "verification_revision=1,expected_sha256=decode(repeat('ab',32),'hex')"
    pending = f"verification_status='pending',{active}"
    valid = [pending, pending + ",retry_count=1,next_retry_at=now()",
             f"verification_status='verifying',{active}",
             f"verification_status='failed',{active},verification_error='digest_mismatch'",
             f"verification_status='verified',{active},verified_at=now()",
             "verification_status='pending',verification_revision=2,expected_sha256=decode(repeat('cd',32),'hex')"]
    for assignment in valid:
        sql(f"BEGIN; UPDATE upload_sessions SET {assignment}; ROLLBACK;")

    invalid = ["verification_status=NULL", "verification_revision=NULL", "retry_count=NULL",
               "retry_count=-1", "retry_count=1", "verification_revision=1",
               "expected_sha256=decode(repeat('aa',32),'hex')",
               f"verification_status='unknown',{active}", "verification_status='pending',verification_revision=1",
               "verification_status='pending',verification_revision=0,expected_sha256=decode(repeat('ab',32),'hex')",
               pending + ",verified_at=now()", pending + ",verification_error='old'",
               f"verification_status='verified',{active}", f"verification_status='failed',{active}",
               f"verification_status='failed',{active},verification_error=''",
               f"verification_status='verifying',{active},next_retry_at=now()"]
    for length in (31, 33, 64):
        invalid.append(f"verification_status='pending',verification_revision=1,"
                       f"expected_sha256=decode(repeat('ab',{length}),'hex')")
    for assignment in invalid:
        # 只接受非空或 CHECK 约束拒绝。语法错误、缺表等异常必须暴露给学习者。
        result = sql(f"""BEGIN;
            DO $$ BEGIN
                UPDATE upload_sessions SET {assignment};
            EXCEPTION WHEN check_violation OR not_null_violation THEN
                PERFORM set_config('course.rejected','yes',true);
            END $$;
            SELECT current_setting('course.rejected',true); ROLLBACK;""")
        require(result == "yes", f"预期数据库拒绝，实际接受 {assignment}，检查状态约束")
    print(f"通过 3.2a · 旧数据、默认值、注释、{len(valid)} 个合法和 {len(invalid)} 个非法样本")

    # 少数待处理会话混在历史数据中，输出真实计划，不硬编码某一版本的优化器结果。
    print(sql(f"""BEGIN;
        {insert.replace("VALUES (","SELECT ").rstrip(")")} FROM generate_series(1,10000);
        UPDATE upload_sessions SET {pending} WHERE upload_id IN (SELECT upload_id FROM upload_sessions LIMIT 5);
        ANALYZE upload_sessions;
        EXPLAIN (ANALYZE,BUFFERS) SELECT tenant_id,upload_id FROM upload_sessions
        WHERE verification_status='pending' AND (next_retry_at IS NULL OR next_retry_at<=statement_timestamp())
        ORDER BY next_retry_at NULLS LAST,created_at LIMIT 1 FOR UPDATE SKIP LOCKED;
        ROLLBACK;"""))
