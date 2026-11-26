# mqtt_learn —— 把固件里的 MQTT 分离出来的最小范例

这是一个**独立可编译**的 ESP-IDF 工程，用来替代原固件里的 `main/mqtt_report.c`
（那个文件服务于"错误档案上报"，把业务逻辑和 MQTT 协议细节缠在一起，不适合入门阅读）。
本目录不在主工程的构建范围里 —— 它是学习材料，不参与固件编译。

---

## 1. 它演示什么

按 `main/mqtt_learn_main.c` 的注释顺序，一条链路走完：

| 步骤 | 知识点 | 对应原固件的哪一段 |
|---|---|---|
| 1 | `esp_mqtt_client_init` 的字段（uri / client_id / keepalive / timeout / outbox） | `mqtt_report_init()` 的 `cfg` |
| 2 | 注册事件回调，回调里**只做四件事**：置位、清位、配对 PUBACK、计数 | `mqtt_event_handler()` |
| 3 | 用事件组等 CONNECTED，而不是 `while(!connected) vTaskDelay()` 轮询 | `mqtt_report_task()` 开头等 WiFi |
| 4 | 发布 QoS0 与 QoS1，`msg_id` 与 `MQTT_EVENT_PUBLISHED` 的配对 | `publish_and_track()` |
| 5 | 订阅自己的主题，收到自己发的消息（验证双向链路） | 原固件不订阅（只发），这里补上便于观察 |
| 6 | 断线统计 + 组件自带退避：为什么"断线期间 publish 直接失败"是好事 | 头文件"阻塞预算"一节 |
| 7 | **至少一次投递**：内存队列 + `peek/ack`，一次只允许一条在飞 | `errlog_peek/errlog_ack` 的骨架 |

原固件里那些**刻意省掉**的东西，这里也省掉了：JSON 组包、错误环、固件身份、
`mqtt_secret.h` 的凭据外置、W 级断连留档。要读那些，去看 `main/mqtt_report.c`，
但先把这个范例跑通。

---

## 2. 怎么跑

### 2.1 先准备一个 broker（三选一）

```bash
# A. 本机装 mosquitto（Windows 上可用 WSL / 官方安装包）
mosquitto -v                      # 监听 0.0.0.0:1883

# B. Docker 一行
docker run --rm -p 1883:1883 eclipse-mosquitto:2

# C. 公网测试 broker（不需要自己搭，但别发敏感数据）
#    broker.emqx.io / test.mosquitto.org 都可以
```

**订阅端**（另开一个终端，用来观察设备发出来的东西）：

```bash
mosquitto_sub -h 127.0.0.1 -t 'learn/#' -v
```

### 2.2 改一处配置

打开 `main/mqtt_learn_main.c` 顶部：

```c
#define MQTT_URI  "mqtt://192.168.1.100:1883"   /* ← 改成你的 broker IP */
```

（用公网 broker 就写 `mqtt://broker.emqx.io:1883`。）

### 2.3 编译烧录

本工程只支持用主工程的 `run_idf.py` 入口（它负责清掉 `MSYSTEM`、补齐 IDF 环境变量）：

```bash
# 在仓库根目录执行；-C 指定另一个工程目录
python .workbuddy/run_idf.py -C examples/mqtt_learn -p COM3 build
python .workbuddy/run_idf.py -C examples/mqtt_learn -p COM3 flash monitor
```

> 板子是你手上这块 ESP32-S3（16 MB Flash + 8 MB PSRAM），
> `sdkconfig.defaults` 里已经设成 `esp32s3`，不需要改目标。

### 2.4 你应该看到什么

```
I (1234) mqtt_learn: [2] 已连接 broker，session_present=0
I (1240) mqtt_learn: [3] 订阅 learn/demo/# → msg_id=1
I (1250) mqtt_learn: [4] 发布 QoS0 一条（不等确认）
I (1260) mqtt_learn: [4] 发布 QoS1 msg_id=2，等 PUBACK…
I (1290) mqtt_learn: [4] 收到 PUBACK msg_id=2 ⇒ 这条 broker 已收下
I (1300) mqtt_learn: [5] 收到自己的消息: learn/demo/up "hello from esp32"
I (1400) mqtt_learn: [7] 队列投递: pos=1 …已确认
```

订阅端同时会看到 `learn/demo/up` 与 `learn/demo/status`（最后一条是 retained，
新订阅者一连上就能立刻看到它）。

把 broker 关掉再打开，观察：

```
W (…) mqtt_learn: [6] 断开（组件自动重连，退避由 esp-mqtt 自己算）
I (…) mqtt_learn: [2] 已连接 broker …   ← 自己回来了
```

---

## 3. 七个必须记住的结论（都是从源码/实测得来的，不是猜测）

1. **回调里不许阻塞。** 事件回调跑在 esp-mqtt 自己的任务里，你在里面 `vTaskDelay`、
   写文件、等信号量，都会拖住整个客户端的收发。
2. **`esp_mqtt_client_publish()` 在已连接时是同步写 socket 的**（`mqtt_client.c` 的
   connected 分支），所以它可能阻塞到 `network.timeout_ms`。默认 10 s 太长 ——
   本范例设 1 s，就是为了让"最坏阻塞"可控。
3. **未连接时 publish 返回 -1 而不是入队**（需要 `CONFIG_MQTT_SKIP_PUBLISH_IF_DISCONNECTED=y`）。
   这是好事：断网期间不攒垃圾。
4. **QoS1 的"送达"判据是 `MQTT_EVENT_PUBLISHED` + `msg_id` 匹配**，不是 publish 的返回值。
   publish 返回非负只代表"已交给协议栈"。
5. **`retain=1` 只给状态类消息**（上线通告、最新配置）。错误条目用 retain 会每次
   新订阅都重放一遍历史，反而淹没新数据。
6. **一次只允许一条在飞**（in-flight=1）：顺序天然正确、outbox 深度 ≤ 1、
   服务端去重简单。代价是吞吐 1 条/拍 —— 对错误上报这种低频场景完全够。
7. **断线不 ack，重连后重发同一条** = 至少一次语义。宁可服务端收到重复（可用 `pos` 去重），
   也不能丢。

---

## 4. 与主工程的关系

- 主工程里的 MQTT **默认不编入**：`main/CMakeLists.txt` 的 `APP_MQTT_REPORT` 默认 `0`。
  broker 下线后，开着它只会每 60 s 刷一次 `esp-tls: Connection reset by peer`，
  污染"串口日志 = 回归基线"。
- 需要恢复时：`python .workbuddy/run_idf.py -DAPP_MQTT_REPORT=1 build`，并保证
  `main/mqtt_secret.h` 里的 broker 可达。
- 本范例跑通后再回头看 `main/mqtt_report.c`，差别只有三处：组 JSON、读 `errlog`
  的 `peek/ack`、外置凭据。
