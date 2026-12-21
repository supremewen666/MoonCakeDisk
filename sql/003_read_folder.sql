-- 1.4 读取目录。$1 来自登录凭证，$2 和 $3 来自 URL。
-- tenant_members(tenant_id, user_id, role, joined_at)
-- folders(id, tenant_id, name, parent_id)
SELECT f.id, f.name
FROM folders AS f
JOIN tenant_members AS m ON f.tenant_id = m.tenant_id
WHERE m.user_id = $1
  AND f.tenant_id = $2
  AND f.id = $3;
