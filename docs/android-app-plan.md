# Android 环境遥测 App 开发方案（v3 规划，待审计后动工）

> 状态：**规划稿，未动工**——当前仓库仅有本文档，**尚无 `android/` 工程、Gradle Wrapper、
> 签名配置、`.github/workflows/android-app.yml` 或任何真机联调证据**。
> 修订记录：
> - v2（2027-01-02）：补齐网络安全白名单、固定签名/版本号、Release 分发、串行轮询+退避、
>   阈值状态机、曲线断点、工具链锁定与真机验收项。
> - v3（2027-01-02，审计二轮）：补充签名密钥全生命周期（备份/轮换/泄露/吊销）与 Release 构建要求
>   （`assembleRelease` 固定签名）；IP 白名单静态 NSC 边界澄清；阈值范围/交叉校验；
>   轮询取消状态机细节；曲线断点补充（长期断线断点、可选 `boot_id` 不做固件改动）；
>   CI 版本递增/标签/证书指纹硬门禁；结构化端点校验与端口/代理限制。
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
| 网络 | OkHttp（版本随 libs.versions.toml 锁定） | `GET /api/sensor`，连接/读取超时各 3 s，**关闭自动重定向**（防跳转到非白名单主机） |
| JSON | `org.json`（Android 自带） | 避免额外序列化依赖 |
| 并发/状态 | Kotlin Coroutines + `StateFlow` | 前台**单协程串行**轮询（见 §6.5），生命周期 `STOPPED` 取消，退后台停止 |
| 图表 | Compose `Canvas` 自绘 | 不引入图表库，APK 小 |
| 存储 | `SharedPreferences` | 保存主机地址、阈值、曲线开关 |
| SDK | `minSdk 26`（Android 8.0+） | `compileSdk/targetSdk 35` |
| 包名 | `com.tesla.envtelemetry` | 工程位于仓库 `android/` |

### 构建与分发

- **本机当前没有 JDK / Android SDK**；推荐由 **GitHub Actions** 构建：
  `.github/workflows/android-app.yml`，`ubuntu-latest` + `actions/setup-java`（Temurin 17）+
  Android SDK（`platforms;android-35`、`build-tools;35.0.0`）。
- **工具链锁定（可复现构建）**：提交 `gradle/libs.versions.toml` 精确锁定 AGP、Kotlin、
  Compose BOM、OkHttp、coroutines 等版本；Gradle Wrapper 固定版本并在
  `gradle/wrapper/gradle-wrapper.properties` 写 `distributionSha256Sum`；CI 打印并校验
  Gradle/AGP/Kotlin 版本。升级依赖只走单独 PR（避免同一提交产物漂移）。
- **版本信息**：`versionCode` / `versionName` 由 `gradle.properties`（或 `-Papp.versionCode=…`）
  注入，每个发布提交递增 `versionCode`；`applicationId` 固定 `com.tesla.envtelemetry`。
- **Release 构建**：正式侧载包使用 `./gradlew assembleRelease`（**不用 `assembleDebug` 作为正式入口**），
  release buildType 使用固定的 release 签名配置（keystore 由 GitHub Secret 注入，本地不入库）；
  `debuggable=false`；v1 可暂不开 R8 混淆（`isMinifyEnabled=false`，避免 OkHttp/协程反射问题），
  后续如开启须配齐 keep 规则并回归。CI 产出 `app-release.apk` + `SHA256SUMS.txt`。
- **签名（fail-closed）**：固定 release keystore（PKCS12，Base64 存 GitHub Secret
  `ANDROID_KEYSTORE_B64`，密码/别名/key 密码分别存 `ANDROID_KEYSTORE_PASSWORD` /
  `ANDROID_KEY_ALIAS` / `ANDROID_KEY_PASSWORD`，期望证书指纹存 `ANDROID_CERT_SHA256`）。
  **Secret 任一缺失或证书指纹不符时 CI 直接失败，绝不静默回退默认 debug key**。
  CI 用 `apksigner verify --print-certs` 校验签名证书 SHA-256 指纹与 `ANDROID_CERT_SHA256` 一致，
  用 `aapt dump badging`/`apkanalyzer` 校验包名 `com.tesla.envtelemetry` 与 `versionCode`/`versionName`。
