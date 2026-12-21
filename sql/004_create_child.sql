-- 1.5 创建子目录。此练习允许租户成员创建目录。
-- $1 用户 ID，$2 租户 ID，$3 父目录 ID，$4 新目录 ID，$5 新目录名。
INSERT INTO folders (id, tenant_id, name, parent_id)
SELECT $4, f.tenant_id, $5, f.id
FROM folders AS f
JOIN tenant_members AS m ON f.tenant_id = m.tenant_id
WHERE m.user_id = $1
  AND f.tenant_id = $2
  AND f.id = $3;
