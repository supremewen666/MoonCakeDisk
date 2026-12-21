-- 1.3 添加成员。调用方已确认企业和用户存在。
-- 参数依次是 $1 租户 ID、$2 用户 ID、$3 角色、$4 加入时间。

INSERT INTO tenant_members (tenant_id, user_id, role, joined_at)
VALUES ($1, $2, $3, $4)
ON CONFLICT (tenant_id, user_id) DO NOTHING;
