# Android 环境遥测 App 开发方案（v1 规划，待审计后动工）

> 状态：**规划稿，未动工**。本文为 Android 侧载 App 的最小可行方案，审计微调确认后再按 M0→M4 实施。
> 背景：ESP32-S3 正式固件已默认开启 HTTP 只读遥测（`APP_HTTP_TELEMETRY=1`），mDNS 主机名
> `esp32s3-env-<MAC末4位>`（本机 `esp32s3-env-5bf8.local`），接口 `GET /api/sensor` 已上线，
> 手机浏览器同 Wi-Fi 可直接访问。本 App 为同一接口的原生 Android 客户端，**固件无需改动**。

## 1. 范围与目标

- 平台：**Android 原生（Kotlin）**，**APK 侧载**，不做 iOS / 跨平台。
- 使用场景：手机与 ESP32-S3 在同一局域网，明文 HTTP 只读访问 `/api/sensor`。
- 核心功能：
  1. **打开即看**：温湿度、气压、运行时长、数据时龄；
  2. **温度阈值提醒**：高温/低温阈值，越界横幅 + 系统通知；
  3. **历史曲线**：温湿度/气压采样历史，Canvas 自绘折线，带阈值参考线。
- 非目标（v1 不做）：账号/登录、云端/MQTT、数据落盘数据库、后台常驻轮询、iOS、OTA。

## 2. 技术选型

| 项 | 选择 | 说明 |
|---|---|---|
| 语言 | Kotlin | 单模块工程 |
| UI | Jetpack Compose（Material3） | 单 Activity + 两个页面（主页 / 设置） |
| 网络 | OkHttp | 同步/协程调用 `GET /api/sensor`，连接/读取超时各 3 s |
| JSON | `org.json`（Android 自带） | 避免额外序列化依赖 |
| 并发/状态 | Kotlin Coroutines + `StateFlow` | 前台每 2 s 轮询，生命周期 `STARTED` 驱动，退后台停止 |
| 图表 | Compose `Canvas` 自绘 | 不引入图表库，APK 小 |
| 存储 | `SharedPreferences` | 保存主机地址、阈值、曲线开关 |
| SDK | `minSdk 26`（Android 8.0+） | `compileSdk/targetSdk 35` |
| 包名 | `com.tesla.envtelemetry` | 工程位于仓库 `android/` |

### 构建与分发

- **本机当前没有 JDK / Android SDK**；推荐由 **GitHub Actions** 构建：
  `.github/workflows/android-app.yml`，`ubuntu-latest` + `actions/setup-java`（Temurin 17）+
  Android SDK（`platforms;android-35`、`build-tools;35.0.0`），执行 `./gradlew assembleDebug`，
  APK 作为 Artifact 上传（文件名含短 commit 与 SHA256，写入 job summary）。
- 侧载：手机浏览器下载 Artifact → 允许“安装未知应用”→ 安装。
- 签名：使用固定 debug keystore（Base64 存 GitHub Secret `ANDROID_DEBUG_KEYSTORE_B64`，本地不入库；
  若 Secret 未配置则退回默认 debug key，更新版需先卸载旧版）。正式分发签名不在 v1 范围。

## 3. 已有固件接口契约（只读，不改）

请求：`GET http://<host>/api/sensor`（`Connection: close`/短连接，`Cache-Control: no-store`）。

响应示例（字段固定，均可能出现 `null`）：

```json
{
  "v": 1,
  "uptime_ms": 26110,
  "temperature_c": 18.16,
  "humidity_pct": 41.53,
  "th_valid": true,
  "th_age_ms": 3211,
  "th_seq": 5,
  "pressure_kpa": 100.12,
  "pressure_valid": true,
  "pressure_age_ms": 3262,
  "pressure_seq": 4
}
```

解析规则：
- `th_valid=false` 或字段为 `null`/非有限数 ⇒ 对应项显示 `--`，不得显示 0；
- `pressure_valid=false` 或 `pressure_kpa=null` ⇒ 气压显示 `--`；
- 连接失败、HTTP 非 200、JSON 解析失败、`v != 1` ⇒ 进入“断开/数据陈旧”状态，保留最近有效值但标注陈旧，自动重试；
- 新鲜度：`th_age_ms > 5000` 或 `pressure_age_ms > 5000` 视为陈旧。

## 4. 界面设计

视觉沿用网页绿光终端风：背景 `#07140b`、主文字 `#5dff8a`、次文字 `#2c9a52`、`Monospace` 等宽字体。

### 4.1 主页

