-- 现有企业默认正常。状态和时间一起更新，避免后台把半完成记录当成新任务。
BEGIN;
ALTER TABLE tenants
    ADD COLUMN status VARCHAR(16) NOT NULL DEFAULT 'active',
    ADD COLUMN deletion_requested_at TIMESTAMPTZ,
    ADD COLUMN deleted_at TIMESTAMPTZ,
    ADD CONSTRAINT valid_tenant_state CHECK (
        (status='active' AND deletion_requested_at IS NULL AND deleted_at IS NULL)
        OR (status='deleting' AND deletion_requested_at IS NOT NULL AND deleted_at IS NULL)
        OR (status='deleted' AND deletion_requested_at IS NOT NULL AND deleted_at IS NOT NULL)
    );
COMMENT ON COLUMN tenants.status IS '生命周期，只有 active 允许业务访问';
COMMENT ON COLUMN tenants.deletion_requested_at IS '管理员申请解散时间，进入后台清理队列';
COMMENT ON COLUMN tenants.deleted_at IS '关联数据清理完成时间，保留企业墓碑';
-- 清理器只扫描尚未完成的任务，重启后仍然能够继续。
CREATE INDEX tenants_pending_cleanup ON tenants (deletion_requested_at, tenant_id)
    WHERE status='deleting';
COMMIT;
