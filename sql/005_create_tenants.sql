CREATE TABLE tenants (
    tenant_id BIGINT GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    name VARCHAR(100) NOT NULL CHECK (name <> ''),
    created_at TIMESTAMPTZ NOT NULL DEFAULT CURRENT_TIMESTAMP
);

COMMENT ON TABLE tenants IS '企业租户，和首位管理员在同一事务创建';
COMMENT ON COLUMN tenants.tenant_id IS '数据库生成的企业 ID';
COMMENT ON COLUMN tenants.name IS '企业显示名称，可重名';
COMMENT ON COLUMN tenants.created_at IS '创建企业的事务开始时间';
