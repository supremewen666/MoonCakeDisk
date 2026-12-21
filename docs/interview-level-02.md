# MoonCakeDisk 面试手册 · 从一条 HTTP 请求到 C++ 对象生命周期

**教学注释规范**　无论是 CodeCrafters 式题目、起始骨架、TODO、验收测试，还是助手代写的 C++、SQL 和脚本，都要提供详细的中文注释。

- **出题时**　说明目标、输入输出、边界条件、失败示例与验收标准。TODO 写清要维护的约束，分两级给提示，保留学习者要实现的部分。
- **代写时**　把中文注释放在关键代码旁，说明选择理由、数据来源、所有权、生命周期和失败路径。涉及并发、权限或事务时，标清线程、信任和提交边界。
- **验收时**　说明每组测试要排除什么错误，以及断言如何证明结果。参见 [2.1g 带注释示例](#stage-21g)。

**复习范围**　第 1 关及 2.1–2.5 已通过。当前实现包括 RS256 验签、Drogon 路由与真实 PostgreSQL 回滚测试。目录并发已用双连接验证，多实例尚待验证。10 万混合 QPS 是目标，以下容量计算是估算。

**一分钟项目回答**　我用 C++23 做多租户网盘。入口先从 Authorization 字段中借用凭证字符。验证器用可信密钥验证 JWT 并取得用户身份。租户和目录由请求路径指定，第 1 关 SQL 已把成员关系和目录归属放进同一次查询。同步操作可以借用请求数据，跨异步边界要明确由谁持有数据。我用两个独立 PostgreSQL 连接验证并发创建和删除，确保每个已提交的子目录在同租户都有父目录。

**按题复习**　[HTTP 与租户](#http) · [JWT 与安全](#jwt) · [架构与错误](#design) · [C 到 C++23](#cpp) · [虚函数与虚析构](#virtual) · [移动和闭包](#move) · [智能指针](#ptr) · [存储与事务](#storage) · [Reactor 与协程](#reactor) · [事务与故障](#transaction) · [目录并发](#locks) · [架构与 SQL](#sql-guide) · [自测与出处](#review)

<a id="http"></a>
## 1. 怎么从 HTTP 请求确定谁能做什么？

**面试短答**　用户身份来自认证结果，目标资源来自路径，动作来自方法，业务参数来自请求体。服务端用当前权限决定是否执行。客户端与服务器是通信角色，单机是部署方式。Drogon 接收浏览器请求时是服务器，查询 PostgreSQL 时又是客户端。

```http
POST /api/v1/tenants/100/folders/20/children HTTP/1.1
Host: api.mooncakedisk.com
Authorization: Bearer <access_token>
Content-Type: application/json

{"name":"年度报表"}
```

请求行给出方法、请求目标和协议版本。请求头携带凭证与元信息。空行后是请求体。完整 URL 还包含协议、主机和可选端口。路径定位资源，查询串如 `?limit=50&sort=name` 选择范围与顺序。JSON 用双引号包围键名，冒号分隔键和值。GET 可以有响应体，本项目约定 GET 的筛选条件放在查询串。

```mermaid
flowchart LR
    H["Authorization"] --> V["提取凭证并验证 JWT"] --> U["操作者 42"]
    P["URL 路径"] --> T["租户 100 · 父目录 20"]
    B["JSON 请求体"] --> N["名称 年度报表"]
    U --> S["创建目录用例"]
    T --> S
    N --> S
    S --> M{"成员关系和父目录归属均匹配？"}
    M -->|是| I["插入一行"]
    M -->|否| Z["零写入"]
```

### 为什么用户 ID 可以出现在成员管理 URL 中？

`DELETE /tenants/100/members/43` 中 43 表示删除对象。当前操作者仍可能是 42。服务端须检查 42 在租户 100 内的管理权限。信任客户端自报的操作者 ID 可能导致冒用身份。访问其他同级用户资源属于水平越权，获得管理员能力属于垂直越权。跨租户访问还必须查目标对象所属企业。随机 ID 只能增加猜测难度。[OWASP 对象级授权](https://owasp.org/API-Security/editions/2023/en/0xa1-broken-object-level-authorization/)

```mermaid
flowchart LR
    U["用户 42"] --> A["租户 100 · admin"]
    U --> B["租户 200 · member"]
    U --> C["租户 300 · member"]
    V["用户 88"] --> D["租户 400 · admin"]
```

### RESTful API 如何设计？

资源使用名词，HTTP 方法表达语义，JSON 是资源的一种表示。REST 的无状态约束要求每个请求带齐理解它所需的信息，服务端仍然保存资源状态。以下是讨论草案，统一前缀为 `/api/v1`。

| 方法与路径 | 用途 | 成功响应示例 |
|---|---|---|
| GET /me | 返回当前主体 | 200，`{"user_id":42}` |
| POST /tenants | 创建企业和首位管理员 | 201 |
| GET /tenants/{tenant_id}/members | 列出成员 | 200 |
| POST /tenants/{tenant_id}/members | 添加成员 | 201，重复添加按契约处理 |
| DELETE /tenants/{tenant_id}/members/{user_id} | 移除指定成员 | 204 |
| GET /tenants/{tenant_id}/folders/{folder_id} | 读取目录 | 200 |
| POST /tenants/{tenant_id}/folders/{parent_id}/children | 创建子目录 | 201 |
| PATCH /tenants/{tenant_id}/folders/{folder_id} | 局部改名 | 200 或 204 |
| DELETE /tenants/{tenant_id}/folders/{folder_id} | 删除空目录 | 204 |

**追问：DELETE 第一次 204、第二次 404 还幂等吗？** 可以。幂等看重复请求的预期效果，最终目录都不存在。GET 具有安全和幂等语义。PUT 对指定资源进行整体替换或创建，具有幂等语义。POST 和 PATCH 要看具体契约。设置名称通常可重复，追加一项则可能重复写入。POST 提交后响应丢失时先查结果，或用幂等键在事务内去重，避免无条件重放。[HTTP 语义](https://www.rfc-editor.org/rfc/rfc9110.html#section-9.2.2) · [API 设计指南](https://learn.microsoft.com/en-us/azure/architecture/best-practices/api-design)

<a id="stage-21g"></a>

### 2.1g · GET /api/v1/me 如何认出当前用户？

**设计目标**　让客户端确认这次请求通过认证的身份。访问同一路径，用户 42 看到自己的 ID，用户 91 看到自己的 ID。GET 只读，无需请求体、租户 ID 或 URL 中的用户编号。

```http
GET /api/v1/me HTTP/1.1
Authorization: Bearer <访问令牌>
```

| 步骤 | 当前请求的数据 | 关键约束 |
|---|---|---|
| 2.1a 提取 | Authorization 字段 → 凭证视图 | 视图借用请求头，只在本次同步验证中读取 |
| 2.1d 验证 | 签名、签发者、受众、时间和 sub → AuthIdentity | 验证通过后才能把字符串 "42" 转为整数 42 交给下游 |
| 2.1f 放行 | result 内的身份 → request 的 attributes | 复制身份，避免把指向局部对象的指针留给下游 |
| 2.1g 响应 | attributes 中的身份 → JSON | 仅回传整数 user_id，设置 Cache-Control 为 no-store |

**第一处关键代码**　过滤器让本次请求携带身份。下面保留了源码中的成功分支，省略了验证及失败分支。

```cpp
// result 是局部 variant。当前保存错误时，get_if 返回空指针。
if (const auto* id = std::get_if<AuthIdentity>(&result)) {
    // *id 是身份值，把它复制进当前请求。两个请求不会共享一个当前用户变量。
    request->attributes()->insert("identity", *id);
    // 继续执行匹配的路由。return 阻止控制流落入后面的拒绝分支。
    return next();
}
```

**第二处关键代码**　路由只消费过滤器已经核验的身份。下面拆开源码中的链式调用以便阅读。

```cpp
// registerHandler 在启动时绑定路由，Lambda 在请求到达并通过过滤器后运行。
app().registerHandler("/api/v1/me", [](const HttpRequestPtr& request, Reply&& reply) {
    // 与上游约定相同的键和类型。这里的 attributes 是服务器内部的请求上下文。
    const auto& identity = request->attributes()->get<AuthIdentity>("identity");
    Json::Value body;
    // 数据库 BIGINT 对应 64 位整数。响应只暴露身份编号，不回传令牌。
    body["user_id"] = Json::Int64(identity.user_id);
    // 每个请求只调用一次回复回调，公共 response 函数还会禁止缓存。
    reply(response(k200OK, body));
}, {Get, AuthFilter::classTypeName()}); // 同时约束 HTTP 方法并挂载认证过滤器。
```

**验收怎么读？** 同一个地址先后携带两个有效令牌，预期分别得到 200 和 `{"user_id":42}`、200 和 `{"user_id":91}`。另有七组拒绝测试覆盖缺少凭证、错误方案、损坏令牌、错误签名、过期、错误受众和非法用户 ID，统一返回 401、`WWW-Authenticate: Bearer` 和 `{"error":"unauthorized"}`。验签组件抛出系统错误时另走 503 分支，这七组测试没有注入该故障。

**面试追问**　用户 42 被移出企业 100 后，为什么 /me 仍可成功？这个接口只回显已验证的身份，不查询实时账号状态或企业成员关系。访问企业资源时还要单独授权。当前没有额外业务规则，因此路由可以直接返回身份。将来要显示昵称、封禁状态等实时数据时，再引入资料查询用例。

[阅读过滤器和路由](../src/main.cpp) · [阅读黑盒验收](../tools/course/check_http.py) · 复验命令 `./check 2.1g`。

<a id="jwt"></a>
## 2. JWT 怎么签发、验证、撤销？

**面试短答**　Bearer 表示持有凭证即可使用的认证方案，JWT 是一种声明格式。随机会话令牌也能用 Bearer 携带。签名 JWT 常见三个以点分隔的部分，Header 描述算法和密钥标识，Payload 承载声明，Signature 用来校验完整性和来源。前两段是 Base64URL 编码，持有者可以读出内容。通过 HTTPS 传输，日志中避免记录凭证。[JavaGuide 原文](https://github.com/Snailclimb/JavaGuide/blob/main/docs/system-design/security/jwt-intro.md) · [RFC 7519](https://www.rfc-editor.org/rfc/rfc7519.html)

```mermaid
flowchart TD
    I["认证服务 · 私钥"] -->|签发完整 JWT| B["客户端"]
    B -->|Bearer| G["网关"]
    G --> A["API A"]
    G --> C["API B"]
    I -->|发布公钥集合| K["各实例缓存并轮换"]
    K --> A
    K --> C
    A --> P[("PostgreSQL 租户权限")]
    C --> P
```

**HS256 和 RS256 怎么选？** HS256 利用共享密钥计算消息认证码，每个持密钥的验证方也有签发能力。RS256 使用私钥签名、公钥验证，适合隔离签发权限，需要管理公钥分发和轮换。算法由服务端限定。通过可信签发方发布的密钥集合和 `kid` 选钥，正常轮换时保留重叠期。缓存可减少逐请求联网，缓存可用时密钥服务短时离线仍可能验签成功。[JWT 安全实践](https://www.rfc-editor.org/rfc/rfc8725.html) · [Google IAP 工程示例](https://docs.cloud.google.com/iap/docs/signed-headers-howto)

| 声明 | 验证器应回答的问题 |
|---|---|
| iss | 是否由预期签发方签发，密钥是否属于它？ |
| aud | 目标服务是否包含网盘？同一机构发给报销系统的令牌也可能有合法签名 |
| exp / nbf / iat | 是否已到期、是否已生效、何时签发？iat 本身不决定有效期 |
| sub | 在可信签发方下，主体能否按项目契约映射为合法用户 ID？ |
| jti | 若启用单令牌撤销，能否在签发方范围内标识令牌？ |

### 为什么本地验签还要查数据库？

9:00 小王获得有效至 9:30 的 JWT，9:10 被降级，9:15 尝试加成员。跨租户 JWT 只携带主体，应用查到当前角色为普通成员，返回 403。若完全相信旧令牌中的管理员角色，权限可能持续到 9:30。改为移出企业后创建目录，成员关联匹配零行。只返回已验证主体的 `GET /me` 在公钥可用、无在线撤销检查时可以不查 PostgreSQL 和 Redis。

| 选择 | 收益 | 要承担的成本 |
|---|---|---|
| 跨租户 JWT，按请求检查成员 | 切换企业只改目标路径，复用已有授权查询 | 权限数据源可用性与一致性 |
| 租户级 JWT | 限制单枚令牌的使用范围 | 切换企业可能换令牌，角色快照有过期窗口 |
| 随机 Session ID | 服务端可删除会话，立即拒绝后续会话查询 | 多副本需共享会话或设计路由与故障恢复 |
| 短期 access token + 长期 refresh token | 缩短访问令牌暴露窗口，减少重复登录 | 刷新凭证需保护、撤销、轮换及重放检测 |
| Redis 有效名单 / 撤销名单 | 前者查到才接受，后者查到即拒绝 | 每次认证引入状态查询，需明确故障策略 |

修改 Redis TTL 只影响该条记录，无法改写客户端 JWT 的签名字段。撤销记录至少保存到原令牌失效。退出时撤销刷新授权可阻止继续换证，已有令牌仍需单独处理。30 分钟是讨论中的最长窗口示例。OAuth 公共客户端可采用刷新令牌轮换或发送者约束。[JavaGuide 工程取舍](https://github.com/Snailclimb/JavaGuide/blob/main/docs/system-design/security/advantages-and-disadvantages-of-jwt.md) · [RFC 9700](https://www.rfc-editor.org/rfc/rfc9700.html#section-4.14)

```mermaid
sequenceDiagram
    participant B as 浏览器
    participant S as 企业身份中心
    participant D as 网盘
    participant E as 报销系统
    B->>S: 首次登录，建立中央会话
    S-->>B: 经已登记回调返回短期授权码
    B->>D: 网盘回调
    D->>S: 后端交换并验证身份结果
    D-->>B: 建立网盘会话
    B->>E: 打开报销系统
    E-->>B: 重定向到身份中心
    B->>S: 已有中央会话
    S-->>B: 返回报销系统专用授权码
```

SSO 让多个应用复用一次身份认证。各站点可维护自身 Session，服务间也可使用 JWT。退出时要考虑中央会话、各应用会话和刷新授权。[JavaGuide 单点登录](https://javaguide.cn/system-design/security/sso-intro.html)

**CSRF 和 XSS 怎么区分？** CSRF 诱导浏览器自动携带已有凭证执行非预期操作。目录 API 显式携带 Authorization，跨域仅放行可信来源。若刷新接口依赖自动发送的 Cookie，采用 POST、校验会话绑定的 CSRF token 和请求来源，配置 Secure、HttpOnly 与合适的 SameSite。HttpOnly 限制脚本直接读取 Cookie。XSS 让恶意脚本在站点上下文运行，可读取 Web Storage 或代表用户发请求。通过上下文输出编码、安全渲染和 CSP 降低风险。令牌放内存减少持久暴露，仍需防 XSS。[OWASP CSRF](https://cheatsheetseries.owasp.org/cheatsheets/Cross-Site_Request_Forgery_Prevention_Cheat_Sheet.html) · [OWASP XSS](https://cheatsheetseries.owasp.org/cheatsheets/Cross_Site_Scripting_Prevention_Cheat_Sheet.html)

<a id="design"></a>
## 3. Filter、Controller、Service 与领域规则怎么分？

```mermaid
flowchart TD
    H["HTTP 请求"] --> R{"公开路由？"}
    R -->|是| L["健康检查"]
    R -->|否| F["AuthFilter 提取 Bearer"]
    F --> V{"TokenVerifier 验证"}
    V -->|凭证无效| E["401"]
    V -->|必要密钥暂不可用| X["503"]
    V -->|身份可信| C["Controller 解析业务参数"]
    C --> U["应用服务协调事务和权限"]
    U --> D["领域规则 · 非空禁止删除"]
    U --> P["仓储端口"]
    P --> A["PostgreSQL 适配器"]
    U --> O["业务结果交回 Controller 映射 HTTP"]
```

**面试短答**　Filter 统一认证，Controller 适配 HTTP，应用服务编排用例，领域模型表达业务规则，基础设施适配器执行参数化 SQL。后台任务也能复用同一用例。认证通过后传可信用户 ID，减少原始凭证流转。公开的健康检查按路由配置放行。

```mermaid
flowchart LR
    H["Drogon Controller"] --> U
    Q["后台任务 / CLI"] --> U
    subgraph Core["应用核心"]
        U["目录用例"] --> D["领域规则"]
        U --> P["FolderRepository"]
        V["TokenVerifier"]
    end
    F["AuthFilter"] --> V
    J["JWT 库适配器"] -.实现.-> V
    T["测试验证器"] -.实现.-> V
    S["PostgreSQL 适配器"] -.实现.-> P
    M["内存测试适配器"] -.实现.-> P
```

上图虚线表示实现关系。运行时用例通过端口调用适配器。依赖倒置让核心定义需要的能力，外围实现它。六边形架构强调内外边界，DDD 关注业务语言、模型和一致性边界。实体如 Folder 有身份，值对象如 FolderName 按值判等，聚合界定共同维护的约束。整棵企业目录树是否需要作为单一聚合，取决于事务范围与并发代价。

**何时抽象？** JWT 库有密钥、时钟和外部错误等依赖，验证端口便于替换与测试。Bearer 提取是确定性字符串函数，可直接测试。每个小函数都加接口和工厂会增加阅读与修改成本。单一职责关注修改原因，Unix 的“小工具做好一件事”可帮助理解。

### 为什么 AuthResult 需要比 bool 更多的信息？

| 表示 | 能表达什么 | 局限 |
|---|---|---|
| bool | 成败 | 无身份、无原因 |
| 整数加 -1 | 身份或约定的失败值 | 容易混用业务值与错误 |
| optional | 一个值或缺失 | 适合 2.1a，无法细分多种失败 |
| 两个 optional | 身份和错误各自可空 | 同时为空或同时有值都需要额外约束 |
| C++17 variant | 用不同候选类型表达成功或失败 | 调用方要处理分支，设计时考虑异常导致的无值状态 |
| C++23 expected | 值或错误的专用接口 | 2.2 用于创建结果，2.1b 保留 variant |

```mermaid
flowchart LR
    R["AuthResult"] --> I["AuthIdentity · user_id"]
    R --> E["AuthError · 内部类别"]
    E --> H["Filter 映射稳定的 HTTP 错误"]
    E --> L["日志记录请求 ID、类别、耗时"]
```

| 触发条件 | HTTP 草案 | 处理 |
|---|---|---|
| 请求结构错误或重复传递凭证 | 400 | 修正请求 |
| 无凭证、JWT 格式错误、过期、未生效、签名错误、算法或声明不合要求 | 401 | 返回 WWW-Authenticate 挑战，客户端按场景换证 |
| 普通成员执行管理员操作 | 403 | 拒绝操作 |
| 目录缺失、越界或对用户不可见 | 404 | 统一资源可见性 |
| 非空目录冲突 / 请求限流 | 409 / 429 | 解决冲突 / 退避 |
| 内部异常 / 必需依赖暂时不可用 | 500 / 503 | 给客户端简要类别与请求 ID，内部记录诊断信息 |

无凭证时挑战可用 `WWW-Authenticate: Bearer`。对无效令牌可用 `Bearer error="invalid_token"`。内部错误码独立于 HTTP，多个内部类别可映射成一个状态码。权限查询超时表示结果未知，停止放行。三次超时仍然无法证明用户非成员。额外三次重试在全部失败时会把 10 万次逻辑请求放大到 40 万次尝试，需设置总超时和退避预算。[Bearer 规范](https://www.rfc-editor.org/rfc/rfc6750.html#section-3.1) · [HTTP 状态码](https://www.rfc-editor.org/rfc/rfc9110.html#section-15)

<a id="cpp"></a>
## 4. 从 C 到现代 C++，资源管理发生了什么变化？

**面试短答**　C 常用指针加长度传递缓冲区，调用方按契约安排释放。C++ 可让对象表达资源归属，构造时建立约束，析构时自动清理。RAII 全称 Resource Acquisition Is Initialization。正常返回、提前返回和异常展开时，已构造的自动对象都能执行析构。容器、文件、锁和事务守卫都可用这一思想。

| 版本 | 本次对话涉及的特性 | 工程用途 |
|---|---|---|
| C / 传统 C++ | 指针、数组、结构体，C++ 已有引用、类、析构、RAII、vector、string | 分清地址、对象、所有权和作用域 |
| C++11 | auto 类型推导、右值引用、移动语义、Lambda、unique_ptr、shared_ptr、weak_ptr、enum class、nullptr、线程与互斥量 | 通过类型表达资源与并发约束 |
| C++14 | Lambda 初始化捕获、make_unique | 将缓冲区移动进任务 |
| C++17 | string_view、optional、variant、部分纯右值场景保证直接构造 | 借用、可空结果、互斥结果、减少临时对象 |
| C++20 | span、string_view::starts_with、协程语言支持 | 连续字节视图、前缀检查、异步控制流 |
| C++23 | expected | 表达值或错误。项目编译基线 |

**追问：局部变量都在栈上吗？** 自动存储期描述对象何时存活，编译器可以用寄存器或消除对象。典型局部 vector 对象管理动态数组。栈与堆的增长方向取决于平台，地址高低无法说明所有权。C 的 malloc/free、C++ 的 new/delete 和 new[]/delete[] 各自配对，常规业务代码优先用容器和资源管理对象。

```mermaid
flowchart LR
    P["指针 p · 自身地址 &p"] -->|"p 保存地址"| A["整数 a · 地址 &a"]
    Q["q = p · 复制地址"] --> A
    A -->|"b = *p · 复制值"| B["独立整数 b"]
    U["unique_ptr 对象"] -->|"get()"| V["vector 对象 · size / capacity"]
    V -->|"data()"| D["连续元素数组"]
```

`int& r = a` 给 a 起别名。给 r 赋值会修改 a。空指针表示没有目标，悬空指针或引用曾经指向的对象已失效。检查非空无法证明仍可解引用。读取已失效的字符可能触发未定义行为，偶然输出正确也不能证明安全。

### string、string_view、span 如何选择？

| 操作 | 所有权与代价 |
|---|---|
| `std::string b = a;`，a 是 string | 复制构造独立字符序列，O(n)。短字符串可能使用对象内部存储 |
| `std::string_view v = a;` | 隐式借用，通常保存起始指针和长度，O(1) |
| `std::string c(v);` | 显式构造、复制字符，O(n)。直接写 `std::string c = v;` 无法使用该 explicit 构造函数 |
| `v.substr(pos, count)` | 产生子视图，O(1)。视图尾端未必有空字符 |
| `a.substr(pos, count)` | a 是 string 时返回拥有字符的 string，按截取长度复制 |
| `std::span<const char>` | 借用一段连续元素，适合二进制分片，同样依赖底层存储寿命 |

SSO 在 C++ 字符串语境指 Small String Optimization，短字符串可能直接存入对象，阈值由实现决定。身份系统中的 SSO 则指 Single Sign-On。COW 是 Copy-On-Write，写入时才分离副本。shared_ptr 自身没有写时复制行为。

```mermaid
flowchart TD
    S["string header"] --> A["Bearer abc.def.ghi"]
    H["string_view header"] -.借用整段.-> A
    T["token = header.substr(7)"] -.从第 7 个下标借用.-> A
    T -->|"显式构造 string"| C["独立字符 abc.def.ghi"]
```

**项目题：2.1a 如何解析？** 输入仅含 Authorization 的字段值。用 `find(' ')` 找首个普通空格，缺失时返回 `npos`。检查方案长度和 ASCII 大小写，`find_first_not_of(' ', pos)` 跳过连续空格，`substr` 借用后缀，`find_first_of(" \t\r\n\f\v")` 拒绝任一空白。分隔符只接受普通空格。允许 `bEaReR   another-token`。查找完整子串用 find，查找集合中的任意字符用 find_first_of。整个解析最坏 O(n)，额外空间 O(1)。optional 有值只说明切片满足格式契约。[实现](../src/bearer_token.hpp) · [11 个例子](../tools/course/check_bearer.cpp)

<a id="virtual"></a>
### 面试专题 · 虚函数、对象切片与虚析构

**面试题一　为什么同一个 speak() 会输出不同结果？**

静态类型决定编译器能看到哪些成员。通过基类引用或指针调用虚函数时，实际对象的动态类型决定最终调用哪个重写版本。下面的示例使用可实例化的 Animal，便于观察复制时发生的切片。

```cpp
#include <iostream>

struct Animal {
    virtual ~Animal() = default;
    virtual void speak() const { std::cout << "Animal "; }
};

struct Dog : Animal {
    int tail_length = 20;
    void speak() const override { std::cout << "Dog "; }
};

int main() {
    Dog dog;
    Animal& a = dog;
    Animal* b = &dog;
    Animal c = dog;
    Dog d = dog;

    a.speak();
    b->speak();
    c.speak();
    d.speak();
}
```

| 表达式 | 谁在接收调用 | 输出 |
|---|---|---|
| a.speak() | a 绑定到 dog 中的基类子对象，完整对象仍是 Dog | Dog |
| b->speak() | b 指向同一个 dog 的基类部分 | Dog |
| c.speak() | 新建的 Animal 对象 c | Animal |
| d.speak() | 独立复制出的 Dog 对象 d | Dog |

**为什么 c 只复制基类部分？** 声明里的 Animal 决定了目标对象的类型和空间。初始化时调用 Animal 的复制构造函数，参数绑定到 dog 的 Animal 子对象，目标中没有 tail_length 的位置。原 dog 完整保留。这叫对象切片。去掉基类 speak 的 virtual 和派生类的 override 再运行，四次输出依次是 Animal、Animal、Animal、Dog。此时前两次调用按静态类型绑定。

**面试题二　虚表指针什么时候传进去？**

调用者只写显式参数。普通非静态成员函数通过隐式对象参数访问当前对象，函数体中可以用 this。在常见的单继承实现中，构造代码负责设置对象的虚表指针。下面以已经构造完成的 Dog 为例。

```mermaid
flowchart LR
    A["Animal& a"] --> D["dog 对象中的基类部分"]
    B["Animal* b"] --> D
    D -->|"读取 vptr"| T["Dog 虚表"]
    T -->|"speak 对应槽位"| F["Dog::speak · this 指向接收对象"]
    C["切片后的独立 Animal c"] --> V["Animal 虚表"]
    V --> G["Animal::speak"]
```

- **100 个 Dog 有几张表？** 在图示的简单模型里，通常有 100 个对象内的 vptr，指向一张共享的 Dog 虚表。多继承可能涉及多张表、多个指针以及 this 地址调整。C++ 规定调用语义，具体布局取决于 ABI。
- **虚调用必然更慢吗？** 动态分派可能增加间接调用并影响内联。若编译器能推断实际类型，就可能直接调用目标实现。
- **构造和析构期间调用虚函数会怎样？** 在基类构造或析构函数中对当前对象进行虚调用，分派限于当前构造或析构阶段的类。避免在这里依赖派生类重写。

[虚函数规则](https://eel.is/c++draft/class.virtual) · [构造和析构期间的行为](https://eel.is/c++draft/class.cdtor) · [Itanium C++ ABI 虚表布局](https://itanium-cxx-abi.github.io/cxx-abi/abi.html#vtable)

**面试题三　有了 unique_ptr，为什么还要给基类写虚析构？**

设 `std::unique_ptr<TokenVerifier>` 使用默认删除器，持有一个派生验证器。智能指针负责决定何时触发删除，默认删除器通过基类指针执行 delete。此处若基类析构非虚，删除派生对象会产生未定义行为。不能根据一次运行恰好打印了哪几行来推断安全性。

```mermaid
flowchart TD
    U["unique_ptr 释放所持对象"] --> D["默认删除器通过 TokenVerifier 指针执行 delete"]
    D --> V["虚析构分派到派生类"]
    V --> M["执行派生析构函数体，逆序销毁成员"]
    M --> B["执行基类析构并销毁其成员"]
    B --> F["释放对象存储"]
```

若接口允许调用方经基类指针删除对象，常用 public 虚析构。若设计禁止这种删除，可考虑 protected 非虚析构。仅借用验证器的 Filter 不负责释放对象，调用方必须保证它活得足够久。[删除表达式规则](https://eel.is/c++draft/expr.delete) · [C++ Core Guidelines C.35](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines#Rc-dtor-virtual)

**回到 2.1b　逐行读懂接口**

| 写法 | 在 MoonCakeDisk 中的作用 |
|---|---|
| `virtual ~TokenVerifier() = default;` | 基类支持多态删除，编译器生成析构实现 |
| `verify(std::string_view token) const = 0` | 配合 virtual 声明纯虚函数，TokenVerifier 成为抽象类。末尾 const 限制通过 this 修改普通成员 |
| `override` | 编译期核对是否真的重写了虚函数。漏写末尾 const 会被发现 |
| `[[nodiscard]]` | 提醒调用方检查认证结果 |
| `const TokenVerifier&` | 同步借用具体验证器。测试可传 FakeTokenVerifier，生产适配器接入后可复用调用逻辑 |

五类错误覆盖格式损坏、签名错误、过期、主体缺失和主体无效。当前只验证了抽象接口及模拟调用。真实 JWT 的验证策略仍需单独验收。[项目接口](../src/token_verifier.hpp) · [模拟调用](../tools/course/check_token_verifier.cpp)

<a id="move"></a>
## 5. 移动后原来的视图还能读吗？

```cpp
std::string a = "MoonCake";
std::string_view b = a;
std::string c(b);
std::string d = std::move(a);
```

**面试短答**　b 借用，c 复制，d 移动构造。c、d 各有独立的 MoonCake。a 仍可析构、重新赋值，值处于有效但未指定状态。旧视图 b 无法保证仍然表示原文。若后续要读 d，应在移动后写 `b = d;`，并保证 d 的字符存储继续有效。[字符串失效规则](https://eel.is/c++draft/string.require) · [标准库移动后状态](https://eel.is/c++draft/lib.types.movedfrom)

```mermaid
flowchart LR
    A["a 原有字符"] --> S{"可能的实现"}
    S -->|短字符串内嵌| I["d 内部取得字符，b 仍指向原位置"]
    S -->|动态存储| O["d 可能接管原缓冲区"]
    I --> R["移动后从 d 重新取视图"]
    O --> R
```

**哪些操作容易留下悬空视图？** 返回局部 string 的视图、从临时 string 取视图后跨语句使用、持有视图时发生扩容、跨异步回调丢掉所有者。原地修改单个字符且存储仍有效时，视图可观察变化。需要返回独立文本时按值返回 string。返回局部变量可发生 NRVO，编译器也可能选择移动。C++17 保证的部分纯右值直接构造与可选的 NRVO 要分开看。

### std::move 到底做了什么？

它把表达式转换为可参与移动重载选择的右值形式，资源操作由接收类型的构造或赋值执行。单写 `std::move(a);` 不会搬走数组。const 对象经 move 后常会选中复制构造。命名的右值引用变量在表达式中仍是左值。[std::move](https://en.cppreference.com/w/cpp/utility/move.html)

```mermaid
flowchart LR
    A["移动前 vector a"] --> P["数组 1, 2, 3"]
    A -->|"普通移动构造"| E["移动后 a 可重用"]
    B["新 vector b"] -->|"接管原数组"| P
```

普通 vector 移动构造为常数复杂度。指定不同分配器时可能逐元素移动。移动后可以调用 size、clear、重新赋值，访问 front 前要检查非空。移动 string_view 只传递借用关系。移动 shared_ptr 或 unique_ptr 后源指针保证为空。通过 `&a` 和 `a.data()` 可分别观察对象地址和元素地址。[vector 构造](https://en.cppreference.com/w/cpp/container/vector/vector.html)

### Lambda 捕获的是变量地址吗？

Lambda 表达式产生闭包对象。按值捕获保留成员副本，引用捕获继续访问原对象。闭包可以排队、延后执行、多次调用。任务执行结束后，队列仍可能持有闭包。[Lambda 表达式](https://en.cppreference.com/w/cpp/language/lambda.html)

```cpp
int x = 10;
auto read_copy = [x] { return x; };
auto read_ref = [&x] { return x; };
x = 100;
// read_copy() 为 10，read_ref() 为 100。引用捕获要求 x 仍然存活。
```

```mermaid
flowchart TD
    X["外部 x 由 10 改为 100"] -->|"创建时复制"| C["闭包成员 x = 10"]
    R["引用捕获"] -.调用时访问.-> X
    V["按值捕获 view"] --> W["复制指针和长度"]
    W -.借用.-> S["外部字符串"]
    M["初始化捕获 string(view)"] --> O["闭包拥有独立字符"]
```

### 三种异步验签方案如何选？

假设 request 持有请求头，token 是已提取成功的 optional 视图。原始存储在任务读取期间还必须保持稳定，避免并发冲突写入。

| 捕获 | 复制了什么 | 风险或代价 |
|---|---|---|
| `[token]` | optional 和视图 | 源字符可能提前失效 |
| `[request, token]` | 一个共享所有者与视图 | 延长整个请求的生命周期。若视图实际指向另一个临时对象，持有 request 也无效 |
| `[value = std::string(*token)]` | 凭证字符 | O(n) 复制及可能的堆分配，后续独立使用 |

```mermaid
sequenceDiagram
    participant H as 请求处理函数
    participant Q as 任务队列
    participant W as 工作线程
    H->>Q: 交付闭包
    H->>H: 局部变量析构
    Q->>W: 稍后执行
    W->>W: 仅在凭证存储仍有效时读取
    W-->>Q: 执行完成
    Q->>Q: 最终销毁任务并释放持有的资源
```

1000 个请求各持有 10 MiB，若本可释放，额外保留约 9.77 GiB。只复制每个 500 B 的凭证合计约 488 KiB，忽略控制块和分配器开销。若同步验证，可在请求有效期间直接使用视图，再只传可信用户 ID。每秒 10 万次、每次复制 1000 B，字符复制量约 100 MB/s。实际延迟仍需压测。

<a id="ptr"></a>
## 6. 所有权、引用计数与并发

**如何选择？** 首先考虑按值持有。短期借用可用引用、指针或视图。单个任务接管 vector 时移动捕获即可。动态独占对象用 unique_ptr。多个独立任务要延长同一资源的寿命时用 shared_ptr。只想在对象还活着时访问它可用 weak_ptr。

```mermaid
flowchart LR
    A["a · shared_ptr"] --> K["共享控制块 · 强计数 2"]
    B["b · shared_ptr"] --> K
    C["auto& c = b"] -.别名.-> B
    W["weak_ptr"] -.观察.-> K
    K --> N["同一 int 对象 100"]
```

**inode 类比**　多个硬链接对应同一个 inode，多个 shared_ptr 可持有同一个对象。写入内容不改变所有者数量。复制 shared_ptr 会新增所有者，引用别名不增加。各指针读取同一个控制块的强计数。重新指向只影响该智能指针及其别名。文件系统还要处理打开文件的引用，弱引用也有独立语义，类比在这里止步。

| 操作，按顺序执行 | 结果 |
|---|---|
| `auto a = std::make_shared<int>(100);` | 一个强所有者 |
| `auto b = a; auto& c = b;` | a、b 两个强所有者，c 是 b 的别名 |
| `auto d = std::move(a);` | a 为空，b、d 共享，c 仍指代 b |
| `*b = 200;` | b、c、d 都能读到 200，计数均为 2 |
| `b = std::make_shared<int>(500);` | b、c 看到 500，d 看到 200。两组强计数各为 1 |

**追问：把第二行的 c 改成 auto c = b 呢？** c 成为独立所有者。最后 b 指向 500，c 和 d 仍共享 200。reset 释放当前所有权，指针对象继续存在。按引用捕获局部 shared_ptr 时，局部指针自身析构会使引用悬空，即使另一强所有者还保留底层对象。

### 为什么需要 weak_ptr？

```mermaid
flowchart LR
    subgraph Cycle["外部变量消失后仍有强环"]
      R["总部 · 强计数 1"] -->|children| C["财务部 · 强计数 1"]
      C -->|parent| R
    end
    subgraph Tree["强边向下，弱边向上"]
      P["总部"] -->|shared_ptr| S["财务部"]
      S -.weak_ptr.-> P
    end
```

双向强引用时局部 root、child 加上成员指针，计数各为 2。离开作用域后各减到 1，双方无法启动析构。parent 改为弱引用后，局部 child 释放使子计数降到 1，局部 root 释放使父计数归零，父对象销毁 children，子计数归零。强所有权图可以设计成 DAG。追踪式 GC 则能从根的可达性识别孤立环。

```cpp
auto a = std::make_shared<int>(100);
std::weak_ptr<int> w = a;
{
    auto b = w.lock();  // 强计数 2
    a.reset();          // 仅 b 持有，w.expired() 为 false
}                       // b 析构，整数生命周期结束
auto c = w.lock();      // 空指针，w.expired() 为 true
```

lock 原子地尝试获取强所有权。并发时直接检查 lock 返回值，单独调用 expired 无法保证下一刻对象仍在。最后一个强所有者释放后对象销毁，弱观察者可以继续持有控制块。make_shared 常合并分配，对象寿命结束与整块存储归还可能发生在不同时间。[weak_ptr::lock](https://en.cppreference.com/w/cpp/memory/weak_ptr/lock.html)

### 100 MiB 缓冲区交给线程池怎么选？

| 方案 | 所有权、代价及前提 |
|---|---|
| 引用捕获 | O(1)，调用方必须保证任务结束前对象有效 |
| 复制 vector | O(n)，原件与一份副本共约 200 MiB |
| 移动 vector | 普通移动构造 O(1)，原线程放弃原内容，任务持有一份数据 |
| 移动 unique_ptr 指向的 vector | 独占且可禁止复制，通常多一次对象分配，vector 对象地址稳定 |
| 按值捕获 shared_ptr | O(1) 增加共享所有者，付出计数更新成本，适合多个独立消费者 |

```mermaid
flowchart TD
    A["生产者完成填充"] --> B{"有几个独立消费者？"}
    B -->|一个| L["移动捕获 vector"]
    L --> U["上传结束，闭包最终销毁"]
    B -->|多个| S["发布 shared_ptr 指向只读 vector"]
    S --> H["任务 A 计算哈希"]
    S --> M["任务 B 上传 MinIO"]
    H --> R["最后一个强所有者释放"]
    M --> R
```

移动捕获示意为 `[data = std::move(buffer)]`。线程池要支持对应的任务类型，避免再次复制闭包。捕获 unique_ptr 的 Lambda 通常只能移动，C++20 的 std::function 要求存储目标可复制。即使每份只保留一份数据，1000 个 100 MiB 任务也约占 97.7 GiB。后续通过分片、队列上限、背压和租户预算控制峰值。

**shared_ptr 能防止数据竞争吗？** 控制块可协调多个独立指针实例的引用计数。多个线程同时修改同一整数仍需 mutex 或原子操作。同时读写同一智能指针变量也需要同步。哈希和上传要看同一份内容时，可先填充完成，再共享 `std::shared_ptr<const std::vector<char>>`，确保没有其他写入别名。分别对两次读取加锁仍可能读到两个版本。

<a id="storage"></a>
## 7. 目录树、ext4 和 PostgreSQL 分别管理什么？

```mermaid
flowchart LR
    R["内存 Folder 总部"] -->|"children 内的 unique_ptr"| C["财务部对象"]
    C -.parent 借用.-> R
    D["数据库行 财务部 id=2"] -->|"tenant_id=100, parent_id=1"| E["数据库行 总部 id=1"]
    F["ext4 总部目录项"] -->|"名称 财务部"| G["inode 101"]
    G --> H["目录数据块"]
```

**父目录独占子目录**指 children 容器拥有子对象。清空容器会析构 unique_ptr 并销毁子对象。父指针是观察关系，树重挂载或父对象搬迁时要维护地址有效。若外部需要独立延长子节点寿命，可用向下共享、向上弱引用。持久化网盘按 ID 表达关系，无需为一次读取装载整棵树。内存树的递归析构不能替代业务上的非空禁止删除。

```mermaid
flowchart TD
    A["普通应用"] --> V["Linux VFS"]
    P["PostgreSQL 表、索引、WAL"] --> V
    V --> F["ext4 / XFS"]
    F --> D["块设备与 SSD"]
```

ext4 提供目录项、inode、权限与 ACL、块分配和恢复日志。单机网盘可直接使用文件系统。数据库也常通过文件系统保存表、索引和 WAL。企业网盘需要跨租户授权、版本切换、多实例一致视图和多项写入的业务事务，PostgreSQL 方便表达和查询这些关系。各 API 实例独立的本地盘不会自动同步。共享文件系统是另一个可行方案，也要解决业务元数据的一致性。[Linux ext4 目录项](https://docs.kernel.org/filesystems/ext4/directory.html) · [PostgreSQL 存储布局](https://www.postgresql.org/docs/current/storage-file-layout.html)

```mermaid
flowchart TD
    G["Nginx"] --> A["Drogon A"]
    G --> B["Drogon B"]
    A --> P[("PostgreSQL · 元数据和租约")]
    B --> P
    A --> O[("MinIO / S3 · 不可变内容")]
    B --> O
    P --> L["report.pdf 最新版指向 v8"]
    X["门店甲续传"] --> V7["指定 v7，检查保留期和租约"]
    Y["门店乙首次下载"] --> L
    V7 --> O
    L --> O
```

发布时先保证内容可读，再提交数据库中的可见版本。PostgreSQL 事务无法直接回滚对象存储写入，遗留对象需要回收。后续原始架构还包含进程内缓存、Redis、Kafka、Outbox 和 MiniMooncake。[完整架构图和故障注入表](../ARCHITECTURE.md#系统架构)

### 现有 SQL 的权限检查在哪里？

[读取目录](../sql/003_read_folder.sql) 和 [创建子目录](../sql/004_create_child.sql) 用 `f.tenant_id = m.tenant_id` 将目录与同企业成员关联。`m.user_id = $1` 绑定认证主体，`f.tenant_id = $2` 和 `f.id = $3` 绑定路径。创建时 $4、$5 提供新目录 ID 和名称。成员表的联合唯一约束避免一次命中重复成员。授权或归属不匹配时 SELECT 零行，INSERT 也写入零行。

**追问：带租户条件就能防孤儿目录吗？** 条件限定可见行，行锁协调竞争事务。第 1.5 关用例覆盖单语句输入输出。无物理外键时，创建和删除还需要统一保护同一个目录行。下面是第 2.5 关拟验证的两种交错。

```mermaid
sequenceDiagram
    participant C as 连接 C 创建子目录
    participant P as 同租户的目录 P
    participant D as 连接 D 删除 P
    C->>P: 取得行锁，写入子目录
    D->>P: 竞争同一行，等待
    C->>P: 提交并释放锁
    D->>P: 获锁后用新语句查到子目录，拒绝删除
    Note over C,D: 重置为空目录，交换顺序
    D->>P: 锁定空目录，删除 P
    C->>P: 等待目录 P
    D->>P: 提交并释放锁
    C->>P: 父目录已消失，创建失败
```

以 READ COMMITTED 为讨论基线，删除方在获锁后用新语句查非空，避免沿用等待前的语句快照。测试应验证两个不同后端 PID、实际阻塞、提交和回滚两条路径、锁释放、无跨租户写入、无孤儿记录。数据库故障要区别于零行结果。[事务](https://www.postgresql.org/docs/current/tutorial-transactions.html) · [隔离级别](https://www.postgresql.org/docs/current/transaction-iso.html) · [行级锁](https://www.postgresql.org/docs/current/explicit-locking.html#LOCKING-ROWS)

<a id="reactor"></a>

## 8. 线程在等什么？从一个连接讲到 Reactor 和背压

**面试开场**　我把网络事件和可能阻塞的数据库操作分开。两个 Drogon I/O 线程接收请求，认证通过后把企业名和用户 ID 按值交给两个工作线程，限制排队与执行中的数据库任务合计最多 32 个。响应回调把结果交回框架。这是本地教学配置，容量要通过压测确定。[HTTP 入口](../src/main.cpp)

### 十万个连接为什么不需要十万个线程？

连接有自己的套接字、收发缓冲区和协议状态。执行线程有栈、寄存器上下文和调度成本。假设每个栈预留 8 MiB，十万个栈约预留 781 GiB 虚拟地址空间，实际驻留内存取决于触碰了多少页。睡眠线程不持续占用 CPU，大量线程同时变为可运行时才会加剧调度和缓存竞争。

Linux 的 epoll 和 macOS 的 kqueue 能让一个线程等待许多描述符的事件。Reactor 在出现就绪事件后分发回调。可读可能只收到半条 HTTP 消息，也可能是对端关闭。非阻塞读写需要处理短读、短写和暂时无数据。边沿触发的典型读循环会一直读到 EAGAIN，再等待下一次通知。[epoll 手册](https://man7.org/linux/man-pages/man7/epoll.7.html)

```mermaid
flowchart LR
    A["大量空闲连接"] --> M["内核就绪通知"]
    B["有数据的连接"] --> M
    M --> E["EventLoop 分发回调"]
    E --> F["AuthFilter 验签"]
    F -->|GET me| R["HTTP 响应"]
    F -->|POST tenants| Q{"还有任务名额？"}
    Q -->|没有| S["503 busy"]
    Q -->|有| W["Worker 执行事务"]
    W --> R
```

**追问**　一个 EventLoop 管 2500 条连接，某回调同步算哈希两秒，会发生什么？同一线程在这两秒无法分发其他就绪事件。内核仍能收包，其他循环也可以运行。空闲核心无法自动拆分正在执行的回调。给各自独立的哈希上下文加全局 Mutex 还会串行化计算。需要互斥的是共享可变状态，例如队列的入队与出队。

### 协程挂起后，响应为什么不会发给别人？

请求与响应由操作状态关联。回调可以捕获回复函数，协程可以保存恢复句柄。跨挂起点仍然存活的局部对象、恢复位置和 promise 等存放在协程帧中。保存一个引用仍然要求被引用对象活得足够久。挂起无需为每个请求建立内核线程。

```mermaid
sequenceDiagram
    participant E as 事件循环
    participant A as 请求 A 的协程帧
    participant D as 异步数据库驱动
    E->>A: 执行 A 并发出查询
    A->>D: 登记恢复句柄
    A-->>E: 挂起并让出执行权
    E->>E: 处理请求 B
    D-->>E: A 的结果就绪
    E->>A: 恢复 A 并读取结果
```

这是异步驱动的示意图。当前项目走工作队列和同步 libpq。调用 `co_await` 时若 await_ready 为真可直接继续，否则由 await_suspend 决定如何交还控制权。持续计算的哈希函数不会因套上协程就自动换核。并发允许任务交替推进，多核并行需要多个执行线程。传统 CPython 的 GIL 限制同一解释器中 Python 字节码的并行执行，asyncio 的协作式调度是另一层机制。[C++ await 表达式](https://eel.is/c++draft/expr.await)

**为什么 thread_local 不适合隐式保存请求事务？** A 在同一线程挂起，B 把当前事务改成 TxB，A 恢复时可能读到 TxB。即使没有数据竞争，也会用错事务。若调度器允许跨线程恢复，线程局部值还可能丢失。项目按请求保存 AuthIdentity，按用例持有工作单元。

### 内存没有泄漏为什么仍会 OOM？

假设每秒进来 100 个任务，8 个 Worker 各完成 2 个，队列每秒净增 84 个任务。每份保留 100 MiB，10 秒约积压 82 GiB。智能指针保证最后一个所有者离开后释放内存，积压中的任务仍然合法持有它。

| 机制 | 保存或控制什么 | 满载怎么办 |
|---|---|---|
| 本地 LRU 缓存 | 进程内已算好的结果，常用哈希表配双向链表 | 淘汰旧项，注意多副本不共享 |
| 有界任务队列 | 等待执行的工作及其捕获对象 | 限制数量与字节，不阻塞事件循环 |
| 信号量 | 可用并发名额 | 尝试获取失败就卸载新请求 |
| 背压 | 上游继续发送数据的速度 | 达高水位暂停读取，降至低水位再恢复 |

当前 JSON 请求上限 8192 字节，32 个名额限制数据库任务，无法据此推算整个进程的内存上限。以后大文件上传还需按块限流、字节预算和慢客户端治理。单租户超额可返回 429，服务整体过载可返回 503。重试需要退避、抖动和次数预算，写操作还要考虑幂等。

<a id="transaction"></a>

## 9. 创建企业时，谁有权提交？谁能确认提交成功？

### 从 HTTP 到 SQL 逐层追踪

| 阶段 | 输入和输出 | 面试关键点 |
|---|---|---|
| 2.1d | 公钥、受众、签发者和 Bearer 凭证 → AuthResult | jwt-cpp 解析 JWT，OpenSSL 完成密码运算。固定 RS256，拒绝过期和缺少 exp，完整解析正整数 sub |
| 2.1f | AuthResult → 请求身份或 401 | from_chars 同时检查错误码和结束指针，避免把 42abc 当成 42。身份按值保存，外部不暴露哪一步验签失败 |
| 2.1g | GET /api/v1/me → 200 和 user_id | 只返回当前请求的认证身份，不推断已有任何企业权限 |
| 2.2 | POST /api/v1/tenants → 201 和 tenant_id、name、role | JSON 只收 name，用户来自认证结果，管理员角色由用例决定，ID 和时间由数据库生成 |

Access Token 过期时资源接口返回 401。若客户端另持有效 Refresh Token，可以向认证服务换取新令牌。客户端不持有签名私钥。本关只验证访问令牌，尚未实现登录、刷新或公钥轮换。[JWT 验证代码](../src/jwt_token_verifier.cpp) · [JWT 安全实践](https://www.rfc-editor.org/rfc/rfc8725.html)

```mermaid
flowchart TB
    H["HTTP 适配器"] --> S["create_tenant 应用用例"]
    S -->|begin| U["UnitOfWork"]
    S -->|决定 commit| U
    U --> T["TenantRepository"]
    U --> M["MemberRepository"]
    T --> P["同一 PgWork 与 PGconn"]
    M --> P
    P --> D["PostgreSQL"]
```

**为什么不把两次写入都扔给连接池？** 同一个池可以借出不同会话。普通 PostgreSQL 事务由具体会话承载，A 上的 ROLLBACK 撤销不了 B 已提交的记录。此处一个 PgWork 独占一条连接、提供两个窄接口。用例决定提交时机，仓储只暴露业务写入。两次 INSERT 可以分别定位失败阶段，事务原子性不妨碍诊断。[用例与端口](../src/create_tenant.hpp) · [事务实现](../src/pg_store.cpp)

| 传递方式 | 收益 | 代价 |
|---|---|---|
| 每次显式传 tx | 调试时能看到连接来源 | 参数重复，直接暴露框架事务可能泄露提交能力 |
| Unit of Work | 统一构造仓储，集中管理提交和回滚 | 多一层对象与生命周期管理 |
| 隐式线程上下文 | 函数参数少 | 请求交错时需要严格的上下文传播 |

用 unique_ptr 交付工作单元，仓储用引用借用同一对象，调用一次不会复制事务。shared_ptr 可以让异步对象多活一段时间，但引用计数无法决定谁提交。接口隔离让普通仓储调用者看不到 commit。显式提交还能检查服务器返回的命令标签，避免把未成功提交的结果报告为 201。

### 业务错误、异常与 RAII

应用层使用 C++23 `expected<Tenant, CreateTenantError>` 表达空名称、过长和非法字符，HTTP 层映射为不同错误码及 400。optional 只表达缺失。认证端口保留 variant，首个候选是错误，默认构造不会获得身份。系统故障沿异常路径传到工作线程内的处理边界，不能指望最初请求线程的 catch 跨线程捕获异常。

RAII 全称 Resource Acquisition Is Initialization。对象构造时取得资源，析构时清理资源。同一作用域的局部对象按完成构造的逆序销毁，由语言规则保证，与地址高低无关。PgWork 析构主体先尝试回滚仍打开的事务，然后其连接成员释放会话。栈展开期间又有异常逃出析构函数会触发 std::terminate。SIGKILL 不执行该清理，PostgreSQL 发现会话终止后回滚尚未提交的事务。[栈展开](https://eel.is/c++draft/except.ctor) · [异常终止](https://eel.is/c++draft/except.terminate) · [会话终止](https://www.postgresql.org/docs/17/protocol-flow.html#PROTOCOL-FLOW-TERMINATION)

### 怎样证明回滚真的发生过？

```mermaid
sequenceDiagram
    participant C as 验收客户端
    participant W as 工作单元
    participant P as PostgreSQL
    C->>W: 用用户 42 发起创建
    W->>P: BEGIN 和 INSERT 企业
    P-->>W: 返回新 ID
    W->>P: INSERT 管理员
    P->>P: BEFORE 触发器查到本事务企业并推进测试序列
    P-->>W: 注入异常
    W->>P: 析构时 ROLLBACK
    W-->>C: 503
    C->>P: 独立连接核对序列、两表与旧数据
```

只看到零新增也可能是请求根本没到数据库。验收先成功创建一家企业，再由测试专用触发器确认同一事务可见第一条写入，调用 nextval 留下执行证据后报错。序列前进不随事务撤销，所以可以同时观察到故障已触发、两表没有新增、原有企业仍在。随后再创建成功。由此也能解释自增 ID 为什么会留空洞。[验收源码](../tools/course/check_http.py) · [PostgreSQL 序列](https://www.postgresql.org/docs/17/functions-sequence.html)

### TCP 已经 ACK，为什么还可能不知道创建企业能否重试？

TCP 三次握手建立连接，传输中的 ACK 确认接收端 TCP 已收到相应字节。数据库执行 SQL、提交事务、应用收到确认、客户端收到 HTTP 201 是不同事件。原子性约束两张表一起变化，无法保证调用者一定收到响应。

| 中断位置 | 可以确定的事实 | 下一步 |
|---|---|---|
| 发送 COMMIT 前进程退出 | 断连时仍打开的事务会回滚 | 检查会话是否已结束 |
| COMMIT 发出后失联 | 可能已提交，也可能没有 | 暴露 commit_unknown，不能换连接回滚旧事务 |
| 已确认 COMMIT，HTTP 响应丢失 | 服务端已成功，客户端不知情 | 需要按原操作标识恢复结果 |

**后续设计，当前 2.2 尚未实现去重。** 客户端首次发起时生成 Idempotency-Key，重试复用。服务端以用户、操作、键建立唯一约束，比较规范化参数摘要，并把首次结果与业务写入一起提交。同键同参重放首次结果，同键异参返回 409。旧事务可能仍在执行，查不到记录不足以证明失败。JWT 可刷新，不能充当操作 ID。当前接口遇到结果未知时不要自动重试。

**如果还要发欢迎邮件？** 在事务内调用远端会拉长持锁时间，回滚也撤不回已发邮件。提交后直接发有崩溃窗口。Transactional Outbox 把发送意图和企业一起提交，后台投递失败可重试。发送成功但标记失败仍会重复投递，接收方需要按事件 ID 去重。该模式属于后续设计。


<a id="locks"></a>
### 2.3 到 2.5 代码走读 · Bob 能删掉自己创建的目录吗？

**2.3 先明确谁在操作谁。** Alice 用自己的 JWT 添加 Bob。Controller 把已验签的 Alice 放进 `actor_id`，把 JSON 中的 Bob 放进 `target_user_id`。在 `src/add_member.hpp` 中，`add_member` 先验证申请角色，再由 `store.begin()` 借出独占事务。查的是 Alice，写的是 Bob。重复插入由联合唯一约束和 `ON CONFLICT DO NOTHING` 拒绝，返回 409，保留原角色。提前返回会销毁工作单元，未提交的事务由析构函数回滚。

```text
添加成员 → 企业 FOR SHARE → 操作者 FOR SHARE → 写入成员 → COMMIT
解散企业 → 企业 FOR UPDATE → 核实管理员 → deleting → COMMIT → 202
后台清理 → 跳过其他任务锁住的企业 → 分批删成员、ACL、叶子目录 → deleted
```

**信号量、互斥锁、共享行锁怎样区分？** 看 `src/pg_store.cpp`。连接池用 counting_semaphore 给借用者发两个名额，第三个请求最多等 200 ms。mutex 只保护进程内空闲连接数组，拿到连接后立即释放。PostgreSQL 在数据库会话之间协调同一行，两个 FOR SHARE 可以共存，FOR UPDATE 与两者都冲突。普通 SELECT 依靠 MVCC 快照读取可见版本。进程内互斥锁无法协调另一台 API 服务器。

**2.4 从企业角色到目录权限。** 角色决定谁能配置 ACL。目录使用邻接表，每行记录自己的 parent_id。`sql/008_folder_access.sql` 从目标向根递归，逐层限定租户，找不到根就隐藏。普通成员遇到任一级 deny 返回 404，任一级 read 阻止写入并返回 403。管理员只在本企业有效。创建企业的事务也会创建根，建根出错整笔回滚。

```text
POST children → access_folder → locate(true) 锁父行 → check_access
  ├─ 已存在 → 再检查子目录权限 → 200 和原 ID
  └─ 不存在 → 复用第 1.5 关的 INSERT SELECT → 201 和新 ID
```

**2.5 复用哪部分？** `src/folder.cpp` 的 delete_folder 复用 locate(true) 和 check_access。Bob 创建时只传名字。管理员后来将 Bob 的访问改为 read，Bob 仍能查看，但不能删除。当前 ACL 要求整条路径可写，一次祖先查询就包含父级和目标。将来若允许子级覆盖父级，需要分别检查。根固定名为 /，别名和数字 ID 均受保护。

**为什么拿锁后单独查询？** 创建 Homework 和删除 Documents 争用同一行 Documents。READ COMMITTED 每条命令获取新快照，等锁后单独执行 has_children 才能看到刚提交的子项。删除时先清 ACL 再删目录，同一事务提交。无物理外键时，所有在线写入者都要遵守这套协议。

| 先拿锁的操作 | 后拿锁的操作 | 最终状态 |
|---|---|---|
| 创建提交 201 | 删除 409 | 父子都在 |
| 删除提交 204 | 创建 404 | 两者都不在 |
| 创建注入异常 503 | 删除 204 | 无残留 |
| 删除注入异常 503 | 管理员创建 201 | 父目录和 ACL 恢复，子目录创建成功 |

**如何证明真正发生过等待？** `tools/course/check_http.py` 在临时库用 AFTER 触发器暂停第一笔事务。控制会话用 pg_blocking_pids 看见不同 PID 的第二笔请求被阻塞才放行。逐轮查孤儿目录和 ACL，比较拒绝或回滚前后的数据。这里的 503 发生在提交前，提交结果未知要单独处理。

参考 [PostgreSQL 行锁冲突表](https://www.postgresql.org/docs/17/explicit-locking.html#LOCKING-ROWS) 和 [READ COMMITTED](https://www.postgresql.org/docs/17/transaction-iso.html#XACT-READ-COMMITTED)。

<a id="sql-guide"></a>
### 第 2 关架构与 SQL 读法

**面试开场**　以 Bob 删除 Documents 为例。入口确认身份，应用用例在同一事务内确认企业、成员、目录权限和目录状态。数据库适配器执行带参数的 SQL，成功提交后才返回 204。失败时，业务层给出原因，HTTP 层决定状态码。

![第 2 关从 HTTP 请求到数据库事务的执行路径](level-02-request.svg)

图中实线表示运行时调用。接口由应用层定义，PostgreSQL 适配器实现接口。这样测试可以把数据库替换成内存实现。企业解散的后台清理也借用连接，与用户主动删除单个目录遵守不同的业务约束。

#### 从一行记录读懂 SQL

假设企业 100 有下列四行。把一行当作一个 C++ 结构体，列就是它的字段。行的显示顺序仅供说明。

| id | tenant_id | parent_id | name |
|---|---|---|---|
| 1 | 100 | NULL | / |
| 42 | 100 | 1 | Documents |
| 43 | 100 | 42 | Homework |
| 44 | 100 | 42 | Financial |

```sql
-- 列出直接子目录。PQexecParams 单独传入 $1 = 100、$2 = 42。
-- WHERE 选择行，SELECT 规定每行输出的字段，ORDER BY 明确排序。
SELECT id, name
FROM folders
WHERE tenant_id = $1 AND parent_id = $2
ORDER BY id;
```

结果是两行，分别为 43、Homework 和 44、Financial。用同样的过滤条件，将返回部分改为下表中的表达式，并移除排序。

| 查询意图 | 写法 | 父 ID 42 | 父 ID 43 |
|---|---|---|---|
| 每个匹配项输出常量 1 | SELECT 1 FROM … WHERE … | 两行，各为 1 | 零行 |
| 找到一个就够 | SELECT 1 FROM … WHERE … LIMIT 1 | 一行，值为 1 | 零行 |
| 统计所有匹配项 | SELECT COUNT(*) FROM … WHERE … | 一行，值为 2 | 一行，值为 0 |

**常见错误**　libpq 的 PQntuples 统计结果集行数。没有 GROUP BY 的上述计数查询即使查到零个孩子也有一行。把它直接换进 has_children 而保留行数判断，会把空目录也当作非空。SQL 是声明式语言，由优化器选择实际扫描方式。

**列定义的读法**　`tenant_id BIGINT NOT NULL` 依次给出列名、类型、约束。BIGINT 对应有符号 64 位整数。INTEGER 适合普通整数，NUMERIC 适合精确十进制，BOOLEAN 表示真假，TEXT 和 VARCHAR(n) 保存文本，TIMESTAMPTZ 表示时间点，UUID 表示标识符，BYTEA 保存二进制，JSONB 保存结构化 JSON。NULL 表示缺失，使用 IS NULL 判断。WHERE 只保留条件为真的行。

| SQL 表达式 | 逻辑读法 |
|---|---|
| WHERE tenant_id = $1 AND parent_id = $2 | 两个条件都为真才保留 |
| WHERE parent_id IS NULL | 挑出根目录 |
| EXISTS (SELECT 1 FROM … WHERE …) | 至少存在一行满足条件 |
| NOT EXISTS (…) | 找不到任何满足条件的行 |
| UNIQUE (tenant_id, user_id) | 同一企业和用户组合至多出现一次，两列都非空 |
| ON CONFLICT (tenant_id, user_id) DO NOTHING RETURNING user_id | 新增成功返回用户编号，重复时保留原行，返回零行 |

```sql
-- 只有根目录进入这个索引。对入选的行，tenant_id 不允许重复。
CREATE UNIQUE INDEX one_root_per_tenant
ON folders(tenant_id)
WHERE parent_id IS NULL;
```

对每个企业 t，满足 tenant_id = t 且 parent_id IS NULL 的行数 ≤ 1。普通联合唯一约束默认允许多个 NULL。该索引只保证上限，建企业时的同事务建根和删除时的根保护共同维护根的存在。

#### 目录用邻接表还是完整路径？

假设把 Documents 重命名为 Books，目录编号仍为 42。以下比较只存父 ID 和只存完整路径两种方案。

| 操作 | 邻接表 | 完整路径 |
|---|---|---|
| 查直接子目录 | 按企业与 parent_id 等值过滤 | 匹配路径前缀并限制层级，排除孙辈 |
| 按 ID 取完整路径 | 沿祖先链收集名称再拼接 | 直接读路径列 |
| 目录重命名 | 只改 42 的名字 | 更新自身与后代的路径前缀 |
| 移动子树 | 校验同租户、环路、权限、同名后改父 ID | 校验目标后改写整棵子树的路径 |

选择邻接表减少了路径改写，代价是读路径和计算继承权限时要向上查。重命名与移动是设计推演，当前 API 尚未实现这两项。

#### 递归 CTE 怎样找到 Financial 的祖先？

CTE 是公共表表达式，给本条语句可用的查询结果命名。以下使用仓库 008 的完整查询。$1 为操作者，$2 为企业，$3 为目标。先读前半段的 ancestors，再读末尾的权限汇总。

```sql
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
```

| 轮次 | 本轮新增的 (id, parent_id) | 连接条件如何找下一行 |
|---|---|---|
| 起点 | (44, 42) | 在企业 100 查 id = 42 |
| 1 | (42, 1) | 在企业 100 查 id = 1 |
| 2 | (1, NULL) | 根没有父项 |
| 3 | 无 | 结束 |

递归来自 JOIN ancestors 对上一轮工作表的引用。PostgreSQL 迭代执行，类似从队列取出当前节点，再加入新发现的父节点。UNION 合并结果并按整行去重，UNION ALL 保留重复。若 44 与 42 形成环，固定的两列会重复，UNION 使迭代结束，未找到根则拒绝访问。若增加每轮变化的 depth 列，就要另做环检测。

LEFT JOIN 保留没有 ACL 的祖先。三个 bool_or 依次回答是否到根、是否有 deny、是否有 read。没有匹配权限时后两项用 coalesce 补为 false。普通成员在 Documents 上为 read，在 Financial 上为 write，计算得到 (true, false, true)，可以读，删除返回 403。

#### 哪些操作会等待？

- **连接池**　项目中一条连接一次由一个工作单元借用，同步执行 SQL。两条连接可以并发，遇到冲突行时仍要等待。进程内信号量限制借用数量，互斥锁保护空闲槽位。
- **企业行**　添加成员用 FOR SHARE，解散企业用 FOR UPDATE。加锁请求有冲突时 PostgreSQL 管理等待，应用只提交一次查询。验收脚本轮询阻塞状态以确定测试时序。
- **成员唯一性**　同一成员并发加入时，后到的插入可能等待前一事务。如果对方提交，跳过插入。对方回滚后，仍有机会插入。
- **目录行**　新建 Homework 与删除 Documents 都锁住 42。只允许空目录删除，防止误删子树和绕过下级 ACL。409 表示存在子项，调用者需要先合法清空。将来接入文件后还需检查文件引用。

参考 PostgreSQL 17 的 [SELECT](https://www.postgresql.org/docs/17/sql-select.html)、[参数绑定](https://www.postgresql.org/docs/17/libpq-exec.html)、[冲突处理](https://www.postgresql.org/docs/17/sql-insert.html)、[部分索引](https://www.postgresql.org/docs/17/indexes-partial.html)、[递归查询](https://www.postgresql.org/docs/17/queries-with.html) 与 [行锁](https://www.postgresql.org/docs/17/explicit-locking.html#LOCKING-ROWS)。

<a id="review"></a>
## 10. 面试前自测与原始资料

| 面试追问 | 先说结论，再给项目证据 |
|---|---|
| 2.1a 通过后能信任用户吗？ | 只得到凭证视图。11 个用例验证格式，2.1d 验签后 2.1f 才放行 |
| 为什么不用 shared_ptr 管理所有东西？ | 单个消费者移动 vector 就够，多消费者才需要共享寿命。所有权与线程安全分别分析 |
| 为什么三次超时还不能报无权限？ | 查询失败时权限未知，拒绝放行，依赖临时不可用可映射 503 |
| 如何解释少复制和内存占用之间的取舍？ | 复制 500 B 可能提前释放 10 MiB。同步验签先借用，跨异步边界选择所有者 |
| 数组移动后原视图怎么办？ | 看具体类型的失效规则。string 移动后从新所有者重新取视图 |
| 目录关系能用 inode 类比吗？ | 可借助硬链接解释计数，持久化目录则由租户范围、ID 和事务维护约束 |

**用户提供的入口**　[Snailclimb/JavaGuide · docs](https://github.com/Snailclimb/JavaGuide/tree/main/docs) · [认证授权专题](https://javaguide.cn/system-design/security/) · [认证授权基础](https://javaguide.cn/system-design/security/basis-of-authority-certification.html) · [命名指南](https://www.javaguide.cn/system-design/basis/naming.html) · [数据库与 SQL 规范](https://javaguide.cn/database/mysql/mysql-high-performance-optimization-specification-recommendations.html)。数据库实现按本仓库 PostgreSQL 约定。

**C++ 查阅入口**　[RAII](https://en.cppreference.com/w/cpp/language/raii.html) · [string_view](https://eel.is/c++draft/string.view) · [span](https://en.cppreference.com/w/cpp/container/span.html) · [复制消除](https://en.cppreference.com/w/cpp/language/copy_elision.html) · [智能指针](https://en.cppreference.com/w/cpp/memory.html) · [C++ Core Guidelines](https://isocpp.github.io/CppCoreGuidelines/CppCoreGuidelines)

**项目复验**　在仓库根目录运行 `./check 2.5`，重放第 1 关和第 2 关。对照 [第 1 关](level-01.md)、[第 2 关代码走读](#locks)、[故障契约](../AVAILABILITY.md) 和 [架构手册](../ARCHITECTURE.md)。
