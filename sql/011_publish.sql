-- 先部署迁移，再切换 API。沿用项目的应用层引用协议，所有查询同时限定租户。
BEGIN;
CREATE TABLE files (
    tenant_id BIGINT NOT NULL,
    file_id BIGINT GENERATED ALWAYS AS IDENTITY,
    folder_id BIGINT NOT NULL,
    filename VARCHAR(255) COLLATE "C" NOT NULL
        CHECK (filename NOT IN ('.','..') AND btrim(filename)<>'' AND filename !~ '[/[:cntrl:]]'),
    current_version_id UUID NOT NULL,
    PRIMARY KEY (tenant_id,file_id),
    UNIQUE (tenant_id,folder_id,filename)
);
COMMENT ON TABLE files IS '文件身份和当前指针。重命名或移动保留文件身份';
COMMENT ON COLUMN files.tenant_id IS '文件所属企业';
COMMENT ON COLUMN files.file_id IS '稳定文件编号，不能由路径或版本序号替代';
COMMENT ON COLUMN files.folder_id IS '当前目录，发布前按此目录复核权限';
COMMENT ON COLUMN files.filename IS '当前目录下大小写敏感的单段名称';
COMMENT ON COLUMN files.current_version_id IS '与不可变版本在同一事务提交的当前指针';

CREATE TABLE file_versions (
    tenant_id BIGINT NOT NULL,
    file_id BIGINT NOT NULL,
    version_id UUID PRIMARY KEY,
    version_number BIGINT NOT NULL CHECK (version_number>0),
    manifest_id UUID NOT NULL,
    created_by BIGINT NOT NULL,
    created_at TIMESTAMPTZ NOT NULL DEFAULT clock_timestamp(),
    UNIQUE (tenant_id,file_id,version_number)
);
COMMENT ON TABLE file_versions IS '仅追加版本，按版本 UUID 查找文件时仍须限定租户';
COMMENT ON COLUMN file_versions.tenant_id IS '与文件和清单所属企业一致';
COMMENT ON COLUMN file_versions.file_id IS '所属文件的稳定编号';
COMMENT ON COLUMN file_versions.version_id IS '全局版本 UUID，作为更新的基准身份';
COMMENT ON COLUMN file_versions.version_number IS '单个文件内从 1 开始的展示序号';
COMMENT ON COLUMN file_versions.manifest_id IS '已通过完整性校验的不可变清单';
COMMENT ON COLUMN file_versions.created_by IS '来自验签身份的发布者';
COMMENT ON COLUMN file_versions.created_at IS '版本记录写入时刻，可见性以事务提交为准';

ALTER TABLE upload_sessions
    ADD COLUMN publish_status TEXT NOT NULL DEFAULT 'unpublished',
    ADD COLUMN base_version_id UUID,
    ADD COLUMN published_version_id UUID,
    ADD COLUMN published_at TIMESTAMPTZ,
    ADD CONSTRAINT publication_result CHECK (
        (publish_status='unpublished' AND base_version_id IS NULL
         AND published_version_id IS NULL AND published_at IS NULL)
        OR (publish_status='published' AND verification_status='verified'
            AND published_version_id IS NOT NULL AND published_at IS NOT NULL
            AND published_version_id IS DISTINCT FROM base_version_id));
COMMENT ON COLUMN upload_sessions.publish_status IS '与校验状态正交，只有成功提交后进入 published';
COMMENT ON COLUMN upload_sessions.base_version_id IS '首次成功时的请求参数，创建文件为 NULL';
COMMENT ON COLUMN upload_sessions.published_version_id IS '同参重放应返回的原始版本';
COMMENT ON COLUMN upload_sessions.published_at IS '首次发布写入时间，重试不刷新';
COMMIT;