- **签名密钥生命周期（离线管理，不随仓库传播）**：
  - 生成：本机离线 `keytool -genkeypair`（RSA 2048，有效期 ≥ 25 年/9125 天，alias 固定如
    `envtelemetry-release`），仅生成一次；证书 SHA-256 指纹、有效期、alias 记录在本文件与
    密码管理器中（指纹非秘密可入库，私钥/密码绝不入库、不入日志）。
  - 备份：keystore 文件 + 密码 + alias + 指纹清单离线加密备份 **至少 2 份**（不同物理介质，
    如离线加密 U 盘 + 密码管理器/纸质密封记录）；记录恢复流程（恢复 keystore → Base64 填入
    GitHub Secret → CI `apksigner` 指纹校验通过 → 构建验证）。
  - 丢失：无法为同 `applicationId` 签发可覆盖更新包；按“吊销/更换”流程处理，发布公告说明
    需卸载旧版重装。
  - 泄露：**不得同包名静默轮换**；立即停止发布并公告，新建 `applicationId`
    （如 `com.tesla.envtelemetry2`）作为新应用标识，同时 GitHub Secret 轮换新 keystore；
    旧包名不再更新，明示用户卸载旧版、迁移数据（本 App 无持久化数据，无迁移成本）。
  - 轮换：仅在泄露/风险时执行；正常场景不轮换，避免旧版无法覆盖更新。
  - 每次构建校验：证书指纹 == Secret 期望值；包名固定；`versionCode` 单调递增。
- **分发**：
  - push / PR：上传 Artifact 供开发验证（文件名含短 commit 与 SHA256，写入 job summary）；
  - 发布（打 `app-v*` tag 或手动 `workflow_dispatch`）：额外创建 GitHub Release，上传**同一份已签名 Release APK**、
    `SHA256SUMS.txt` 与版本说明，手机浏览器可直接下载侧载（Artifact 需登录且 30 天过期，不作为正式入口）；
  - **发布门禁（CI 自动，人工漏增 versionCode 即失败）**：查询上一次 `app-v*` Release（无历史则跳过基线比较），
    要求 `NEW_VERSION_CODE > OLD_VERSION_CODE`、`NEW_VERSION_NAME != OLD_VERSION_NAME`、
    tag 与 `versionName` 一致（如 `app-v1.0.0` ↔ `1.0.0`）、APK 证书指纹 == `ANDROID_CERT_SHA256`、包名固定；
  - 手机侧载：允许“安装未知应用”→ 安装；同签名且 `versionCode` 递增即可覆盖更新，无需卸载。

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

- 设备地址：默认 `esp32s3-env-5bf8.local`（`http`、端口固定 80，无路径/查询/用户信息）；
  可手动输入 `.local` 主机名或 NSC 白名单内的私有 IP（静态白名单见 §6.4，默认含当前板卡 `192.168.1.5`）；
  输入经 §6.4 结构化校验，非法时报错不保存；
- `自动发现（mDNS）` 按钮：`NsdManager` 扫描 `_http._tcp.`，列出候选服务，点击回填解析后的 IP/端口；
- 温度阈值：高温默认 **30.0 ℃**、低温默认 **5.0 ℃**（可编辑，保存即生效）；保存前校验
  `high/low ∈ [-40, 85] ℃` 且 `high - low ≥ 1.0 ℃`（2×回差），不合法则**保留旧配置并显示错误**；
- 曲线选项：显示温度 / 显示湿度 / 两者；数据点数（默认 600 ≈ 20 分钟 @2 s）。

## 5. 数据流与模块划分

