-- 同一语句固定当前版本和清单。空数组由 LEFT JOIN 保留一行，序号从 1 开始。
SELECT v.version_id,m.file_size_bytes,p.item->>'object_id',p.item->>'size_bytes',p.item->>'sha256'
FROM files f JOIN file_versions v ON v.tenant_id=f.tenant_id AND v.file_id=f.file_id
    AND v.version_id=f.current_version_id
JOIN upload_manifests m ON m.tenant_id=v.tenant_id AND m.manifest_id=v.manifest_id
LEFT JOIN LATERAL jsonb_array_elements(m.parts) WITH ORDINALITY p(item,n) ON true
WHERE f.tenant_id=$1 AND f.file_id=$2 AND f.folder_id=$3 ORDER BY p.n
