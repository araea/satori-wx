# 知言（satori-wx）

微信的 Satori v1 实现端。模块由 Zygisk Next 加载到微信主进程，在本机提供 HTTP 与 WebSocket 接口。

[![GitHub](https://img.shields.io/badge/GitHub-araea%2Fsatori--wx-181717?logo=github&logoColor=white)](https://github.com/araea/satori-wx)

## 安装

- Android 8.0+，`arm64-v8a`。适配微信 `com.tencent.mm` **8.0.81（3240）**，仅 Android 主用户的微信主进程，不支持 QQ 或应用分身。
- 按 [Zygisk Next 官方说明](https://github.com/Dr-TSNG/ZygiskNext) 安装并启用；若使用 Magisk，关闭内置 Zygisk。若启用了 Zygisk Next 的强制排除策略，确保该策略允许微信加载应用模块。

从 [GitHub Releases](https://github.com/araea/satori-wx/releases) 下载模块 ZIP，在 root 管理器中刷入并重启（模块管理页检查更新时优先使用阿里云镜像，失败自动回退 GitHub）。打开微信登录；在支持模块 WebUI 的管理器中打开「知言」，确认总开关已开启并查看连接状态。无需单独安装知言 APK。

安装器生成 256 位随机 token，写在 `/data/adb/modules/satori_wx/satori-wx.conf`：

```ini
port=5601
token=<安装器生成的令牌>
```

端口与令牌可在管理页修改，升级保留现有配置。文件权限 `0600`，token 缺失或无效时服务端不启动。

### 管理页

模块管理页围绕 Material 3 Expressive 重新设计：顶栏状态胶囊可直达诊断，首屏给出结论与客户端数、在线时长、监听端口、当前账号四项事实，并用四步链路展示「微信 → 知言服务 → 微信账号 → 消息发送」。桌面双栏、移动端单栏，明暗主题自适应。页内可复制接入地址、令牌与 Koishi 配置，直接打开微信通知设置；诊断区实时展示微信与系统版本、协议能力、发送状态与计数、事件监听与回放、保活通知、唤醒锁、看守、状态发布、痕迹自检、Zygisk 加载和配置生效状态。常驻通知被关闭时页面会给出权限/渠道提示卡。

## 使用

Satori 客户端填写：

- API：`http://127.0.0.1:5601/v1`
- Events：`ws://127.0.0.1:5601/v1/events`
- Token：配置文件里的 `token`

HTTP 请求带 `Authorization: Bearer <token>`；账号类接口另带 `Satori-Platform: wechat` 与 `Satori-User-ID`。WebSocket 在 10 秒内发 `op=3` 与 `body.token` 鉴权，成功后收到 `READY`。接口列表、事件、消息元素与发送细节见[接口与消息](docs/API.md)。

总开关关闭时，本地端口、常驻通知和唤醒锁都会停止。常驻通知与唤醒锁自动管理；若服务在线但没有常驻通知，检查系统设置里微信的通知权限与「知言服务状态」渠道。

## 检查后台状态

在 root shell 运行 `sh /data/adb/satori-wx/wxguard.sh status --json`，`running` 表示看守在运行，`online` 表示本次探测到的微信登录状态，`thaw_watch` 表示事件监听进程的状态。详见[后台看守](docs/qqguard.md)。

## 接口

已实现的标准方法、扩展接口与返回格式见[接口与消息](docs/API.md)。服务端只监听 `127.0.0.1`，随微信主进程退出；`message.create` 在后台 worker 执行，事件可能先于 HTTP 回执到达。

## 限制 / 风险

- 发送、撤回、群管理依赖微信内部接口，随客户端改版可能失效。仅对 8.0.81（3240）启用写入。其他版本停止派发，探测确认后 `send.state` 为 `incompatible`。符号校验移到构建阶段，微信进程内不再扫描 APK。
- 收到的图片多半只有缩略图，原图是微信私有的 `wxgf` 容器。语音是 SILK，不转码。
- 好友/入群申请可以读（`internal/request.list` 与对应事件），approve / 删除好友未实现；微信没有对应概念的方法列在 `capabilities.unsupported`。
- 微信被系统冻结时，回环端口能握手但不响应，客户端挂起至超时。root 侧 `wxguard` 默认负责解冻。
- 模块在微信的 `files/.svc` 下存放运行状态、缓存和临时文件。常驻通知是低重要性、无声、不可手动清除的条目；部分 ColorOS 机型开启「隐藏静默通知图标」后状态栏不显示图标，通知中心里仍能看到。
- 写操作没有开关，成功只表示已交给微信派发，不代表投递成功。风控责任在调用方。
- 并发 32 个连接，请求体与 WS 消息 16 KiB（`message.create` 16 MiB），单条事件 128 KiB。事件回放 4096 条或 8 MiB（先到者为准）；原生事件队列 256 条 / 4 MiB。不支持 TLS 与 chunked 请求。

## 性能

消息库就绪后立即监听新消息。文件走微信的独立文件任务，按会话、文件名和新增记录确认消息 ID。`message.create` 在独立 worker 上执行，慢发送不阻塞 WebSocket、状态接口和其它客户端请求。实测数据、容量上限与复验命令见 [docs/PERFORMANCE.md](docs/PERFORMANCE.md)。

## 链接

- [Zygisk Next](https://github.com/Dr-TSNG/ZygiskNext)
- [Satori HTTP API](https://satori.chat/zh-CN/protocol/api.html) / [事件](https://satori.chat/zh-CN/protocol/events.html)