```
SettingsScreen ──(SharedPreferences)──▶ TelemetrySettings（host / thresholds / chart opts）
                                              │
MainActivity ── lifecycle STARTED ──▶ TelemetryViewModel
                                         ├─ 单协程串行轮询（§6.5）+ 指数退避 + 网络恢复立即重试
                                         ├─ TelemetryClient.getSensor(host)   [OkHttp, 3s 超时, 禁重定向]
                                         ├─ 解析 TelemetrySample（含 null/有效位/陈旧处理）
                                         ├─ HistoryBuffer（环形缓冲 600 点，按 uptime_ms 断点）
                                         ├─ ThresholdEngine（高/低温各自状态机：回差 + 独立冷却）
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
- **组播锁**：Manifest 声明 `CHANGE_WIFI_MULTICAST_STATE`；发现期间按需获取
  `WifiManager.MulticastLock`（`try/finally` 保证释放，发现超时 5 s 自动停并释放）。
  说明：`NsdManager` 本身由系统 mDNS 服务执行，通常无需组播锁；但部分厂商 ROM/组播受限
  场景需要它，作为兼容性措施启用；
- **失败降级**：手机使用移动数据、连接到来宾 Wi-Fi/AP 隔离/组播被禁的网络时发现必然失败，
  界面明确提示原因并提供**手动输入 IP/主机名**兜底；`NsdManager` 只作辅助，不阻塞打开即看；
- 地址持久化，下次打开直接连接上次成功的主机；失败时提示并可回退手动输入；
- **主机名校验（App 层）**：仅接受 `http` scheme、端口固定 80、禁止路径/查询/片段/用户信息；
  主机必须是 `*.local`（label `[a-z0-9-]`，≤63 字符）或私有 IPv4（`10/8`、`172.16/12`、
  `192.168/16`、`169.254/16`），拒绝公网域名、畸形端口与 `file://`/`content://` 等；输入规范化后再拼 `/api/sensor`；
- **手动 IP 白名单边界**：Android NSC 为编译期静态资源，**无法运行时动态生成**；手输 IP 仅允许
  NSC 中显式列出的地址（默认 `192.168.1.5`，建议路由器给板卡做 DHCP 固定分配）。DHCP 换 IP 后
  使用 `.local` 访问，或重新构建更新 NSC 白名单；App 保存“最近成功地址”仅作界面便利，不绕过白名单。

### 6.2 阈值提醒（每方向独立状态机）

- 高温、低温**各自独立**状态机，`NORMAL ↔ ACTIVE`：
  - `NORMAL → ACTIVE`：`th_valid==true` 且 `th_age_ms ≤ 5000` 且温度越过阈值（高 `>` high，低 `<` low）；
  - `ACTIVE → NORMAL`：温度回到回差线内（高温需 `< high - 0.5`，低温需 `> low + 0.5`）；
  - `ACTIVE → ACTIVE`：持续越界期间按该方向独立的冷却间隔（5 分钟）决定是否再次通知；
- **冷却计时使用 `SystemClock.elapsedRealtime()`**（单调时钟，不受手机改时间/时区/NTP 影响）；
  高低温冷却互不影响；解除后再次越界立即触发；
- `th_valid==false`、数据陈旧（`th_age_ms > 5000`）、连接断开：**不改变报警状态，不触发新通知**
  （数值保持但标陈旧）；
- **阈值输入校验**：保存前要求 `high/low ∈ [-40, 85] ℃`、`high ≥ low` 且 `high - low ≥ 1.0 ℃`
  （= 2×回差 `0.5 ℃`，避免高低温回差区间重叠、防止同时进入 ACTIVE/来回抖动）；校验失败保留旧配置并显示错误，
  不落盘不重估；
- 阈值被用户修改后（校验通过）：立即用最近一次有效温度重新评估高、低两个状态机（避免改阈值后仍停留在旧状态）；
- 触发动作：系统通知（通知渠道 `temp_alert`，高优先级，内容含当前温度与阈值）+ 应用内横幅；
- 权限：Android 13+ 首次进入主页请求 `POST_NOTIFICATIONS`，拒绝则只显示应用内横幅（不反复弹窗）；
- **v1 只在 App 前台轮询并提醒**（退后台停止轮询以省电）；锁屏/后台常驻提醒列为后续可选项
  （前台服务 + 常驻通知，Android 14+ 需 `FOREGROUND_SERVICE_DATA_SYNC` 与电池优化说明）。

### 6.3 历史曲线

- 每次成功轮询（HTTP 200 且 JSON 合法）追加一条样本：`uptime_ms`、温度、湿度、气压、
  `th_valid`、`pressure_valid`、`th_age_ms`、`pressure_age_ms`；无效字段记 `null`；
