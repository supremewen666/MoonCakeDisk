BEGIN;
ALTER TABLE upload_sessions
    ADD COLUMN verification_status TEXT NOT NULL DEFAULT 'not_requested',
    ADD COLUMN verification_revision BIGINT NOT NULL DEFAULT 0,
    ADD COLUMN expected_sha256 BYTEA,
    ADD COLUMN verification_error TEXT,
    ADD COLUMN retry_count INTEGER NOT NULL DEFAULT 0 CHECK (retry_count >= 0),
    ADD COLUMN next_retry_at TIMESTAMPTZ,
    ADD COLUMN verified_at TIMESTAMPTZ,
    ADD CONSTRAINT verification_round CHECK (
        (verification_status='not_requested' AND verification_revision=0
         AND retry_count=0 AND expected_sha256 IS NULL)
        OR (verification_status IN ('pending','verifying','failed','verified')
            AND verification_revision>0 AND expected_sha256 IS NOT NULL
            AND octet_length(expected_sha256)=32)),
    ADD CHECK ((verification_status='verified') = (verified_at IS NOT NULL)),
    ADD CHECK ((verification_status='failed') = (verification_error IS NOT NULL)),
    ADD CHECK (verification_error IS NULL OR verification_error ~ '[^[:space:]]'),
    ADD CHECK (next_retry_at IS NULL OR verification_status='pending');
COMMENT ON COLUMN upload_sessions.verification_status IS '独立于收片进度的校验状态，verified 仍未发布';
COMMENT ON COLUMN upload_sessions.verification_revision IS '客户端成功提交的轮次，自动重试沿用';
COMMENT ON COLUMN upload_sessions.expected_sha256 IS '客户端提供的整文件摘要，原始 32 字节';
COMMENT ON COLUMN upload_sessions.verification_error IS '仅失败态保存稳定错误码';
COMMENT ON COLUMN upload_sessions.retry_count IS '本轮已安排的自动重试次数';
COMMENT ON COLUMN upload_sessions.next_retry_at IS '退避结束时刻，空值允许立即领取';
COMMENT ON COLUMN upload_sessions.verified_at IS '与候选清单在同一事务写入的时间';
CREATE INDEX verification_ready ON upload_sessions(next_retry_at NULLS LAST,created_at)
    WHERE verification_status='pending';

CREATE TABLE upload_manifests (
    tenant_id BIGINT NOT NULL,
    manifest_id UUID NOT NULL DEFAULT gen_random_uuid(),
    upload_id UUID NOT NULL,
    verification_revision BIGINT NOT NULL CHECK (verification_revision>0),
    file_size_bytes BIGINT NOT NULL CHECK (file_size_bytes>=0),
    sha256 BYTEA NOT NULL CHECK (octet_length(sha256)=32),
    parts JSONB NOT NULL CHECK (jsonb_typeof(parts)='array'),
    PRIMARY KEY (tenant_id,manifest_id),
    UNIQUE (tenant_id,upload_id)
);
COMMENT ON TABLE upload_manifests IS '只追加的候选内容清单，生命周期独立于上传会话';
COMMENT ON COLUMN upload_manifests.tenant_id IS '限定清单的引用范围';
COMMENT ON COLUMN upload_manifests.manifest_id IS '正式版本可引用的内容标识';
COMMENT ON COLUMN upload_manifests.upload_id IS '来源会话，每个会话至多一份候选';
COMMENT ON COLUMN upload_manifests.verification_revision IS '通过验证的客户端轮次';
COMMENT ON COLUMN upload_manifests.file_size_bytes IS '核实过的完整长度';
COMMENT ON COLUMN upload_manifests.sha256 IS '核实过的整文件 SHA-256';
COMMENT ON COLUMN upload_manifests.parts IS '按逻辑序号排列的对象标识、长度与分片摘要，空文件为空数组';
COMMIT;
