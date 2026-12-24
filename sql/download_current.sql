-- 鉴权后固定最新版本。只取清单标识与布局，绝不通过上传会话推断当前版本。
-- 非空文件首片长度即有效步长，只有一片时步长取它自身的实际长度。
SELECT v.version_id, m.file_size_bytes, m.manifest_id,
       jsonb_array_length(m.parts), m.parts->0->>'size_bytes'
FROM files f JOIN file_versions v ON v.tenant_id=f.tenant_id AND v.file_id=f.file_id
    AND v.version_id=f.current_version_id
JOIN upload_manifests m ON m.tenant_id=v.tenant_id AND m.manifest_id=v.manifest_id
WHERE f.tenant_id=$1 AND f.file_id=$2 AND f.folder_id=$3
