# 知言 satori-wx

微信的 Satori v1 实现端，通过 Zygisk Next 在微信主进程提供 HTTP 与 WebSocket 接口。

从 [Releases](https://github.com/araea/satori-wx/releases) 下载模块 ZIP，在 root 管理器中刷入并重启设备。默认 API 为 `http://127.0.0.1:5601/v1`，事件地址为 `ws://127.0.0.1:5601/v1/events`。

- [构建](build.sh)
- [发布](tools/release.sh)
- [Satori 实现](src/)
- [后台看守](tools/wxguard.sh)
- [机器契约](contracts/satori-link/v1/)
