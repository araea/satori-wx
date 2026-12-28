# 知言（satori-wx）

微信的 Satori v1 实现端：Zygisk Next 加载至微信主进程，本机提供 HTTP 与 WebSocket 接口

[![GitHub](https://img.shields.io/badge/GitHub-araea%2Fsatori--wx-181717?logo=github&logoColor=white)](https://github.com/araea/satori-wx)

## 安装

需要 Android 8.0+（`arm64-v8a`）、微信 `com.tencent.mm` 8.0.81（3240）与 [Zygisk Next](https://github.com/Dr-TSNG/ZygiskNext)；使用 Magisk 时关闭内置 Zygisk。

从 [Releases](https://github.com/araea/satori-wx/releases) 下载模块 ZIP，在 root 管理器中刷入并重启设备。打开微信登录，在模块管理页确认总开关与连接状态。

## 使用

Satori 客户端填写 API `http://127.0.0.1:5601/v1`、Events `ws://127.0.0.1:5601/v1/events`，Token 取 `/data/adb/modules/satori_wx/satori-wx.conf` 中的 `token`。

[接入与限制](docs/API.md) · [后台看守](docs/qqguard.md)
