-- 3.4a 先建约束。旧租户的用量与新租户初始化由 013 处理。
BEGIN;
CREATE TABLE tenant_quotas (
    tenant_id BIGINT NOT NULL PRIMARY KEY,
    quota_limit_bytes BIGINT NOT NULL CHECK (quota_limit_bytes >= 0),
    published_bytes BIGINT NOT NULL DEFAULT 0 CHECK (published_bytes >= 0),
    uploading_bytes BIGINT NOT NULL DEFAULT 0 CHECK (uploading_bytes >= 0),
    reserved_bytes BIGINT NOT NULL DEFAULT 0 CHECK (reserved_bytes >= 0),
    updated_at TIMESTAMPTZ NOT NULL DEFAULT CURRENT_TIMESTAMP,
    CHECK (published_bytes::numeric + uploading_bytes + reserved_bytes <= quota_limit_bytes)
);
COMMENT ON TABLE tenant_quotas IS '租户容量聚合值，与明细同事务更新';
COMMENT ON COLUMN tenant_quotas.tenant_id IS '每个租户一行';
COMMENT ON COLUMN tenant_quotas.quota_limit_bytes IS '逻辑容量上限，字节';
COMMENT ON COLUMN tenant_quotas.published_bytes IS '全部正式历史版本的字节数';
COMMENT ON COLUMN tenant_quotas.uploading_bytes IS '已登记但尚未发布或释放的字节数';
COMMENT ON COLUMN tenant_quotas.reserved_bytes IS '已预留且尚未确认或回收的字节数';
COMMENT ON COLUMN tenant_quotas.updated_at IS '最后一次修改计数的时刻';

CREATE TABLE quota_reservations (
    reservation_id UUID NOT NULL PRIMARY KEY DEFAULT gen_random_uuid(),
    tenant_id BIGINT NOT NULL,
    upload_id UUID NOT NULL,
    part_number INTEGER NOT NULL CHECK (part_number BETWEEN 0 AND 65535),
    reserved_bytes BIGINT NOT NULL CHECK (reserved_bytes BETWEEN 1 AND 5242880),
    created_at TIMESTAMPTZ NOT NULL DEFAULT CURRENT_TIMESTAMP,
    expires_at TIMESTAMPTZ NOT NULL DEFAULT CURRENT_TIMESTAMP + interval '10 seconds',
    UNIQUE (tenant_id,upload_id,part_number),
    CHECK (expires_at > created_at)
);
COMMENT ON TABLE quota_reservations IS '跨磁盘写入保留的容量，每逻辑片至多一个持有者';
COMMENT ON COLUMN quota_reservations.reservation_id IS '随机所有权令牌，旧持有者不能释放新预留';
COMMENT ON COLUMN quota_reservations.tenant_id IS '配额归属企业';
COMMENT ON COLUMN quota_reservations.upload_id IS '所属上传会话';
COMMENT ON COLUMN quota_reservations.part_number IS '从零开始的分片序号';
COMMENT ON COLUMN quota_reservations.reserved_bytes IS '按实际片长预留的字节数';
COMMENT ON COLUMN quota_reservations.created_at IS '数据库时钟记录的申请时间';
COMMENT ON COLUMN quota_reservations.expires_at IS '确认截止时间，过期行等待清理';
CREATE INDEX quota_expiry ON quota_reservations(expires_at);

CREATE TABLE idempotency_records (
    tenant_id BIGINT NOT NULL,
    user_id BIGINT NOT NULL,
    operation TEXT NOT NULL CHECK (operation ~ '[^[:space:]]'),
    idempotency_key UUID NOT NULL,
    request_params JSONB NOT NULL CHECK (jsonb_typeof(request_params)='object'),
    response_status SMALLINT CHECK (response_status BETWEEN 100 AND 599),
    response_body JSONB CHECK (jsonb_typeof(response_body)='object'),
    created_at TIMESTAMPTZ NOT NULL DEFAULT CURRENT_TIMESTAMP,
    expires_at TIMESTAMPTZ NOT NULL DEFAULT CURRENT_TIMESTAMP + interval '24 hours',
    PRIMARY KEY (tenant_id,user_id,operation,idempotency_key),
    CHECK ((response_status IS NULL) = (response_body IS NULL)),
    CHECK (expires_at > created_at)
);
COMMENT ON TABLE idempotency_records IS '同事务内占位并保存稳定响应，未完成的请求回滚';
COMMENT ON COLUMN idempotency_records.tenant_id IS '请求所属企业';
COMMENT ON COLUMN idempotency_records.user_id IS '验签后的用户编号';
COMMENT ON COLUMN idempotency_records.operation IS '服务端按路由指定的业务操作';
COMMENT ON COLUMN idempotency_records.idempotency_key IS '客户端首次发送前生成的请求 UUID';
COMMENT ON COLUMN idempotency_records.request_params IS '规范化的业务字段，排除认证和追踪信息';
COMMENT ON COLUMN idempotency_records.response_status IS '首次完成时的 HTTP 状态码，占位时为空';
COMMENT ON COLUMN idempotency_records.response_body IS '稳定响应快照，不包含动态响应头';
COMMENT ON COLUMN idempotency_records.created_at IS '占位时间';
COMMENT ON COLUMN idempotency_records.expires_at IS '请求级重放窗口终点，过期仍受业务唯一性保护';
CREATE INDEX idempotency_expiry ON idempotency_records(expires_at);
COMMIT;
