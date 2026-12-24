-- JSONPath 数组下标从 0 开始，右端包含在内。仅将命中项传出数据库。
-- PostgreSQL 仍可能需要读取或解压整份 JSONB，不能将主库 I/O 视为常数。
SELECT p.item->>'object_id', p.item->>'size_bytes', p.item->>'sha256'
FROM upload_manifests m
CROSS JOIN LATERAL jsonb_path_query(m.parts, 'strict $[$first to $last]',
    jsonb_build_object('first',$3::int,'last',$4::int)) WITH ORDINALITY p(item,n)
WHERE m.tenant_id=$1 AND m.manifest_id=$2
ORDER BY p.n
