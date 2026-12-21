-- 3.1 创建参数即会话身份的一部分。租户内同 UUID 只能创建一次，保留失效行防止旧请求复活。
BEGIN;
CREATE TABLE upload_sessions (
    tenant_id BIGINT NOT NULL,
    upload_id UUID NOT NULL,
    user_id BIGINT NOT NULL,
    folder_id BIGINT NOT NULL,
    filename VARCHAR(255) NOT NULL CHECK (filename NOT IN ('.','..') AND btrim(filename)<>''
                                        AND filename !~ '[/[:cntrl:]]'),
    file_size_bytes BIGINT NOT NULL CHECK (file_size_bytes >= 0),
    part_size_bytes BIGINT NOT NULL CHECK (part_size_bytes BETWEEN 1 AND 5242880),
    created_at TIMESTAMPTZ NOT NULL DEFAULT clock_timestamp(),
    PRIMARY KEY (tenant_id,upload_id),
    CHECK (file_size_bytes <= part_size_bytes * 65536)
);
COMMENT ON TABLE upload_sessions IS '不可变的上传约定。目录删除或企业解散后会话失效，收齐和过期状态按分片推导';
COMMENT ON COLUMN upload_sessions.tenant_id IS '租户边界，参与所有会话和分片查询';
COMMENT ON COLUMN upload_sessions.upload_id IS '客户端首次请求前生成的 UUID，重试复用';
COMMENT ON COLUMN upload_sessions.user_id IS '从已验签身份取得的唯一上传者';
COMMENT ON COLUMN upload_sessions.folder_id IS '创建时授权的目录编号，失效后保留历史编号';
COMMENT ON COLUMN upload_sessions.filename IS '单段目标名称，禁止用作磁盘路径';
COMMENT ON COLUMN upload_sessions.file_size_bytes IS '预期总字节数，空文件有零片';
COMMENT ON COLUMN upload_sessions.part_size_bytes IS '标准分片字节数，只有末片允许更短';
COMMENT ON COLUMN upload_sessions.created_at IS '首次创建时刻，最长生存期从此计算';

CREATE TABLE upload_parts (
    tenant_id BIGINT NOT NULL,
    upload_id UUID NOT NULL,
    part_number INTEGER NOT NULL CHECK (part_number BETWEEN 0 AND 65535),
    size_bytes BIGINT NOT NULL CHECK (size_bytes BETWEEN 1 AND 5242880),
    sha256 BYTEA NOT NULL CHECK (octet_length(sha256)=32),
    object_id UUID NOT NULL UNIQUE,
    stored_at TIMESTAMPTZ NOT NULL DEFAULT clock_timestamp(),
    PRIMARY KEY (tenant_id,upload_id,part_number)
);
COMMENT ON TABLE upload_parts IS '一个逻辑片只有一个已确认的不可变对象，主键前缀支持会话进度查询';
COMMENT ON COLUMN upload_parts.tenant_id IS '与会话相同的租户';
COMMENT ON COLUMN upload_parts.upload_id IS '所属上传会话，应用事务校验关联';
COMMENT ON COLUMN upload_parts.part_number IS '从零开始的逻辑编号';
COMMENT ON COLUMN upload_parts.size_bytes IS '服务端验证过的实际字节数';
COMMENT ON COLUMN upload_parts.sha256 IS '服务端根据原始字节计算的二进制摘要';
COMMENT ON COLUMN upload_parts.object_id IS '服务端独占创建的物理对象标识';
COMMENT ON COLUMN upload_parts.stored_at IS '首次入库时间，重传不更新，最新值用于空闲期限';
-- 预检和提交都会读取最新有效进度。按时间倒序定位首条，避免每次 PUT 扫描整个会话。
CREATE INDEX upload_last_progress ON upload_parts(tenant_id,upload_id,stored_at DESC);
COMMIT;