- **曲线状态与接口陈旧分离**：`th_age_ms > 5000` 的样本仍可入缓冲但标“陈旧”，界面数值标陈旧；
  阈值引擎不因陈旧样本触发通知；
- **断点条件（任一满足即断线不连接）**：
  1. 首个有效点：独立起点，不与后续跨断点连接；
  2. 设备重启/回绕：`uptime_ms <= 上一点 uptime_ms`（即使 new 值仍大于 0）⇒ 重置横轴基线并插入断点；
  3. 长期断线：连续连接失败 ≥ 3 次（约 ≥ 10 s 窗口无有效样本）后恢复 ⇒ 插入断点；
  4. 字段无效：按字段独立判断（温湿度一组按 `th_valid`、气压按 `pressure_valid`），无效段断开；
- **关于 `boot_id`**：给固件新增随机启动标识需改 `/api/sensor` 协议，**v1 不改固件**；
  以 `uptime_ms` 回退 + 长期断线两条客户端规则覆盖重启识别；如未来固件升级，可将 `boot_id`
  作为可选字段优先用于重启判定（向后兼容）；
- 环形缓冲默认 600 点（2 s 间隔 ≈ 20 分钟），满后覆盖最旧；**仅内存，重启 App 清空，不落盘**；
- Canvas 折线：纵轴自适应范围（含阈值线）；温度/湿度/气压可切换或同屏。

### 6.4 网络与安全

- **明文白名单（编译期静态 NSC，无法运行时动态生成）**：
  `android:usesCleartextTraffic="false"` + `android:networkSecurityConfig`：
  `<base-config cleartextTrafficPermitted="false" />`，`<domain-config cleartextTrafficPermitted="true">`
  仅列 `<domain includeSubdomains="true">local</domain>`（覆盖 `esp32s3-env-*.local`）与显式 IP
  `<domain includeSubdomains="false">192.168.1.5</domain>`（默认板卡地址，建议路由器 DHCP 固定分配）；
  绝不把 `base-config` 设为允许全部明文。DHCP 换 IP 后用 `.local`，或重新构建更新白名单；
- **结构化端点对象**：`Endpoint(scheme, host, port)`，`scheme` 仅 `http`，`port` 仅 `80`；
  拒绝用户输入中的用户名/密码、路径、查询、片段、空白/控制字符、畸形端口/非数字端口；
  `host` 必须通过 §6.1 的 `.local`/私有 IPv4 校验；解析后仅拼接固定路径 `/api/sensor`；
- **OkHttp 限制**：`followRedirects(false)`、`followSslRedirects(false)`（禁止跳转），
  `proxy(Proxy.NO_PROXY)`（不经系统代理，避免局域网明文被代理/转发），
  连接/读取超时各 3 s，`retryOnConnectionFailure(false)`（重试统一由 §6.5 状态机控制）；
- 不发送任何数据到第三方、不上传历史、不采集设备标识；
- 权限：`INTERNET`、`ACCESS_NETWORK_STATE`、`CHANGE_WIFI_MULTICAST_STATE`、`POST_NOTIFICATIONS`；
- 连接/读取超时各 3 s，失败不崩溃，按 §6.5 退避重试，连续失败在状态栏提示。

### 6.5 轮询与生命周期（单一可取消状态机，防并发重叠）

- ViewModel 内持有 `SupervisorJob` 作用域 + **唯一** `private var pollingJob: Job?`；
  **仅通过幂等 `restart(source)` 启动/重启**：
  ```kotlin
  fun restart() {
      pollingJob?.cancel()            // 取消旧协程；OkHttp Call 随协程取消
      pollingJob = viewModelScope.launch {
          while (isActive) {
              val delayMs = pollOnce() // 内部阻塞调用需可取消（suspendCancellable/回调）
              if (!isActive) break
              delay(delayMs)
          }
      }
  }
  ```
- **串行**：同一时刻最多 1 个在途请求；`delay(nextInterval)` 在上一轮完全结束后计时
  （禁止固定 2 s 轮询与 3 s 超时叠加）；