- 顶栏：`ESP32-S3 环境遥测` + 连接状态（`已连接` / `连接断开` / `数据陈旧`）+ 右上角设置入口。
- 数值区（大号等宽字）：
  - `温度 18.2 C`
  - `湿度 41.5 %`
  - `气压 100.12 kPa`（无效显示 `--`）
  - `运行 609 s`
  - `时龄 温湿度=992ms 气压=1039ms`（无效显示 `--`）
- 告警横幅：温度越过高/低阈值时显示醒目横幅（含当前值与阈值），回差解除后消失。
- 历史曲线区：温度/湿度（可切换，或默认温度），横轴时间、纵轴数值，阈值高/低虚线参考；无效点断开不连线。
- 底部：设备地址（`esp32s3-env-5bf8.local`）与最近刷新时间。

### 4.2 设置页

- 设备地址：默认 `esp32s3-env-5bf8.local`，可手动输入 IP（如 `192.168.1.5`）或其它主机名；
- `自动发现（mDNS）` 按钮：`NsdManager` 扫描 `_http._tcp.`，列出候选服务，点击回填解析后的 IP/端口；
- 温度阈值：高温默认 **30.0 ℃**、低温默认 **5.0 ℃**（可编辑，保存即生效）；
- 曲线选项：显示温度 / 显示湿度 / 两者；数据点数（默认 600 ≈ 20 分钟 @2 s）。

## 5. 数据流与模块划分

```
SettingsScreen ──(SharedPreferences)──▶ TelemetrySettings（host / thresholds / chart opts）
                                              │
MainActivity ── lifecycle STARTED ──▶ TelemetryViewModel
                                         ├─ TelemetryClient.getSensor(host)   [OkHttp, 3s 超时]
                                         ├─ 解析 TelemetrySample（含 null/有效位处理）
                                         ├─ HistoryBuffer（环形缓冲，默认 600 点，内存）
                                         ├─ ThresholdEngine（高/低温度判定 + 0.5℃ 回差 + 5 分钟冷却）
                                         └─ StateFlow<UiState> ──▶ TelemetryScreen（数值/横幅/曲线）
                                                                 └─▶ AlertNotifier（系统通知）
```

工程结构：

```
android/
  settings.gradle.kts / build.gradle.kts / gradle.properties
  gradle/wrapper/...
  app/build.gradle.kts
  app/src/main/AndroidManifest.xml
  app/src/main/java/com/tesla/envtelemetry/
    MainActivity.kt
    TelemetryModels.kt        # TelemetrySample / 解析
    TelemetryClient.kt        # HTTP 客户端
    NsdDiscovery.kt           # NsdManager 发现（可回退手输）
    TelemetryViewModel.kt     # 2s 前台轮询、UiState
    HistoryBuffer.kt          # 环形缓冲
    ThresholdStore.kt         # 阈值持久化 + 引擎
    AlertNotifier.kt          # 通知渠道/权限请求
    TelemetryScreen.kt        # 主页
    HistoryChart.kt           # Canvas 曲线
    SettingsScreen.kt         # 设置页
  app/src/main/res/...        # 图标、字符串、themes
```

## 6. 关键设计点

### 6.1 设备发现

- 默认直接用 `esp32s3-env-5bf8.local`（实测手机浏览器可解析）；
- Android 对 `.local` 的解析能力因机型/系统而异，因此保留**手动输入 IP** 与 `NsdManager`
  自动发现（发现 `_http._tcp.` 服务后取得解析 IP，规避系统 DNS 不支持 `.local` 的情况）；
- 地址持久化，下次打开直接连接上次成功的主机；失败时提示并可回退手动输入。

### 6.2 阈值提醒

- 仅在 `th_valid == true` 时参与判定；
- 越界规则：`temperature_c > high`（高温）或 `temperature_c < low`（低温）；
- **回差 0.5 ℃**：高温报警需回落到 `high - 0.5` 以下才解除，低温同理，防止阈值附近抖动；若仍持续越界则保持提醒；
- **冷却 5 分钟**：同一方向重复通知间隔 ≥ 5 分钟；状态解除后再次触发立即生效；
- 触发动作：系统通知（通知渠道 `temp_alert`，高优先级，内容含当前温度与阈值）+
  应用内横幅；每次触发记录时间供冷却判断；
- 权限：Android 13+ 首次进入主页请求 `POST_NOTIFICATIONS`，拒绝则只显示应用内横幅；
- **v1 只在 App 前台轮询并提醒**（退后台停止轮询以省电）；锁屏/后台常驻提醒列为后续可选项（前台服务 + 常驻通知，Android 14+ 需 `FOREGROUND_SERVICE_DATA_SYNC` 与电池优化说明）。

