# 接口与消息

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
