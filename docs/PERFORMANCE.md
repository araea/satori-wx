# 性能与容量：一次基于实测的重做

本文记录这次改动的证据、边界和验证方法。所有“之前”的数字都来自这台手机上正在运行的
v0.25.3 进程（WeChat 8.0.80，Android 17，arm64），不是估算。

## 先量，再改

| 观测 | v0.25.3 | 结论 |
| --- | --- | --- |
| 5 KiB 视频 `message.create` | 1.08 s | 单条发送会把整个 poll 线程占住 |
| 发送期间并发 `POST /v1/meta` | 1.08 s（只有一个样本） | 事件、状态、健康检查一起被冻结 |
| `internal/status`（含 stealth 审计） | 22 ms / 次 | 每次状态轮询重扫 maps、线程、环境、两个目录 |
| `internal/stealth` 单次 | 22 ms | 同上 |
| `message.list` 50 条群消息 | 3–14 ms（抖动） | 同一个群每行重复读两次 chatroom，联系人/头像逐条查 |
| 事件回放窗口 | 64 条 | 一分钟的活跃群就能把断线重连的窗口冲掉 |
| 原生事件队列 | 32 条 | 突发时生产者被迫等待/丢扫描事件 |
| 扫描器待发队列 | 128 条 | 同上 |
| 并发连接 | 8 | 一个慢客户端就占 1/8 的槽位 |

## 改了什么

1. **把会阻塞的写操作移出 poll 线程。** `message.create` 是唯一可能在微信内部等待 6–12 秒
   的方法。现在它带着解析好的 JSON 进入一个串行 worker；结果经 eventfd 回到 poll 线程。
   串行是故意的：微信发送管线不适合任意并发，且保持调用方提交顺序。发送期间 WebSocket
   事件、`meta`、`status` 和普通读接口都不再等待。host 侧新增了一个 600 ms 慢后端测试，
   断言并发 `meta` 在 200 ms 内返回。
2. **stealth 审计缓存。** 审计是诊断，不是控制输入。启动时构建一次，之后 60 秒 TTL；
   `status`/`stealth` 只复制缓存。实测热路径 0.34 ms（约 65×），首包由启动时预热承担。
3. **读缓存。** 联系人（含头像）和群 roster 在短 TTL 内缓存。联系人查询改成一次
   `rcontact LEFT JOIN img_flag`，不再为每个成员/好友多查一次头像。群消息列表不再每行
   重复读两次 chatroom。扫描器每轮开始清空缓存，保证 roster 事件描述的是数据库当前状态。
4. **事件回放从 64 条扩到 4096 条**，并用 **8 MiB 字节上限**约束内存。`NextEvent` 改为在
   有序 ring 上二分，长回放不再是 O(n²)。
5. **队列扩容 + 字节上限**：事件总线 32→256（4 MiB），扫描器 outbox 128→1024（4 MiB）。
   正常消息突发不再顶满；异常大事件由字节上限挡住，不会无限吃内存。
6. **连接数 8→32**，每个连接仍然按需分配缓冲；`kOutputMax`/软背压不变。
7. **新增只读本地数据接口**（不增加微信写操作）：
   `internal/conversation.list`、`internal/message.search`、`internal/message.context`、
   `internal/contact.search`、`internal/guild.announcement`、`internal/request.list`。
   另外，扫描器现在会发 `friend-request` / `guild-request` 事件。
8. **临时上传存储加锁**。异步 worker 会读 `internal:` 链接，而 HTTP 线程同时可能写上传；
   表和 thread-local 返回副本现在有锁保护，避免数据竞争。

## 明确没有做的事

- 没有把每条消息的发送延迟当成唯一目标。文字发送的端到端中位数约 17–25 ms，主要花在
  微信自己的 `NetSceneSendMsg` 和数据库插入上；在这条路径上追求“100×”只会变成 busy loop。
  可优化的是**控制面**：慢发送不再冻结事件和读请求。
- 没有增加常驻大缓冲。新增的固定数组约 100 KiB；可变缓存都有 4–8 MiB 的硬上限。
- 没有引入 TLS、HTTP/2、外网下载或新的第三方库。

## 怎么复验

```sh
# 1) 并发隔离：一边发 5 KiB 视频到 filehelper，一边轮询 meta；发送期间 meta 仍应立即返回
python3 tools/latency-probe.py -n 5
# 2) 状态热路径
for i in $(seq 1 20); do curl -s -o /dev/null -w '%{time_total}\n' \
  -X POST -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' \
  --data '{}' http://127.0.0.1:5601/v1/internal/status; done
# 3) 回放容量
curl -s -X POST ... /v1/internal/status | jq .replay_capacity
# 4) 新接口
curl -s -X POST ... /v1/internal/conversation.list
curl -s -X POST ... /v1/internal/message.search -d '{"query":"的","limit":5}'
```

## 真实上限

- 回放的实际上限由 `min(4096, 8 MiB / 平均事件大小)` 决定；128 KiB 的极端事件只能留 64 条。
- `message.create` 的 6–12 秒等待仍存在，只是不再占用共享线程；客户端仍应把超时设在 30 秒以上。
- 搜索是 `LIKE` 扫描本地 `message` 表。当前 3 万行是本机毫秒级；百万行时应改为独立索引，
  那会引入新的写路径和一致性成本，这次没有做。

## 刷入 v0.26.0 后的现场数据

同一台手机、同一微信账号、同一天，重启使新库生效后：

| 观测 | v0.25.3 | v0.26.0 | 变化 |
| --- | --- | --- | --- |
| `internal/status` 中位数 | 22.0 ms | 0.77 ms | 28× |
| `internal/stealth` 中位数 | 22.0 ms | 1.08 ms | 20× |
| 1.18 s 视频发送期间的 `meta` | 单次 1.08 s 阻塞 | 120 次轮询，中位 1.3 ms，最大 16 ms | 控制面不再被冻结 |
| 50 条群消息 `message.list` | 3–14 ms | 1.5–3.7 ms | 约 2–4× |
| `replay_capacity` | 64 | 4096 | 64× |
| `internal/message.search`（3 万行） | 不存在 | 11 ms | 新能力 |

视频发送本身仍是 1.18 s（微信的确认/上传路径），这是微信侧的下限；变化是这段时间只占一个
后台 worker，不再占共享 poll 线程。`internal/status` 的首次冷请求仍可能十几毫秒（缓存构建或
系统调度），之后是亚毫秒级。
