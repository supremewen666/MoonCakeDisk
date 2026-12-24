-- 4.3-01 固定版本续传。$1 租户、$2 文件、$3 已核验目录、$4 已发布版本 UUID。
-- 调用方已在同一短事务中锁定活跃租户、成员和目录，按当前 ACL 授权。
-- 版本主键只负责定位。必须复核文件归属和目录，避免拼接另一文件的合法 UUID。
-- files 和 upload_manifests 都用租户复合主键连接，结果至多一行。
-- 不读 current_version_id，不用 LIMIT 1 掩盖错误关联，不给不可变清单加排他锁。
SELECT v.version_id, m.file_size_bytes, m.manifest_id,
       jsonb_array_length(m.parts), m.parts->0->>'size_bytes'
FROM file_versions AS v
JOIN files AS f
  ON f.tenant_id = v.tenant_id AND f.file_id = v.file_id
JOIN upload_manifests AS m
  ON m.tenant_id = v.tenant_id AND m.manifest_id = v.manifest_id
WHERE v.tenant_id = $1 AND v.file_id = $2
  AND f.folder_id = $3 AND v.version_id = $4