- **间隔**：成功 2 s；失败退避 `2 → 4 → 8 → 30 s`，成功后重置 2 s；
- **触发源统一调用幂等 `restart()`**：
  - 生命周期 `STARTED`：重启并立即请求；`STOPPED`（退后台/灭屏）：取消 `pollingJob` 并关闭 OkHttp Call；
  - 网络恢复（`ConnectivityManager.NetworkCallback.onAvailable`）：立即 `restart()`（**优先于退避**，清除当前退避状态）；
  - 地址修改：校验通过 → 保存 → `restart()`；
  - 阈值修改：不重启轮询，仅触发状态机立即重估；
- **取消语义**：OkHttp 请求用 `suspendCancellableCoroutine` 包装并在取消时调用 `call.cancel()`，
  确保旧请求不会在切换地址/网络后回写状态（协程取消后不更新 UiState）；并发触发 `restart()` 串行在
  主线程/ViewModel 作用域内执行，旧 Job 取消后新 Job 启动，保证始终只有一个轮询循环存活。

## 7. 里程碑与验收

| 阶段 | 任务 | 验收标准 |
|---|---|---|
| **M0 骨架与安全基线** | `android/` Gradle + Compose 工程（`libs.versions.toml` + Wrapper 锁定）；`TelemetryModels/Client`；主页数值区；`network_security_config` 静态白名单（`.local` + 显式 IP）；结构化 `Endpoint` 校验（仅 http/80、无重定向/代理/凭据）；CI workflow 产出 **`assembleRelease` 签名 APK** 并校验证书指纹/包名/versionCode | CI 构建成功、打印并校验签名证书指纹/包名/versionCode；手机侧载后同 Wi-Fi 打开 1–2 s 内显示温湿度/气压；非白名单/带路径/畸形端口/公网地址被拒绝 |
| **M1 稳定态与轮询** | `SupervisorJob` + 唯一 `pollingJob` 幂等 `restart()`；串行轮询 + 指数退避（2→4→8→30 s）；断线/陈旧状态；`STOPPED` 取消 OkHttp Call；`STARTED`/网络 `onAvailable`/地址修改均 `restart()`；设置页改地址存 `SharedPreferences` | ESP32 断电显示断开/陈旧并按退避重试；恢复后 2 s 内回到正常；`null` 字段显示 `--`；无并发重叠请求（日志/单测验证）；取消后旧请求不回写状态 |
| **M2 曲线** | `HistoryBuffer` 600 点（按 `uptime_ms`、`uptime_ms` 回退/重启断点、长期断线 ≥3 次失败断点、字段独立有效位）+ `HistoryChart` Canvas + 阈值虚线 + 曲线切换 | 曲线随轮询滚动刷新；设备重启/断线恢复后出现断点不连线；无效字段正确断开；满 600 点覆盖最旧 |
| **M3 提醒** | 高/低温独立状态机、回差 0.5℃、独立冷却 5 分钟（`elapsedRealtime`）、阈值范围/交叉校验（`high-low ≥1.0℃`）、无效/陈旧不改状态、改阈值立即重估、`AlertNotifier` + 横幅 + JVM 单元测试 | 阈值设到当前温度以下可触发通知与横幅；回差/冷却/无效样本/陈旧样本/阈值冲突（low≥high 或间距<1℃）均单测覆盖；冲突保存被拒且保留旧配置；回落解除；拒绝通知权限仍显示横幅 |
| **M4 发现与发布** | `NsdDiscovery`（`_http._tcp.` + MulticastLock best-effort）+ 回退手输；固定 release keystore（GitHub Secret，缺失/指纹不符则 CI 失败）；`app-v*` tag 发布 Release（已签名 Release APK + `SHA256SUMS.txt` + 说明）；CI 版本门禁（比上一 Release 校验 versionCode 递增、versionName 变化、tag 与 versionName 一致） | 默认地址失败时可一键发现或手输恢复；Release 页面可直接下载安装；同签名 + versionCode 递增可覆盖安装；漏增 versionCode 的发布 CI 失败；密钥恢复流程演练通过；文末真机验收项通过 |

工作量预估：M0–M4 约 3–4 天开发 + 真机联调（含网络安全配置、签名密钥管理与版本门禁、通知渠道、
轮询取消状态机、多厂商 mDNS/DHCP 换址、通知权限拒绝、后台恢复、APK 更新签名与不同 Android 版本），
不含固件改动。

