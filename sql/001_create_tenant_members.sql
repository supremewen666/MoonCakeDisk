-- 1.1 建立成员表。运行 ./check 查看第一个待完成的目标。
-- 示例行：租户 100，用户 42，角色 member，加入时间 2026-01-02 09:00+08。
CREATE TABLE tenant_members (
    tenant_id BIGINT NOT NULL,
    user_id BIGINT NOT NULL,
    role VARCHAR(20) NOT NULL,
    joined_at TIMESTAMPTZ NOT NULL,
    CONSTRAINT idx_member UNIQUE (tenant_id, user_id)
);

COMMENT ON TABLE tenant_members IS '租户与用户对应关系';
COMMENT ON COLUMN tenant_members.tenant_id IS '租户ID';
COMMENT ON COLUMN tenant_members.user_id IS '用户ID';
COMMENT ON COLUMN tenant_members.role IS '用户在该租户中的成员角色';
COMMENT ON COLUMN tenant_members.joined_at IS '用户首次加入该租户的时间';
