# 接口与消息

> v0.34.0 / satori-link/v1：

## 统一契约与运维接口（v0.34.0）

- **鉴权**：HTTP 支持 `Authorization: Bearer <token>` 与 `access_token` query；WebSocket `op=3` 或 `access_token` query；缺失 401、令牌错误 403、WS 4004；令牌常量时间比较。
- **READY 与重连**：`READY` 在保留 Satori 顶层字段的同时携带 `contract:"satori-link/v1" / kind:"ready" / layer:"standard" / session{id,epoch} / sequence / timestamp_ms / payload{logins,capabilities,resume}`；session epoch 持久化，重连/重启单调递增；事件带 `event_id/sequence/session/session_epoch/timestamp_ms`，支持 `resume`/`sn` 窗口重放（跨 session/过期明确拒绝）。
- **能力快照**：`POST /v1/internal/capabilities` 返回 `digest/version/updated_at_ms/methods/events/elements/actions/unsupported/limits/platform_profile/platform_extension`；limits 含媒体大小/streaming/range/TTL/replay/heartbeat；canonical digest 可在宿主侧重算校验。启动/重连缓存由宿主负责，插件按能力选动作。
- **统一发送回执**：`message.create` 支持 `Idempotency-Key` 与 `X-Satori-Contract: 1`；返回 `SendReceipt`（`receipt_id/idempotency_key/status/receipt requested_count/sent_count/message_ids/retry_class/error`），`status` 为 `sent|accepted|partial|unknown|failed`，`retry_class` 为 `never|safe_immediate|safe_after_delay|unknown_outcome`；WX 的本地数据库轮询、确认窗口、文件确认统一映射到 `partial`/`unknown`/`failed`，幂等账本持久化 24h。
- **统一媒体**：`upload.create` 流式落盘并计算 SHA-256，返回 `MediaRef`（`uri/owner_login/mime/filename/size/sha256/max_bytes/streaming/range/ttl_ms/expires_at_ms`）；`GET/HEAD /v1/proxy/...` 支持 `Range`/ETag/`X-Media-Owner`/`X-Media-Sha256`/`Expires`，越界 416 返回 JSON 错误，区分 `media_not_found` 与 `media_expired`；`POST /v1/internal/media.info` 查询元数据；临时上传 TTL 5 分钟，接收媒体 7 天并定期清理。禁止无条件下整段 base64 猜测。
- **健康/状态**：`GET/HEAD /healthz` 与 `POST /v1/internal/status` 返回公共字段 `contract/ok/version/platform_adapter/capabilities/connections/send/events/heartbeat/media/queue/circuit/uptime_ms`，WX 内核细节放在 `platform_extension`。
- **错误体**：`{contract,code,message,category,retry_class,retry_after_ms,diagnostic_ref,platform_error}`；`sent/accepted` 回执必须 `retry_class=never`，`unknown` 必须 `unknown_outcome`，`partial` 必带 error。

## 事件与鉴权

HTTP 请求带 `Authorization: Bearer <token>`。账号类接口另带 `Satori-Platform: wechat` 与 `Satori-User-ID`。WebSocket 在 10 秒内发 `op=3` 与 `body.token` 鉴权，成功后收到 `READY`。事件有 `message-created`、`message-deleted`、`guild-member-added`、`guild-member-removed`、`guild-added`、`guild-removed`、`friend-added`、`friend-removed`、`friend-request`、`guild-request` 与 `login-*`。

已登录时 `READY` 与 `/v1/meta` 携带真实 `logins`，账号快照的 `features` 只声明实现了的方法。

## 接口

| 接口 | 行为 |
| --- | --- |
| `POST /v1/meta` | 身份快照 `{"logins":[...],"proxy_urls":[]}`；无账号时 `logins` 为空 |
| `POST /v1/meta/webhook.create` / `webhook.delete` | 注册 / 注销 WebHook（`url` 必填、`token` 可选），最多 4 个，仅 http |
| `POST /v1/login.get` | 已登记账号快照；未登录或身份不匹配返回 403 |
| `POST /v1/upload.create` | multipart 上传，边收边落盘到 `files/.svc/tmp/`，上限 1 GiB，返回 `internal:wechat/<user>/_tmp/<name>`（5 分钟有效） |
| `GET /v1/proxy/{url}` | 资源回读：`internal:` 链接按登录号解析；未登记的 http(s) 前缀返回 403 |
| `POST /v1/{resource}.{method}` | 标准方法分发 |
| `POST /v1/internal/status` | 版本、native 状态、`send`（ready / waiting / incompatible）与 `keepalive` |
| `POST /v1/internal/at_all_quota` | 本号能否在群里 @所有人，与 satori-qq 同名同形 |
| `POST /v1/internal/capabilities` | `send` 状态、`unsupported`、`message_elements`、`limits`、`actions` |
| `POST /v1/internal/conversation.list` | 最近会话：`id`、`type`、`name`、`unread`、`updated_at`、`digest` 等；`next` 为偏移 |
| `POST /v1/internal/message.search` | 本地消息搜索：`query` 必填，可带 `channel_id`、`user_id`、`before`/`after`（Unix ms）、`next`、`limit` |
| `POST /v1/internal/message.context` | 一条消息的上下文：`channel_id`、`message_id`、`before`/`after`（各 ≤40），返回 `anchor` 下标 |
| `POST /v1/internal/contact.search` | 按 wxid / 备注 / 昵称 / 别名搜索联系人 |
| `POST /v1/internal/guild.announcement` | 群公告：`text`、`xml`、`published_at`、`editor`、`is_new` |
| `POST /v1/internal/request.list` | 未处理的好友/入群申请；`kind` 为 `friend` / `guild` / `all` |
| `GET /v1/events` | WebSocket：`READY`、登录事件与 PING / PONG |