### 6.3 历史曲线

- 每次成功轮询追加一条样本（`uptime_ms`、温度、湿度、气压、`th_valid`）；无效值记 `null`；
- 环形缓冲默认 600 点（2 s 间隔 ≈ 20 分钟），满后覆盖最旧；**仅内存，重启 App 清空，不落盘**；
- Canvas 折线：纵轴自适应范围（含阈值线），无效点断开；横轴按时间跨度显示。

### 6.4 网络与安全

- 仅访问用户配置的单个主机；明文 HTTP 仅限局域网使用（Manifest `usesCleartextTraffic=true` 或限定 `network_security_config`）；
- 不发送任何数据到第三方、不上传历史、不采集设备标识；
- 权限仅 `INTERNET`、`ACCESS_NETWORK_STATE`、`POST_NOTIFICATIONS`；
- 连接/读取超时 3 s，失败不崩溃、自动 2 s 后重试，连续失败在状态栏提示。

## 7. 里程碑与验收

| 阶段 | 任务 | 验收标准 |
|---|---|---|
| **M0 骨架** | `android/` Gradle + Compose 工程；`TelemetryModels/Client`；主页数值区；CI workflow 产出 APK | CI 构建成功并上传 APK；手机侧载后同 Wi-Fi 打开 1–2 s 内显示温湿度/气压 |
| **M1 稳定态** | 2 s 前台轮询（仅 STARTED）、断线/陈旧状态与自动重试、设置页改地址并存 `SharedPreferences` | ESP32 断电显示断开/陈旧并自动重连；`null` 字段显示 `--` |
| **M2 曲线** | `HistoryBuffer` 600 点 + `HistoryChart` Canvas + 阈值虚线 + 曲线切换 | 曲线随轮询滚动刷新；无效点正确断开；满 600 点覆盖最旧 |
| **M3 提醒** | `ThresholdStore` 高/低温阈值、回差 0.5℃、冷却 5 分钟、`AlertNotifier` + 横幅 + JVM 单元测试 | 阈值设到当前温度以下可触发通知与横幅；回差/冷却逻辑单测通过；回落解除 |
| **M4 发现与发布** | `NsdDiscovery`（`_http._tcp.`）自动发现 + 回退手输；固定 debug keystore Secret；APK Artifact + SHA256 记录 | 默认地址失败时可一键发现或手输恢复；更新版可覆盖安装（Secret 配置后） |

工作量预估：M0–M3 约 1–2 天开发 + 真机联调，M4 约半天；均不含固件改动。

## 8. 验收清单（总）

1. 手机允许未知来源安装，安装后同一 Wi-Fi 打开 1–2 s 内出温湿度/气压；
2. ESP32 断电/恢复：App 显示“断开/数据陈旧”，恢复后自动继续，不崩溃；
3. 温度阈值设到当前温度以下能收到系统通知且横幅出现；回落后解除；重复提醒遵守冷却；
4. 曲线持续更新、超过 600 点自动滚动，`pressure_kpa:null` 不显示错值；
5. 退后台停止轮询（省电预期）、回前台自动恢复；
6. CI 每次 push 构建 APK 并记录 SHA256，可作为 Artifact 下载侧载；
7. 可选自动发现：同一局域网可发现 `esp32s3-env-*` 服务并回填地址。

## 9. 待审计确认的默认参数

| 参数 | 默认值 | 备注 |
|---|---|---|
| 轮询周期 | 2 s | 与网页一致，可后续做成可调 |
| 高温阈值 | 30.0 ℃ | 设置页可改 |
| 低温阈值 | 5.0 ℃ | 设置页可改 |
| 回差 | 0.5 ℃ | 固定（后续可调） |
| 通知冷却 | 5 分钟/方向 | 固定（后续可调） |
| 历史点数 | 600（≈20 min） | 内存环形缓冲，不落盘 |
| 默认主机 | `esp32s3-env-5bf8.local` | 设置页可改/IP 兜底 |
| 签名 | 固定 debug keystore（GitHub Secret） | 不配 Secret 则默认 debug key |
| 后台提醒 | 不做（仅前台） | 如需要列为 v2 前台服务 |

## 10. 明确不做（v1 边界）

- 不改 ESP32 固件与 `/api/sensor` 协议；
- 不做登录、加密、证书、VPN、外网穿透；
- 不做多设备管理、历史数据持久化、云同步、iOS 客户端；
- 不做应用商店发布与正式签名。
