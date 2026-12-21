-- 从目标向上查，不扫描兄弟目录。UNION 去重可终止异常环，找不到根则关闭访问。
-- $1 操作者，$2 企业，$3 目标目录。每次连接均限定租户，防止利用错误父指针越界。
WITH RECURSIVE ancestors(id,parent_id) AS (
    SELECT id,parent_id FROM folders WHERE tenant_id=$2 AND id=$3
    UNION
    SELECT f.id,f.parent_id FROM folders f JOIN ancestors a ON f.id=a.parent_id
    WHERE f.tenant_id=$2
)
SELECT bool_or(a.parent_id IS NULL),
       coalesce(bool_or(p.permission='deny'),false),
       coalesce(bool_or(p.permission='read'),false)
FROM ancestors a LEFT JOIN folder_acl p
  ON p.tenant_id=$2 AND p.folder_id=a.id AND p.user_id=$1;