已实现方法：`message.get/list/create/delete`、`user.get`、`friend.list`、`guild.get/list`、`guild.member.get/list`、`guild.role.list`、`guild.member.role.list/set/unset`、`guild.member.kick`、`channel.get/list/delete`、`user.channel.create`、`upload.create`、`login.get`。其余标准方法返回 404，已有接口的错误方法返回 405。

错误体统一为 `{"code": "...", "message": "..."}`：缺失 token 401，错误 token 403，未知接口 404。

## 适配状态

`internal/status` 的 `send.names` 表示已加载的符号版本。`send.resolve_us` 是首次成功解析核心接口的耗时（微秒），包含微信版本检查，不含登录、网络连接或发送耗时。微信 8.0.81（3240）正常联网时应看到 `send.names=8.0.81` 和 `send.state=ready`。

## 发送消息

`message.create` 支持文本、群内 @、引用回复、图片、视频、语音、文件与合并转发。一次请求可含 8 个媒体元素，其中图片 4 张。每个异步任务最多等待 6 秒确认消息记录，上传状态最多等待 8 秒。所有分段共用 12 秒等待预算，超时停止派发后续分段。排队和微信内部调用也可能耗时。

- @：`<at id="wxid" name="昵称"/>`，`<at type="all"/>` 需要群主或管理员。
- 引用：`<quote id="..."/>`，`id` 取本地消息 id 或 svrid。引用只挂在它后面的文本消息上；中间隔着图片、语音、视频、文件或合并转发卡片时，引用在媒体处结束，不会挂到更后面的文本。引用的目标找不到时按普通消息发出。
- `src` 只认 `upload.create` 返回的链接、`data:` URI 与 `base64://`。远程 URL 没有 HTTP 客户端，返回 400。
- `<video>`：MP4 / MOV 且有视频轨，发成可点播的视频；其余容器作为文件发出。
- `<file>`：文件名取 `title`，其次取上传时的文件名，最后按内容猜扩展名。微信异步写入消息，按发送前的行号、会话和文件名匹配。遇到 `file_unconfirmed` 时先查会话，直接重试可能重复发送。
- `<audio>`：转成微信 SILK 语音条（用微信自己的编码器）。超过 60 秒、短于 0.2 秒或解不出来的，作为文件发出。
- `<message>` 把一次请求拆成多条消息，回执按序合成数组；`<message forward>` 发成「聊天记录」卡片，一张卡最多 100 行，单行最多 4000 字节。
- `<p>` 与相邻内容之间换行。每个媒体元素单独成一条微信消息。

每段先检查媒体来源与格式。多段请求可能部分成功，发送错误中的 `sent` 表示已经确认的条数。`send_timeout` 表示剩余分段已停止派发。

## 接入与配置

安装器生成 256 位随机 token，写在 `/data/adb/modules/satori_wx/satori-wx.conf`：

```ini
port=5601
token=<安装器生成的令牌>
```

端口与令牌可在管理页修改，升级保留现有配置。文件权限 `0600`，token 缺失或无效时服务端不启动。服务端只监听 `127.0.0.1`，随微信主进程退出；`message.create` 在后台 worker 执行，事件可能先于 HTTP 回执到达。

后台看守状态：`sh /data/adb/satori-wx/wxguard.sh status --json`，`running` 表示看守运行，`online` 表示微信登录状态，`thaw_watch` 表示事件监听进程状态。

## 限制

- 发送、撤回、群管理依赖微信内部接口，随客户端改版可能失效。仅对 8.0.81（3240）启用写入；其他版本 `send.state` 为 `incompatible`。
- 收到的图片多半只有缩略图，原图是微信私有的 `wxgf` 容器。语音是 SILK，不转码。
- 好友/入群申请可读取（`internal/request.list` 与对应事件），approve / 删除好友未实现；微信没有对应概念的方法列在 `capabilities.unsupported`。
- 微信被系统冻结时，回环端口能握手但不响应，客户端挂起至超时。root 侧 `wxguard` 默认负责解冻。
- 模块在微信的 `files/.svc` 下存放运行状态、缓存和临时文件。常驻通知是低重要性、无声、不可手动清除的条目；部分 ColorOS 机型开启「隐藏静默通知图标」后状态栏不显示图标。
- 写操作没有开关，成功只表示已交给微信派发，不代表投递成功。风控责任在调用方。
- 并发 32 个连接，请求体与 WS 消息 16 KiB（`message.create` 16 MiB），单条事件 128 KiB。事件回放 4096 条或 8 MiB（先到者为准）；原生事件队列 256 条 / 4 MiB。不支持 TLS 与 chunked 请求。
