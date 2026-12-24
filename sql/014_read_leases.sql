-- 4.4 在维护窗口执行，停旧写入者。版本和清单本体仍只追加。
BEGIN;
CREATE TABLE version_lifetime (
    tenant_id bigint NOT NULL,
    version_id uuid NOT NULL,
    retain_until timestamptz,
    released boolean NOT NULL DEFAULT false,
    PRIMARY KEY (tenant_id,version_id),
    CHECK (NOT released OR retain_until IS NOT NULL)
);
COMMENT ON COLUMN version_lifetime.retain_until IS '当前版本为 NULL，旧版本截止点为开区间右端';
CREATE TABLE manifest_refs (
    tenant_id bigint NOT NULL,
    manifest_id uuid NOT NULL,
    ref_count bigint NOT NULL CHECK (ref_count >= 0),
    PRIMARY KEY (tenant_id,manifest_id)
);
CREATE TABLE read_leases (
    tenant_id bigint NOT NULL,
    version_id uuid NOT NULL,
    lease_id uuid NOT NULL DEFAULT gen_random_uuid(),
    expires_at timestamptz NOT NULL,
    PRIMARY KEY (tenant_id,version_id,lease_id)
);
-- 用复合主键前缀查某版活跃租约，续租更新的 expires_at 暂不建索引。
-- 生产取主库实时时钟。仅隔离验收库替换函数，不接受客户端提供的时间。
CREATE FUNCTION read_clock() RETURNS timestamptz LANGUAGE sql VOLATILE AS
    $$ SELECT clock_timestamp() $$;
CREATE FUNCTION retention_window() RETURNS interval LANGUAGE sql AS
    $$ SELECT interval '168 hours' $$;
CREATE FUNCTION lease_ms() RETURNS integer LANGUAGE sql AS $$ SELECT 30000 $$;

-- 历史数据只能用后继版本的写入时间近似替换时刻。缺少后继时保守保留。
INSERT INTO version_lifetime(tenant_id,version_id,retain_until)
SELECT tenant_id,version_id,lead(created_at) OVER
    (PARTITION BY tenant_id,file_id ORDER BY version_number) + retention_window()
FROM file_versions;
INSERT INTO manifest_refs(tenant_id,manifest_id,ref_count)
SELECT tenant_id,manifest_id,count(*) FROM file_versions GROUP BY tenant_id,manifest_id;

-- 发布已经锁定 files。只有真正 INSERT 新版本才执行一次，幂等重放不增计数。
-- 先锁旧生命周期行再读时钟，避免把等待下载准入的时间算进保留期。
CREATE FUNCTION register_version() RETURNS trigger LANGUAGE plpgsql AS $$
DECLARE previous uuid;
BEGIN
    IF NEW.version_number > 1 THEN
        SELECT version_id INTO STRICT previous FROM file_versions
        WHERE tenant_id=NEW.tenant_id AND file_id=NEW.file_id AND version_number=NEW.version_number-1;
        PERFORM 1 FROM version_lifetime WHERE tenant_id=NEW.tenant_id AND version_id=previous
            AND retain_until IS NULL FOR UPDATE;
        IF NOT FOUND THEN RAISE EXCEPTION 'missing current version'; END IF;
        UPDATE version_lifetime SET retain_until=read_clock()+retention_window()
        WHERE tenant_id=NEW.tenant_id AND version_id=previous;
    END IF;
    INSERT INTO version_lifetime(tenant_id,version_id) VALUES(NEW.tenant_id,NEW.version_id);
    INSERT INTO manifest_refs(tenant_id,manifest_id,ref_count) VALUES(NEW.tenant_id,NEW.manifest_id,1)
    ON CONFLICT(tenant_id,manifest_id) DO UPDATE SET ref_count=manifest_refs.ref_count+1
        WHERE manifest_refs.ref_count>0;
    IF NOT FOUND THEN RAISE EXCEPTION 'retired manifest'; END IF;
    RETURN NEW;
END $$;
CREATE TRIGGER version_registered AFTER INSERT ON file_versions
    FOR EACH ROW EXECUTE FUNCTION register_version();

-- 仅限后台调用。返回 true 表示本次释放了最后一个持久引用，未删除对象。
-- 每条路径先锁同一生命周期行。READ COMMITTED 下等待结束后用新语句看租约，
-- 空结果无行可锁，所以绝不能只锁 read_leases。过期版本保留墓碑以回答 410。
CREATE FUNCTION retire_version(t bigint,v uuid) RETURNS boolean LANGUAGE plpgsql VOLATILE AS $$
DECLARE life version_lifetime%ROWTYPE; remaining bigint; stamp timestamptz;
BEGIN
    SELECT tenant_id,version_id,retain_until,released INTO STRICT life
        FROM version_lifetime WHERE tenant_id=t AND version_id=v FOR UPDATE;
    stamp := read_clock();
    IF life.released OR life.retain_until IS NULL OR life.retain_until>stamp THEN RETURN false; END IF;
    IF EXISTS (SELECT 1 FROM read_leases WHERE tenant_id=t AND version_id=v AND expires_at>stamp)
        THEN RETURN false; END IF;
    DELETE FROM read_leases WHERE tenant_id=t AND version_id=v AND expires_at<=stamp;
    UPDATE version_lifetime SET released=true WHERE tenant_id=t AND version_id=v;
    UPDATE manifest_refs m SET ref_count=m.ref_count-1 FROM file_versions f
        WHERE f.tenant_id=t AND f.version_id=v AND m.tenant_id=t
          AND m.manifest_id=f.manifest_id AND m.ref_count>0
        RETURNING m.ref_count INTO STRICT remaining;
    RETURN remaining=0;
END $$;
COMMIT;
