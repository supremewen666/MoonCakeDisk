"""0.4 只在临时 PostgreSQL 安装可控时钟。代理屏障停在真实 MinIO 第三片返回后。"""
import contextlib
import http.client
import threading
import time


def check_leases(port,path,auth,relay,sql,require,await_sql,race,old,v7,new,v8,pid,tmp):
    fixed = path+"?version_id="+old
    where = f"tenant_id=1 AND version_id='{old}'"
    count = f"SELECT ref_count FROM manifest_refs JOIN file_versions USING(tenant_id,manifest_id) WHERE {where}"
    idle = f"SELECT 1 WHERE NOT EXISTS(SELECT 1 FROM read_leases WHERE {where})"
    retire = f"SELECT retire_version(1,'{old}')"
    await_sql(sql,idle)
    require(sql(count)=="1" and sql(f"SELECT retain_until IS NOT NULL FROM version_lifetime WHERE {where}")=="t",
            "sql/014_read_leases.sql 替换后应保留一份 v7 引用")
    require(sql(f"SELECT retire_version(1,'{new}')")=="f" and sql(retire)=="f","当前版或保留期内不可回收")
    sql(f"""CREATE TABLE fixture_clock AS SELECT retain_until-interval '1 second' AS stamp
            FROM version_lifetime WHERE {where};
            CREATE OR REPLACE FUNCTION read_clock() RETURNS timestamptz LANGUAGE sql VOLATILE
            AS $$ SELECT stamp FROM fixture_clock $$;
            CREATE OR REPLACE FUNCTION lease_ms() RETURNS integer LANGUAGE sql AS $$ SELECT 3000 $$""")

    def get(url,offset=None):
        conn=http.client.HTTPConnection("127.0.0.1",port,timeout=6)
        headers={"Authorization":auth}
        if offset is not None:
            headers["Range"]=f"bytes={offset}-"
        conn.request("GET",url,headers=headers)
        return conn.getresponse()

    @contextlib.contextmanager
    def blocked(url):
        relay.block_read=len(relay.reads)+3
        relay.blocked,relay.resume_get=threading.Event(),threading.Event()
        try:
            with get(url) as reply:
                require(reply.status==200 and relay.blocked.wait(2),"未触发第三片屏障")
                yield reply
        finally:
            relay.resume_get.set()

    # 先证明授予租约与 GC 确实互斥。阻塞位于 INSERT 后、COMMIT 前。
    sql("""CREATE FUNCTION hold_grant() RETURNS trigger LANGUAGE plpgsql AS $$
           BEGIN PERFORM pg_advisory_xact_lock(2304); RETURN NEW; END $$;
           CREATE TRIGGER pause_grant AFTER INSERT ON read_leases
           FOR EACH ROW EXECUTE FUNCTION hold_grant()""")
    try:
        def compete():
            sql("UPDATE fixture_clock SET stamp=stamp+interval '1 second'")
            return sql("SET application_name='mooncakedisk'; "+retire)
        relay.block_read=len(relay.reads)+3
        relay.blocked,relay.resume_get=threading.Event(),threading.Event()
        start=time.monotonic()
        reply,result=race(sql,lambda:get(fixed),compete)
        with reply:
            require(result=="f" and reply.status==200 and relay.blocked.wait(2),
                    "4.4-01 等锁后的 GC 必须重新检查已提交租约")
            require(sql(count)=="1" and sql(retire)=="f","有效流保护失效")
            before=len(relay.reads)
            with get(fixed,75000) as denied:
                require(denied.status==410 and not denied.getheader("X-Version-Id") and
                        not denied.getheader("Content-Range") and len(relay.reads)==before,
                        f"src/pg_store.cpp 到达截止点预期 410 且无回源，实际 {denied.status}")
            await_sql(sql,f"""SELECT 1 FROM read_leases WHERE {where}
                AND expires_at=read_clock()+interval '3 seconds'""")
            relay.resume_get.set()
            require(reply.read()==v7,"过期前已授权的流续租后应完整读回 v7")
    finally:
        relay.resume_get.set()
        sql("DROP TRIGGER pause_grant ON read_leases")
    await_sql(sql,idle)
    require(sql(retire)=="t" and sql(retire)=="f" and sql(count)=="0","最后引用仅可释放一次")
    with get(fixed) as gone:
        require(gone.status==410,"清单释放后应保留 410 墓碑")
    prefix=tmp/"client-v7.part"
    prefix.unlink()
    with get(path) as latest:
        require(latest.status==200 and latest.getheader("X-Version-Id")==new,"从零请求最新版失败")
        prefix.write_bytes(latest.read())
    require(prefix.read_bytes()==v8 and not any(m=="DELETE" for m,_,_ in relay.events),
            "重下 v8 内容错误或提前物理删除")
    print(f"通过 0.4 API {pid} 等锁、过期 410、原流续租、引用 1→0、从零重下 {len(v8)} B，耗时 {time.monotonic()-start:.3f}s")

    # 同一清单由两版引用。保留已崩溃流的租约记录，时钟跨过 TTL 后才能释放引用。
    print(sql("""BEGIN;
        INSERT INTO file_versions(tenant_id,file_id,version_id,version_number,manifest_id,created_by)
            SELECT 99,1,gen_random_uuid(),1,gen_random_uuid(),42;
        INSERT INTO file_versions(tenant_id,file_id,version_id,version_number,manifest_id,created_by)
            SELECT 99,1,gen_random_uuid(),2,manifest_id,42 FROM file_versions WHERE tenant_id=99;
        UPDATE fixture_clock SET stamp=stamp+interval '8 days';
        INSERT INTO read_leases(tenant_id,version_id,expires_at)
            SELECT 99,version_id,read_clock()+interval '3 seconds' FROM file_versions
            WHERE tenant_id=99 AND version_number=1;
        DO $$ DECLARE v uuid; eligible boolean; BEGIN
            SELECT version_id INTO STRICT v FROM file_versions WHERE tenant_id=99 AND version_number=1;
            eligible := retire_version(99,v);
            IF eligible OR (SELECT ref_count FROM manifest_refs WHERE tenant_id=99)<>2
                THEN RAISE EXCEPTION 'active lease'; END IF;
            UPDATE fixture_clock SET stamp=stamp+interval '3 seconds';
            eligible := retire_version(99,v);
            IF eligible OR (SELECT ref_count FROM manifest_refs WHERE tenant_id=99)<>1
                THEN RAISE EXCEPTION 'shared manifest'; END IF;
        END $$;
        INSERT INTO file_versions(tenant_id,file_id,version_id,version_number,manifest_id,created_by)
            SELECT 98,i,gen_random_uuid(),1,gen_random_uuid(),42 FROM generate_series(1,10000) i;
        ANALYZE version_lifetime;
        ANALYZE manifest_refs;
        EXPLAIN (ANALYZE,BUFFERS) SELECT 1 FROM version_lifetime
            WHERE tenant_id=99 AND version_id=(SELECT version_id FROM file_versions
              WHERE tenant_id=99 AND file_id=1 AND version_number=2) FOR SHARE;
        EXPLAIN (ANALYZE,BUFFERS) SELECT ref_count FROM manifest_refs
            WHERE tenant_id=99 AND manifest_id=(SELECT manifest_id FROM file_versions
              WHERE tenant_id=99 AND file_id=1 AND version_number=2);
        INSERT INTO read_leases(tenant_id,version_id,expires_at)
            SELECT 99,gen_random_uuid(),clock_timestamp() FROM generate_series(1,10000);
        INSERT INTO read_leases(tenant_id,version_id,expires_at)
            VALUES(1,'00000000-0000-0000-0000-000000000000',clock_timestamp()+interval '30 seconds');
        ANALYZE read_leases;
        EXPLAIN (ANALYZE,BUFFERS) SELECT 1 FROM read_leases
            WHERE tenant_id=1 AND version_id='00000000-0000-0000-0000-000000000000'
              AND expires_at>clock_timestamp() LIMIT 1;
        ROLLBACK;"""))
    # 明确失租和持续续租失败均须短读。序列不随事务失败回滚，可证明真的触发重试。
    for rejected in (False,True):
        if rejected:
            sql("""CREATE SEQUENCE retries;
                   CREATE FUNCTION fail_renew() RETURNS trigger LANGUAGE plpgsql AS $$
                   BEGIN PERFORM nextval('retries'); RAISE EXCEPTION 'renew unavailable'; END $$;
                   CREATE TRIGGER reject_renew BEFORE UPDATE ON read_leases
                   FOR EACH ROW EXECUTE FUNCTION fail_renew()""")
        start=time.monotonic()
        with blocked(path) as response:
            if not rejected:
                sql("UPDATE fixture_clock SET stamp=stamp+interval '3 seconds'")
            try:
                response.read()
                raise AssertionError("src/download.hpp 失租后仍然完整发送")
            except http.client.IncompleteRead as error:
                require(error.partial==v8[:131072],"短读前缀不符")
            elapsed=time.monotonic()-start
            if rejected:
                require(int(sql("SELECT last_value FROM retries"))>=2 and 2.6<=elapsed<3.9,
                        f"续租未重试或超过安全界限 {elapsed}")
            else:
                require(elapsed<2.6,"明确失租未及时中断")
        await_sql(sql,"SELECT 1 WHERE NOT EXISTS(SELECT 1 FROM read_leases)")
        print(f"通过 4.4 {'持续续租失败' if rejected else '明确失租'}，短读 131072 B，{elapsed:.3f}s，租约已释放")
