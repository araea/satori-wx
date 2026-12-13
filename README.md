# 知言（satori-wx）

微信的 Satori v1 实现端。模块由 Zygisk Next 加载到微信主进程，在本机提供 HTTP 与 WebSocket 接口。

[![GitHub](https://img.shields.io/badge/GitHub-araea%2Fsatori--wx-181717?logo=github&logoColor=white)](https://github.com/araea/satori-wx)

## 安装

- Android 8.0+，`arm64-v8a`。适配微信 `com.tencent.mm` **8.0.80（3220）**，仅 Android 主用户的微信主进程，不支持 QQ 或应用分身。
- 按 [Zygisk Next 官方说明](https://github.com/Dr-TSNG/ZygiskNext) 安装并启用 Zygisk Next；若使用 Magisk，关闭内置 Zygisk。若启用了 Zygisk Next 的强制排除策略，请确保该策略允许微信加载应用模块。

从 [GitHub Releases](https://github.com/araea/satori-wx/releases) 下载模块 ZIP，在 root 管理器中刷入并重启。打开微信登录；在支持模块 WebUI 的管理器中，从模块列表打开「知言」，确认总开关已开启并查看连接状态。总开关关闭时，本地端口、常驻通知和唤醒锁都会停止。常驻通知与 CPU / Wi-Fi 唤醒锁不需要设置：模块开启时自动显示状态并持有，关闭模块时一起撤销；通知上没有操作按钮。若服务在线但没有常驻通知，请检查系统设置里微信的通知权限与「知言服务状态」渠道。无需单独安装知言 APK。

安装器生成 256 位随机 token，写在 `/data/adb/modules/satori_wx/satori-wx.conf`：

```ini
port=5601
token=<安装器生成的令牌>
```

端口与令牌可在管理页修改。升级保留现有配置。文件权限 `0600`，token 缺失或无效时服务端不启动。

## 检查后台状态

在 root shell 运行 `sh /data/adb/satori-wx/wxguard.sh status --json`。用 `running` 判断看守是否在运行，`online` 表示本次探测到的微信登录状态。`thaw_watch` 表示事件监听进程的状态。正常在线期间，持久化的最后在线时间最多间隔约 5 分钟刷新一次。

看守默认每 30 秒探测一次登录，每 5 秒检查冻结状态。使用同一脚本的 `pause` 暂停看守，`start` 恢复。保持在线会增加耗电。系统回收进程、网络切换和账号掉线仍可能中断服务。

## 使用

Satori 客户端填写：

- API：`http://127.0.0.1:5601/v1`
- Events：`ws://127.0.0.1:5601/v1/events`
- Token：配置文件里的 `token`

HTTP 请求带 `Authorization: Bearer <token>`。账号类接口另带 `Satori-Platform: wechat` 与 `Satori-User-ID`。WebSocket 在 10 秒内发 `op=3` 与 `body.token` 鉴权，成功后收到 `READY`。事件有 `message-created`、`message-deleted`、`guild-member-added`、`guild-member-removed`、`guild-added`、`guild-removed`、`friend-added`、`friend-removed`、`friend-request`、`guild-request` 与 `login-*`。`message.create` 在后台 worker 执行，事件可能先于 HTTP 回执到达。

服务端只监听 `127.0.0.1`，随微信主进程退出。已登录时 `READY` 与 `/v1/meta` 携带真实 `logins`，账号快照的 `features` 只声明实现了的方法。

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

## 发送消息

`message.create` 支持文本、群内 @、引用回复、图片、视频、语音、文件与合并转发。一次请求可含 8 个媒体元素，其中图片 4 张。图片最多等 6 秒，视频与文件 8 秒，整条请求 12 秒。

- @：`<at id="wxid" name="昵称"/>`，`<at type="all"/>` 需要群主或管理员。
- 引用：`<quote id="..."/>`，`id` 取本地消息 id 或 svrid。引用只挂在它后面的文本消息上；中间隔着图片、语音、视频、文件或合并转发卡片时，引用在媒体处结束，不会挂到更后面的文本。引用的目标找不到时按普通消息发出。
- `src` 只认 `upload.create` 返回的链接、`data:` URI 与 `base64://`。远程 URL 没有 HTTP 客户端，返回 400。
- `<video>`：MP4 / MOV 且有视频轨，发成可点播的视频；其余容器作为文件发出。
- `<file>`：文件名取 `title`，其次取上传时的文件名，最后按内容猜扩展名。
- `<audio>`：转成微信 SILK 语音条（用微信自己的编码器）。超过 60 秒、短于 0.2 秒或解不出来的，作为文件发出。
- `<message>` 把一次请求拆成多条消息，回执按序合成数组；`<message forward>` 发成「聊天记录」卡片，一张卡最多 100 行，单行最多 4000 字节。
- `<p>` 与相邻内容之间换行。每个媒体元素单独成一条微信消息。

先解析核对全部元素再动手，坏一个整条返回 400。

## 限制 / 风险

- 发送、撤回、群管理依赖微信内部接口，随客户端改版可能失效。内置 8.0.80 的符号表；其他版本仅尝试从安装包推导，不保证兼容。若发送无法解析，`send.state` 为 `incompatible`。
- 收到的图片多半只有缩略图，原图是微信私有的 `wxgf` 容器。语音是 SILK，不转码。
- 好友/入群申请可以读（`internal/request.list` 与对应事件），但 approve / 删除好友没有实现。微信没有对应概念的方法列在 `capabilities.unsupported`。
- 微信被系统冻结时，回环端口能握手但不响应，客户端挂起至超时。root 侧 `wxguard` 默认负责解冻。
- 模块在微信的 `files/.svc` 下存放运行状态、缓存和临时文件。常驻通知是低重要性、无声、不可手动清除的条目；部分 ColorOS 机型开启「隐藏静默通知图标」后，状态栏不显示图标，但通知中心里仍能看到它。
- 写操作没有开关，成功只表示已交给微信派发，不代表投递成功。风控责任在调用方。
- 并发 32 个连接，请求体与 WS 消息 16 KiB（`message.create` 16 MiB），单条事件 128 KiB。事件回放 4096 条或 8 MiB（先到者为准）；原生事件队列 256 条 / 4 MiB。不支持 TLS 与 chunked 请求。

## 性能

`message.create` 在独立 worker 上执行，慢发送不再阻塞 WebSocket、状态接口和其它客户端的请求。看 `docs/PERFORMANCE.md` 的实测数据、容量上限与复验命令。

## 链接

- [Zygisk Next](https://github.com/Dr-TSNG/ZygiskNext)
- [Satori HTTP API](https://satori.chat/zh-CN/protocol/api.html) / [事件](https://satori.chat/zh-CN/protocol/events.html)