## 8. 验收清单（总）

1. 手机允许未知来源安装，安装后同一 Wi-Fi 打开 1–2 s 内出温湿度/气压；
2. ESP32 断电/恢复：App 显示“断开/数据陈旧”，恢复后自动继续，不崩溃；
3. 温度阈值设到当前温度以下能收到系统通知且横幅出现；回落后解除；重复提醒遵守冷却；
   拒绝通知权限时仅横幅；`th_valid=false`/`th_age_ms>5000` 不触发；
4. 阈值校验：`low ≥ high` 或 `high - low < 1.0℃` 或超出 `[-40, 85]℃` 的保存被拒绝、保留旧配置并提示；
   合法保存后用最近有效温度立即重估；
5. 曲线持续更新、超过 600 点自动滚动，`pressure_kpa:null` 不显示错值；设备重启（`uptime_ms` 回退）与
   长期断线（≥3 次失败）恢复后均出现断点不连线；
6. 退后台停止轮询（省电预期）、回前台立即一轮恢复；网络恢复立即重试并优先于退避；取消后无旧请求回写；
7. CI 每次 push 构建 Release APK（Artifact）；发布 tag 生成 GitHub Release（签名 Release APK + SHA256SUMS）；
   签名证书指纹 == Secret 期望值、包名固定、versionCode 单调递增、versionName 变化且 tag 一致；
   同签名可覆盖安装升级；
8. 自动发现：同一局域网可发现 `esp32s3-env-*` 服务并回填地址；Discovery 失败（AP 隔离/来宾 Wi-Fi/
   移动数据）有明确提示且可手输恢复；
9. 安全校验：非白名单地址（公网域名/IP、file://、含路径/查询/用户名密码、畸形端口、非 80 端口）被拒绝；
   重定向禁用、代理禁用；
10. 密钥管理：离线备份可恢复；keystore/密码不入库不入日志；缺 Secret CI 失败；证书指纹记录在文档；
11. 真机覆盖：至少 2 种 Android 版本或厂商机型（前台/后台切换、断网重连、通知权限拒绝/允许、升级安装）。

## 9. 默认参数

| 参数 | 默认值 | 备注 |
|---|---|---|
| 轮询周期 | 2 s（串行，成功后计时） | 失败退避 2→4→8→30 s，成功后重置；`STOPPED`/网络恢复/改地址走 `restart()` |
| 高温阈值 | 30.0 ℃ | 设置页可改；范围 `[-40,85]℃` |
| 低温阈值 | 5.0 ℃ | 设置页可改；范围 `[-40,85]℃` |
| 阈值校验 | `high - low ≥ 1.0 ℃`（2×回差） | 不合法拒保存、保留旧配置 |
| 回差 | 0.5 ℃ | 固定（后续可调） |
| 通知冷却 | 5 分钟/方向，独立计时 | `elapsedRealtime` 单调时钟 |
| 历史点数 | 600（≈20 min） | 内存环形缓冲，按 `uptime_ms` + 长期断线断点 |
| 默认主机 | `esp32s3-env-5bf8.local` | 结构化端点 http/80；NSC 静态白名单含 `.local` 与 `192.168.1.5` |
| 签名 | 固定 release keystore（GitHub Secret，缺失/指纹不符 fail-closed） | 密钥离线双备份、泄露换 applicationId；不用 debug key |
| 发布构建 | `assembleRelease`（签名 Release APK） | CI 门禁比上一 Release 校验 versionCode/versionName/tag/证书/包名 |
| 版本 | `versionCode` 每次发布 +1，`versionName` 语义化 | `libs.versions.toml` + Gradle Wrapper 锁定 |
| 后台提醒 | 不做（仅前台） | 如需要列为 v2 前台服务 |

## 10. 明确不做（v1 边界）

- 不改 ESP32 固件与 `/api/sensor` 协议；
- 不做登录、加密、证书、VPN、外网穿透；
- 不做多设备管理、历史数据持久化、云同步、iOS 客户端；
- 不做应用商店发布（仅固定 keystore 签名后 GitHub Release 侧载）。
