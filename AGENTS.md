# MoonCakeDisk 协作规则

## Issue、提交与 PR

- 发现可复核的缺陷或 SPEC 与实现不一致时，先搜索已有 Issue，包括已关闭记录。复用对应 Issue 并补充新证据。没有对应记录时提交 Issue，标题用 `[Bug] 简述问题`，正文记录期望、实际、最小复现和相关条款或证据。
- PR 标题用 `[类型][范围] 简述变更`。正文链接 Issue 和 Gap，列出提交及提交信息、diff 链接或关键片段、行为变化和验证结果。提交信息概括该提交实际完成的变更。
- 本文件定义全局角色和权限。任务级 `INTENT` 只记录本任务的角色分配，沿用这里的权限。
  - 文件系统核对者只读检查 SuperBlock、任务入口和引用。
  - 证据核对者只读检查代码、事件和验收证据。
  - 实现者先读契约和白名单，再按允许范围修改。
  - 评审者交付独立评审意见，源码修订由实现者提交。
  - 项目所有者审批规则变更。
- Git committer 记录实际提交身份，使用项目所有者授权的身份并核对归属。纯只读核对在当前任务中报告发现。获授权单独提交检查记录时，使用对应的记录范围和提交身份。PR 使用获授权的发布账号，并披露实质性 AI 协助。
- 提交格式参考 [SGLang 贡献流程](https://github.com/sgl-project/sglang/blob/main/README.md#development-and-contributing) 和 [vLLM 贡献指南](https://docs.vllm.ai/en/stable/contributing/index.html)。
