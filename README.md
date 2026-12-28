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

## 管理页

<p>
  <img src="artwork/webui/overview.png" width="30%" alt="知言概览，展示连接状态和接入地址">
  <img src="artwork/webui/connection.png" width="30%" alt="深色模式下的连接设置">
  <img src="artwork/webui/diagnostics.png" width="30%" alt="运行诊断和需关注筛选">
</p>

- **概览**：状态仪显示结论、登录账号、三项读数（客户端 / 已在线 / 监听端口）与可执行按钮；连接链路依次展示微信、知言服务、账号和消息发送。点整行即可复制地址或令牌，也可直接复制 Koishi 配置或打开微信。
- **连接**：修改端口与令牌（实时校验、可撤销、保留草稿、冲突提醒），并分别复制 HTTP 和 WebSocket 地址。保存后重启微信生效。
- **管理**：集中放置模块开关、保活看守、重启微信、通知设置、后台运行设置、版本更新、「外观」主题（跟随系统 / 浅色 / 深色）与停止运行。安装新版后需要重启手机。
- **诊断**：18 项检查按「运行状态 / 连接与协议 / 设备与资源」分组，可筛出需关注的项目。复制报告会保留全部检查项，排除账号、令牌、消息和原始日志。

页面先呈现上次状态再刷新；源码在 `webroot-src/`，`tools/build-webui.sh`（esbuild）生成 `webroot/`。截图使用模拟数据。[管理页设计、兼容性与验证方法](docs/WEBUI.md)记录了性能与轮询测试。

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
