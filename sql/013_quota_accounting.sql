-- 维护窗口中执行，先停旧版写入者。迁移与对账复用相同的事实口径。
BEGIN;
ALTER TABLE upload_sessions ADD COLUMN quota_released_at TIMESTAMPTZ,
    ADD CHECK (quota_released_at IS NULL OR publish_status='unpublished');
COMMENT ON COLUMN upload_sessions.quota_released_at IS '过期未发布会话释放容量的时刻，保留历史引用供后续物理 GC 复核';
CREATE INDEX upload_expiry_candidates ON upload_sessions(created_at)
    WHERE publish_status='unpublished' AND quota_released_at IS NULL;

-- 分别聚合，避免历史版本与分片 JOIN 造成乘法放大。过期但未回收的预留仍在账上。
CREATE VIEW quota_facts AS
SELECT t.tenant_id,coalesce(v.bytes,0)::bigint AS published_bytes,
       coalesce(u.bytes,0)::bigint AS uploading_bytes,coalesce(r.bytes,0)::bigint AS reserved_bytes
FROM tenants t
LEFT JOIN (SELECT v.tenant_id,sum(m.file_size_bytes) AS bytes
           FROM file_versions v JOIN upload_manifests m USING(tenant_id,manifest_id)
           GROUP BY v.tenant_id) v USING(tenant_id)
LEFT JOIN (SELECT p.tenant_id,sum(p.size_bytes) AS bytes
           FROM upload_parts p JOIN upload_sessions s USING(tenant_id,upload_id)
           WHERE s.publish_status='unpublished' AND s.quota_released_at IS NULL
           GROUP BY p.tenant_id) u USING(tenant_id)
LEFT JOIN (SELECT tenant_id,sum(reserved_bytes) AS bytes FROM quota_reservations GROUP BY tenant_id) r
USING(tenant_id);

-- 没有套餐配置时不给新增可用空间。旧租户至少保留现有用量，管理员可单独配置额度。
CREATE FUNCTION initial_quota_bytes() RETURNS BIGINT LANGUAGE sql STABLE AS $$
    SELECT coalesce(nullif(current_setting('mooncake.default_quota_bytes',true),'')::bigint,0)
$$;
INSERT INTO tenant_quotas(tenant_id,quota_limit_bytes,published_bytes,uploading_bytes,reserved_bytes)
SELECT tenant_id,greatest(initial_quota_bytes(),published_bytes+uploading_bytes+reserved_bytes),
       published_bytes,uploading_bytes,reserved_bytes FROM quota_facts;

CREATE FUNCTION initialize_quota() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
    INSERT INTO tenant_quotas(tenant_id,quota_limit_bytes) VALUES(NEW.tenant_id,initial_quota_bytes());
    RETURN NEW;
END $$;
CREATE TRIGGER create_quota AFTER INSERT ON tenants FOR EACH ROW EXECUTE FUNCTION initialize_quota();
COMMIT;
