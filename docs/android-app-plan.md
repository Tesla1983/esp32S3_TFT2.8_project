# Android 环境遥测 App 开发方案（v6 规划，待审计后动工）

> 状态：**M0 已通过（用户 2027-01-03 上机测试通过），M1 已实施（真机验收待执行）**——
> 仓库已有 `android/`（Gradle Wrapper + Compose 工程、严格解析、三路分流、NSC 静态白名单、
> 居中界面/日期时钟/七天双象限曲线、固定 debug 签名、desired-state reconcile actor、
> 设置页与前台网络恢复、24 项 JVM 单测）、`.github/workflows/android-m0.yml`
> （`dev-debug` 构建/单测/lint/签名指纹核验，Artifact 前缀 `app-m1-`）、
> `android/acceptance/M0.md` 与 `android/acceptance/M1.md`；
> **尚无 M2–M4 代码、release 签名配置、`.github/workflows/android-app.yml`、
> `tools/check_android_release_gate.py`**。
> ⚠️ M1 验收项为**待真机验证目标**；CI 绿灯不能替代真机验收。
> 修订记录：
> - v2：补齐网络安全白名单、固定签名/版本号、Release 分发、串行轮询+退避、阈值状态机、曲线断点、
>   工具链锁定与真机验收项。
> - v3：补充签名密钥全生命周期与 Release 构建要求；IP 白名单静态 NSC 边界；阈值范围/交叉校验；
>   轮询取消状态机；曲线断点；CI 版本门禁；结构化端点校验与端口/代理限制。
> - v4：解决 mDNS 发现 IP 与静态 NSC 冲突；去“吊销”表述；区分 PR/push 与 tag 发布；
>   阈值边界与改阈值通知规则；曲线断线改“无有效样本时长”；轮询 actor + epoch。
> - v5：M0 独立交付门槛；dev 包 `applicationIdSuffix=".dev"`；Stop/Restart actor；严格 JSON 解析；
>   mDNS TXT `host=` 与真机门槛；发布门禁扩展；工期 5–8 天。
> - v6 初版（2027-01-02，审计五轮）：修正发布 tag 门禁（tag 触发时已存在，改为“同名 Release 不存在 +
>   不可变 tag 规则 + 查询全部 Release 分页 + 失败 fail-closed”）；`workflow_dispatch` 仅 dry-run；
>   明确 dev/release `SharedPreferences` 不共享；mDNS TXT 标明固件未落地、≥2 台真机验证；
>   JSON 解析独立模型层 `ParseResult`；轮询 actor 改 desired-state reconcile（Stop 最高优先）；
>   发布门禁脚本离线自测；M0 真机验收补断电重连。
> - **v6 收敛版（2027-01-02，审计六轮）**：发布门禁改「不可变 Release 资产 + 仓库独立清单」双写与
>   SHA256 交叉校验，删除 Release body 文本标记备选；统一 API 认证口径与分页到末页判据；明确 actor
>   两阶段初始化与状态独占，并改用保序事件通道消除 `CONFLATED` 覆盖 Stop 风险；
>   `Disconnected/Retrying`、`ProtocolInvalid/Stale`、单字段陈旧三路分流；
>   补固件 mDNS TXT 安全接入与验收细节（v1 默认不改固件）；收窄 M0–M4 阶段边界与阶段版本门槛。
> 背景：ESP32-S3 正式固件已默认开启 HTTP 只读遥测（`APP_HTTP_TELEMETRY=1`），mDNS 主机名
> `esp32s3-env-<MAC末4位>`（本机 `esp32s3-env-5bf8.local`），接口 `GET /api/sensor` 已上线，
> 手机浏览器同 Wi-Fi 可直接访问。本 App 为同一接口的原生 Android 客户端，**v1 固件无需改动**
> （mDNS TXT `host=` 为未来可选固件增强，不在 v1 范围，见 §6.1）。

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
- **构建类型与 CI 分工（PR/push 与正式发布门槛分离）**：
  - **包名隔离**：release 固定 `applicationId = "com.tesla.envtelemetry"`；debug buildType 设
    `applicationIdSuffix = ".dev"`、`versionNameSuffix = "-dev"`（dev 包为 `com.tesla.envtelemetry.dev`）。
    这样 dev 包（debug key 签名）与正式包（release key 签名）可**在同一手机共存**，不会因签名/包名冲突
    导致无法切换，也不会误覆盖正式版数据；**注意：不同 applicationId 的 `SharedPreferences` 独立，
    两包不共享主机地址/阈值/曲线设置**，须各自配置，界面应标注 dev/正式版本；
  - **普通 push / PR（非发布）**：`./gradlew assembleDebug`（`applicationIdSuffix=.dev`，debug key 签名），
    Artifact 文件名明确带 `dev-debug-<shortsha>` 前缀并标明包名 `.dev`，**不是正式侧载包**；
    不需要 release Secret，外部 PR/fork 也能构建并通过单测/lint（fork PR 拿不到 Secrets 是 GitHub 默认行为）；
    **dev/debug 固定签名（覆盖安装修复）**：使用仓库内公开的 debug-only 测试密钥 `android/app/debug.keystore`
    （标准公开 debug alias/口令，证书 SHA-256 `bc2e96e99d57e7772dc90d38f4c37577a011acb4887b3aab4ccb1ee9897f2d09`），
    CI 用 `apksigner` 核验指纹，保证任意 CI 构建的 `.dev` 包签名一致、可直接覆盖安装；该密钥**仅用于 debug，
    绝不用于 release**；首次从 CI 临时 key 迁移时，手机上旧的 `.dev` 包需卸载一次；
  - **正式发布（仅 `push` 到 `refs/tags/app-v*`）**：必须配置 release 签名 Secrets（缺失即 fail-closed 失败），
    执行 `./gradlew assembleRelease` 产出**已签名 Release APK**；
    **`workflow_dispatch` 仅用于 dry-run 预演**（构建 dev/候选包、上传标 `dry-run` 的 Artifact，不创建 Release、
    不发布正式包），不再提供手动输入 tag 或选择旧提交发布正式版的入口；
  - `debuggable=false`；v1 可暂不开 R8 混淆（`isMinifyEnabled=false`，避免 OkHttp/协程反射问题），
    后续如开启须配齐 keep 规则并回归。
- **Release 签名（fail-closed，仅正式发布路径）**：固定 release keystore（PKCS12，Base64 存 GitHub Secret
  `ANDROID_KEYSTORE_B64`，密码/别名/key 密码分别存 `ANDROID_KEYSTORE_PASSWORD` /
  `ANDROID_KEY_ALIAS` / `ANDROID_KEY_PASSWORD`，期望证书指纹存 `ANDROID_CERT_SHA256`）。
  tag 发布时 Secret 任一缺失或证书指纹不符 ⇒ CI 直接失败，绝不回退默认 debug key。
  CI 用 `apksigner verify --print-certs` 校验证书 SHA-256 指纹、用 `aapt dump badging`/`apkanalyzer`
  校验包名 `com.tesla.envtelemetry` 与 `versionCode`/`versionName`。
- **签名密钥生命周期（离线管理，不随仓库传播）**：
  - 生成：本机离线 `keytool -genkeypair`（RSA 2048，有效期 ≥ 25 年/9125 天，alias 固定如
    `envtelemetry-release`），仅生成一次；证书 SHA-256 指纹、有效期、alias、包名记录在本文件/CI
    校验清单与密码管理器中（指纹非秘密可入库，私钥/密码绝不入库、不入日志）。
  - 备份：keystore 文件 + 密码 + alias + 指纹清单离线加密备份 **至少 2 份**（不同物理介质），
    记录恢复流程（恢复 keystore → Base64 填入 GitHub Secret → CI `apksigner` 指纹校验通过 → 构建验证）。
  - **Android 无 APK 证书“吊销”机制**：证书一经用于签名无法远程作废已安装的旧包；本文不使用“吊销”表述。
  - 正常运行不轮换密钥（轮换会让同包名旧版无法覆盖更新）。
  - 密钥丢失：无法为同 `applicationId` 签发可覆盖更新包；发布公告说明**只能卸载旧版重装**。
  - 密钥泄露：立即停止旧 `applicationId` 的发布并公告；新建 `applicationId`（如
    `com.tesla.envtelemetry2`）作为新应用标识，配新 keystore 与 GitHub Secret；**新包名不继承旧版
    数据/设置**（本 App 仅 SharedPreferences 的主机地址/阈值/曲线开关，需用户重新设置），发布迁移说明。
  - 每次正式构建校验：证书指纹 == Secret 期望值；包名固定；`versionCode` 单调递增。
- **分发**：
  - push / PR：上传 **dev/debug** Artifact 供开发验证（文件名含 `dev` 标识、短 commit 与 SHA256）；
  - 发布（仅 `push` tag `app-v*`）：创建 GitHub Release，上传**已签名 Release APK**、`SHA256SUMS.txt`、
    `release-meta.json`（含 `versionCode`/`versionName`/`tag`/`commit`/`certSha256`/`packageName`）与版本说明；
    `workflow_dispatch` 只做 dry-run（标 `dry-run` 产物，不建 Release）；
  - **发布门禁（CI 自动，独立脚本 + 离线自测）**：
    1. 仅在 `github.ref_type == tag` 且 `github.ref_name` 匹配 `^app-v` 时进入正式发布；`tag` 在触发时已存在，
       **不再检查“tag 不存在”**（v5 错误）；校验 tag 指向的 commit == `github.sha`；
    2. **统一认证口径与分页终态**：门禁脚本全部 GitHub API 请求复用同一个 `GITHUB_TOKEN` 封装，
       查询环节最小权限 `contents: read`（创建 Release / 清单记账所需的 `contents: write` 仅在发布步骤
       单独显式声明），**禁止回退未认证匿名查询**；同名 Release 查询与全量 Release 列表走同一封装；
       分页 `per_page=100` 逐页遍历，**确认 `Link` 无 `rel="next"` 到达最后一页后才继续判断**；
       403/429/5xx/网络错误/分页截断 ⇒ **fail-closed**，不执行任何降级查询；
    3. **双写元数据 + SHA256 交叉校验（消除历史资产竞态）**：
       - 唯一机器可读元数据为不可变 GitHub Release 资产 `release-meta.json`（字段
         `versionCode/versionName/tag/commit/certSha256/packageName`），**不接受 Release body 文本标记**
         （v6 初版备选已删除）；已发布 Release 启用 immutability，资产写入后不允许修改/删除/替换；
       - 同版本元数据同步写入仓库内独立清单 `android/release-manifest.json`（按 tag 键控、仅追加、
         受默认分支保护；条目含 `metaSha256` = 对应 Release 资产字节 SHA256 与上述字段）。
         清单为发布后记账（tag 工作流门禁通过后追加提交，或维护者 PR 同步）；**记账失败标记发布未完成，
         下一次发布门禁 fail-closed 直到补齐**；
       - 门禁执行时：全分页列出全部正式 `app-v*` Release（`draft=false && prerelease=false`），
         逐个下载其 `release-meta.json` 资产并计算 SHA256，与仓库清单同 tag 条目的 `metaSha256` 交叉校验；
         要求 `set(清单 tag) == set(API 正式 Release tag)`，且每个资产均为合法 JSON、字段完整、
         资产 URL 查询成功、SHA256 一致；**任一历史 Release 缺资产/缺清单条目/格式错/URL 查询失败/
         SHA 不符/集合不等 ⇒ fail-closed**（需人工补录一次，不静默跳过）；
       - 由校验通过的元数据取 `max(versionCode)`，要求 `NEW_VERSION_CODE > max(所有已发布正式 Release 的
         versionCode)`、`NEW_VERSION_NAME != 已有`、tag 与 `versionName` 一致；
    4. 同名 Release 已存在 ⇒ 失败（防 rerun/重复发布）；
    5. 校验 APK 的 `apksigner` 证书 SHA-256 == `ANDROID_CERT_SHA256`、包名 == `com.tesla.envtelemetry`、
       `versionCode`/`versionName` 与 `gradle.properties` 及 tag 一致；
    6. **防删后重建同名 tag**：GitHub API 无法证明“历史从未删除过同名 tag”；要求仓库设置
       **tag 保护规则集（禁止删除/更新 `app-v*` tag）并启用 Release immutability**（一次性仓库配置，记录在案），
       workflow 层再加同名 Release 已存在即失败 + rerun 幂等保护；
    7. 离线自测（`tools/check_android_release_gate.py --selftest`，纳入 CI `tool-selftest`）覆盖：
       空列表（无历史 Release）、同名 Release 已存在/重复 tag、截断分页（未到末页）、403/429 限流与网络错误、
       versionCode 相同或下降、versionName 未变、tag 与 versionName 不一致、tag 提交与构建 SHA 不一致、
       证书指纹错误、包名不符、历史 Release 缺 meta 资产、仓库清单缺条目或集合不等、meta JSON 格式错、
       资产 SHA256 不符等负例；门禁脚本本身需复用该自测逻辑跑 CI；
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

解析规则（严格但容错，**不做字符串数字隐式转换**）：
- 顶层必须是 JSON object；`v` 必须为整数 `1`，`uptime_ms` 必须为非负整数；否则整条响应判为
  `InvalidProtocol`（**协议异常 ≠ 网络断线**，保留旧值、按轮询节奏自动重试，
  **不更新曲线与阈值状态机**，见 §6.6）；
- `th_valid` / `pressure_valid` 必须为 JSON boolean；缺失、非 boolean 或 `false` 时对应数值一律输出 `null`；
- 温度/湿度：仅当 `th_valid == true` 且值为 JSON number 且 `isFinite()` 时有效；缺失、`null`、字符串、
  非数字、`NaN`/`Infinity`（解析后非有限）⇒ `null`（显示 `--`）；`-0.0` 规范化为 `+0.0`；
  整数溢出（超出可表示范围导致解析异常或饱和为非有限）⇒ 视为无效；
- 气压：仅当 `pressure_valid == true` 且 `pressure_kpa` 为有限 JSON number 时有效，否则 `null`；
- 年龄字段：`th_age_ms` / `pressure_age_ms` 必须为有限非负整数才参与新鲜度判定；
  缺失或非法时视为**陈旧**（`age=null`），且不进入阈值引擎；
- 缺少关键有效位/年龄字段但 JSON 结构合法 ⇒ 解析“成功但数据不可信”，标记陈旧（`th_stale/p_stale=true`），
  `th_valid=false` 或陈旧样本不改变阈值状态机、不触发通知；
- 新鲜度：`th_valid && th_age_ms != null && th_age_ms <= 5000` 才算新鲜的温湿度样本；
  气压同理（`pressure_age_ms <= 5000`）；超时为陈旧但仍可入曲线（标陈旧，见 §6.3）；
- 网络异常、HTTP 非 200/顶层协议无效、单字段缺失或陈旧**按 §6.6 三路分流**，不得混为同一种“断开/陈旧”。
- **独立解析模型层（`TelemetryParser.kt`，不混入网络/UI）**：
  ```kotlin
  sealed interface ParseResult {
      data class Valid(val sample: TelemetrySample) : ParseResult      // 可信样本
      data class Stale(val sample: TelemetrySample) : ParseResult      // 结构合法但字段缺失/无效/陈旧
      data object InvalidProtocol : ParseResult                       // v/uptime_ms 等顶层协议错误
  }
  ```
  顶层 `v != 1`、`uptime_ms` 缺失/非整数/负数/溢出（如 `1e309`、大整数字符串）⇒ `InvalidProtocol`；
  单个数值字段字符串数字、`NaN`/`Infinity`、`1e309`、`-0.0` 等 ⇒ 映射 `null` 或 `Stale`，不做隐式字符串转换；
  解析器为纯函数，单元测试覆盖固件真实响应文本与异常文本（`tests` 列表见 M0）。

## 4. 界面设计

视觉沿用网页绿光终端风：背景 `#07140b`、主文字 `#5dff8a`、次文字 `#2c9a52`、`Monospace` 等宽字体。

### 4.1 主页

- 顶栏：`ESP32-S3 环境遥测` + 连接状态（`已连接` / `重试中` / `协议异常` / `数据陈旧`）+ 右上角设置入口。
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
- `自动发现（mDNS）` 按钮：`NsdManager` 扫描 `_http._tcp.`，列出候选服务（服务实例名/解析地址仅展示）；点击只回填固件 mDNS 主机名（如 `esp32s3-env-5bf8.local`），**不回填任意解析 IP**；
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
                                         ├─ TelemetryParser → ParseResult + §6.6 三路分流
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
- **发现不把解析 IP 写入 Endpoint（解决 NSC 冲突）**：`NsdManager` 发现的 `InetAddress`
  通常是 DHCP 分配的当前 IP（未必是 NSC 白名单中的 `192.168.1.5`），若直接用它发 HTTP 会被
  `network_security_config` 拒绝。因此自动发现只做“查找/确认在线与展示”，点击使用**只回填
  `.local` 主机名**，绝不回填 IP；
  - 主机名来源优先级：① 固件 mDNS TXT 记录 `host=<完整主机名>.local`（**当前未落地，v1 不启用**；
    未来固件按本小节末尾安全接入并真机验收后才优先解析并校验）；
    ② `NsdServiceInfo.host`/`hostAddresses` 的 `hostName`（仅当 `endsWith(".local")` 且通过 §6.4 校验；
    注意 Android 上 `InetAddress.hostName` 常直接返回 IP 字面量，不能盲信）；③ TXT 缺失时，
    仅当发现服务实例名匹配本固件格式时可推导预期主机名模式 `esp32s3-env-[0-9a-f]{4}.local`
    （经 §6.4 校验并在真机验证 OkHttp 能按该名解析）；否则回落应用配置/默认 `.local` 主机名由用户确认；
    ④ 不把 `serviceName`（`"ESP32-S3 Env Telemetry"` 是实例名，不是主机名）当主机名；
  - 发现列表可展示解析 IP 供人工排障，但不作为请求目标、不写入默认地址池；
  - **真机验证门槛**：**当前固件尚未提供 mDNS TXT `host=` 记录**（现固件 `mdns_service_add` 无 TXT）；
    M4 前必须在**至少 2 台不同 Android 版本/厂商真机**上实测 `NsdManager` 发现、系统 DNS 与 OkHttp
    能否解析 `esp32s3-env-[0-9a-f]{4}.local`；通过后才启用模式推导回填，否则只保留“默认/手输 `.local`
    主机名 + 白名单 IP”路径；若厂商 ROM 无法解析 `.local`，界面提示并回退静态 NSC 白名单内的手输 IP
    （不自动用发现 IP）；
  - 可选手输 IP 仅作静态白名单内的兜底（见下），DHCP 固定分配是便利项而非发现前置要求；
- **组播锁**：Manifest 声明 `CHANGE_WIFI_MULTICAST_STATE`；发现期间按需获取
  `WifiManager.MulticastLock`（`try/finally` 保证释放，发现超时 5 s 自动停并释放）。
  说明：`NsdManager` 本身由系统 mDNS 服务执行，通常无需组播锁；但部分厂商 ROM/组播受限
  场景需要它，作为兼容性措施启用；
- **失败降级**：手机使用移动数据、连接到来宾 Wi-Fi/AP 隔离/组播被禁的网络时发现必然失败；
  若机型系统 DNS 也无法解析 `.local`，界面提示原因并允许输入 NSC 白名单内的 IP；
  `NsdManager` 只作辅助，不阻塞打开即看；
- 地址持久化，下次打开直接连接上次成功的主机；失败时提示并可回退手动输入；
- **主机名校验（App 层）**：仅接受 `http` scheme、端口固定 80、禁止路径/查询/片段/用户信息；
  主机必须是 `*.local`（label `[a-z0-9-]`，≤63 字符）或私有 IPv4（`10/8`、`172.16/12`、
  `192.168/16`、`169.254/16`），拒绝公网域名、畸形端口与 `file://`/`content://` 等；输入规范化后再拼 `/api/sensor`；
- **手动 IP 白名单边界**：Android NSC 为编译期静态资源，**无法运行时动态生成**；手输 IP 仅允许
  NSC 中显式列出的地址（默认 `192.168.1.5`，建议路由器给板卡做 DHCP 固定分配）。DHCP 换 IP 后
  使用 `.local` 访问，或重新构建更新 NSC 白名单；App 保存“最近成功地址”仅作界面便利，不绕过白名单；
- **固件 TXT 状态（未落地，v1 默认不改固件）**：当前固件 `_http._tcp` 服务未带 TXT `host=` 记录；
  若未来要采用“TXT 主机名优先”，需**单独固件提交**（不改 `/api/sensor` JSON 协议）安全接入：

  ```c
  const char *txt[] = { "host=esp32s3-env-xxxx.local" };  // 仅主机名，禁 IP/MAC/凭据
  mdns_service_add(NULL, "_http", "_tcp", 80, txt, sizeof(txt) / sizeof(txt[0]));
  ```

  - TXT 值须与 `mdns_hostname_set()` 的主机名一致，仅含 `host=<完整主机名>.local` 一项，
    不包含 IP、MAC、设备唯一标识或凭据；
  - 固件启动日志打印 mDNS 主机名与 TXT 登记结果（失败仅告警回退），改后重编烧录并核对 ELF SHA256；
  - **启用门槛**：≥2 台不同 Android 版本/厂商真机实测 `NsdManager` 读到 TXT 且用该主机名成功请求
    `/api/sensor`（保留机型、日志与请求证据）后，App 才启用“TXT 主机名优先”；未落地前 App 不假设
    TXT 存在，按上述“`.local` 主机名（真机验证后）/白名单 IP”回退工作。

### 6.2 阈值提醒（每方向独立状态机）

- 高温、低温**各自独立**状态机，`NORMAL ↔ ACTIVE`，边界严格定义：
  - 高温：`ACTIVE` 条件 `temperature_c > high`；解除条件 `temperature_c <= high - 0.5`
    （`T == high` 不进入 ACTIVE；`T == high - 0.5` 即解除）；
  - 低温：`ACTIVE` 条件 `temperature_c < low`；解除条件 `temperature_c >= low + 0.5`
    （`T == low` 不进入 ACTIVE；`T == low + 0.5` 即解除）；
  - 进入条件均要求 `th_valid==true` 且 `th_age_ms ≤ 5000`；
  - `ACTIVE → ACTIVE`：持续越界期间按该方向独立的冷却间隔（5 分钟）决定是否再次通知；
- **冷却计时使用 `SystemClock.elapsedRealtime()`**（单调时钟，不受手机改时间/时区/NTP 影响）；
  高低温冷却互不影响；解除后再次越界立即触发；
- `th_valid==false`、数据陈旧（`th_age_ms > 5000`）、连接断开：**不改变报警状态，不触发新通知**
  （数值保持但标陈旧）；
- **阈值输入校验**：保存前要求 `high/low ∈ [-40, 85] ℃`、`high ≥ low` 且 `high - low ≥ 1.0 ℃`
  （= 2×回差 `0.5 ℃`，避免高低温回差区间重叠、防止同时进入 ACTIVE/来回抖动）；校验失败保留旧配置并显示错误，
  不落盘不重估；
- **阈值修改后的状态重估与通知规则**：校验通过并保存后，用最近一次有效温度（`th_valid` 且未陈旧）
  同时重估高、低两个状态机：
  - `NORMAL → ACTIVE`（阈值变更导致新越界）：视为新触发，横幅立即显示；通知受该方向冷却约束
    （冷却已到期才发系统通知，未到期不重复发，但状态仍为 ACTIVE）；
  - `ACTIVE → ACTIVE`（仍越界）：不重新通知、不重置冷却计时；
  - `ACTIVE → NORMAL`（新阈值不再越界）：解除横幅/状态，不通知；
  - `NORMAL → NORMAL`：无变化；若最近温度无效/陈旧，则只保存阈值、不改变状态机；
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
  2. 设备重启/回绕：`uptime_ms < 上一点 uptime_ms` ⇒ 判定重启/回绕，重置横轴基线并插入断点；
     `uptime_ms == 上一点` 单次相等按“重复采样抖动”容错（该样本不入曲线、**不立即断线**），
     **连续 ≥2 次相等**才判定异常并插入断点（避免误判正常采样抖动）；
  3. 长期断线：记录最近一次**成功有效样本时刻**（`elapsedRealtime`）与连续失败次数；
     恢复后若距上次成功样本 **超过 10 s**（`> 10000 ms`，用单调时间判定，不用“失败 3 次”近似，
     因为退避后 3 次耗时可能 2+4+8 s 以上且不固定）⇒ 插入断点；`≤10 s` 恢复保持连续；
  4. 字段无效：按字段独立判断（温湿度一组按 `th_valid`、气压按 `pressure_valid`），无效段断开；
- **关于 `boot_id`**：给固件新增随机启动标识需改 `/api/sensor` 协议，**v1 不改固件**；
  客户端以“`uptime_ms` 回退 / 连续相等 + 无有效样本 >10 s”共同判定断点；如未来固件新增
  `boot_id` 可选字段，优先用它判定重启（向后兼容）；
- 环形缓冲默认 600 点（2 s 间隔 ≈ 20 分钟），满后覆盖最旧；**仅内存，重启 App 清空，不落盘**；
- Canvas 折线：纵轴自适应范围（含阈值线）；温度/湿度/气压可切换或同屏；
- **M0 已落地扩展（用户确认，与 M2 600 点内存曲线独立）**：底部「七天温湿度双象限曲线」
  （上象限温度 ℃、下象限湿度 %，网格刻度 + 7 天横轴 + 图例）。数据来自 `DailyAggregator` /
  `SharedPrefsDailyStore`：仅 `ParseResult.Valid` 且温湿度新鲜的样本按设备本地日期累计日均值，
  `SharedPreferences` 单键 JSON 落盘（损坏即清空重建），只保留最近 7 天，缺天输出 `null`
  断点不连线；首次安装仅当天一个点，随天数累积成完整七天曲线。此存储不含原始采样、气压或凭据，
  不改变 `/api/sensor` 协议与 M0 已冻结的解析/轮询/安全契约。曲线采用**固定量程**：
  上象限温度 `0–45 ℃`（刻度 0/15/30/45，覆盖高温 40 ℃）、下象限湿度 `0–100 %`
  （刻度 0/50/100，网格 0/25/50/75/100，覆盖接近 99 % 的高湿），X 轴固定 7 天日期；
  温度曲线 `#5DFF8A`、湿度曲线 `#FFD54F`（黄色），超界值钳制到边界不越框，缺天断线不连线。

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

### 6.5 轮询与生命周期（desired-state reconcile 单一 actor）

- **两阶段初始化（明确首次运行状态，首次 STARTED 前不得启动轮询）**：
  ```kotlin
  // 阶段 1：actor 启动，仅初始化状态，不发任何请求
  private var lifecycleWanted = false     // STARTED=true / STOPPED=false（Stop 最高优先）
  private var endpointEpoch = 0L          // 地址修改时 +1
  private var backoffResetEpoch = 0L      // 网络恢复时 +1（清除当前退避）
  private var pollingJob: Job? = null
  private var runningEndpoint = -1L
  private var runningBackoff = -1L
  private var epoch = 0L
  private sealed interface ReconcileEvent {
      data class LifecycleChanged(val wanted: Boolean) : ReconcileEvent
      data object EndpointChanged : ReconcileEvent
      data object BackoffReset : ReconcileEvent
  }
  private val events = Channel<ReconcileEvent>(Channel.UNLIMITED)  // 保序，不丢 Stop

  // 阶段 2：actor 启动时若 lifecycle.currentState.isAtLeast(STARTED)，
  // 发送 events.trySend(LifecycleChanged(true)) 触发一次 Restart；
  // 否则 lifecycleWanted 保持 false，等待首次 ON_START 发送 LifecycleChanged(true)，
  // 首次进入 STARTED 前 reconcile() 直接返回，绝不启动轮询。
  ```
- **单 actor 独占状态**：`pollingJob`、`lifecycleWanted`、`endpointEpoch`、`backoffResetEpoch`、`epoch`
  **仅由唯一 actor 协程读写**；生命周期/网络/设置回调只发送 `ReconcileEvent`，**禁止外部直接改写
  期望状态或 epoch**（消除跨线程可见性与 Stop/Restart 竞态）；事件通道用 `UNLIMITED` 保序入队，
  actor 逐事件 `apply(e)` 后调用幂等 `reconcile()`（**取代 v6 初版 `CONFLATED` 只唤醒，避免中间
  Stop 事件被后续唤醒覆盖**）：
  ```kotlin
  // viewModelScope.launch { for (e in events) { apply(e); reconcile() } }
  private suspend fun reconcile() {
      if (!lifecycleWanted) {             // Stop 最高优先：无论排队顺序如何都先停
          pollingJob?.cancelAndJoin(); pollingJob = null; epoch++; return
      }
      val needRestart = pollingJob == null ||
          runningEndpoint != endpointEpoch || runningBackoff != backoffResetEpoch
      if (needRestart) {
          pollingJob?.cancelAndJoin()
          val myEpoch = ++epoch
          runningEndpoint = endpointEpoch
          runningBackoff = backoffResetEpoch
          pollingJob = viewModelScope.launch { pollLoop(myEpoch) }
      }
  }
  ```
- **原子性**：生命周期 `STOPPED` ⇒ actor 置 `lifecycleWanted=false`，执行 `cancelAndJoin` + `epoch++` +
  置空，旧网络回调/旧结果无法在停止后重启或回写；网络 `onAvailable` 仅在前台
  （`currentState >= STARTED`）时发 `BackoffReset` 使 actor `backoffResetEpoch++` 并唤醒；
- **合并语义**：事件保序入队且不丢 `Stop`，`reconcile()` 按最新 `lifecycleWanted`/`endpointEpoch`/
  `backoffResetEpoch` 计算“应运行/应重启/应停止”且幂等（无变化不重启），因此连续 Restart/Stop
  不会丢 Stop 语义、也不会产生重叠请求；
- **网络恢复优先**：`backoffResetEpoch` 变化触发重启并重置退避，优先于当前退避等待；
- **旧请求隔离**：`pollLoop`/OkHttp 请求绑定 `myEpoch`，仅当 `myEpoch == epoch && isActive &&
  lifecycleWanted` 才允许更新 UI/缓存/状态机；`cancelAndJoin` 时用 `suspendCancellableCoroutine`
  调 `call.cancel()` 取消旧请求；
- **串行**：同一时刻最多 1 个在途请求；`delay(nextInterval)` 在上一轮完全结束后计时
  （禁止固定 2 s 轮询与 3 s 超时叠加）；
- **间隔**：成功 2 s；失败退避 `2 → 4 → 8 → 30 s`，成功后重置 2 s；
- **触发源**：生命周期 `STARTED`/`STOPPED` 发 `LifecycleChanged`；网络 `onAvailable`（前台）发
  `BackoffReset`；地址修改（校验通过并保存）发 `EndpointChanged`；阈值修改 → 不重启轮询，
  仅触发状态机立即重估。

### 6.6 网络断开 / 协议无效 / 字段陈旧三路分流

| 类别 | 触发条件 | UI 状态 | 数值、曲线与阈值处理 | 恢复策略 |
|---|---|---|---|---|
| 网络断开/重试 | OkHttp `IOException`、连接/读取超时、DNS/连接重置 | `重试中`（显示退避间隔） | 保留最近有效值并标陈旧；不追加有效曲线点、不进阈值状态机 | 按 §6.5 退避；前台 `onAvailable` 清退避立即重试 |
| 协议无效 | HTTP 非 200、顶层非 object、`v != 1`、`uptime_ms` 缺失/非整数/负数/溢出、`JSONException` ⇒ `InvalidProtocol` | `协议异常`（**与网络断开区分**） | 保留最近有效值；**不更新历史曲线与阈值状态机、不触发通知** | 轮询继续按退避自动重试；网络恢复只清退避，**不绕过协议校验** |
| 单字段缺失/陈旧 | `th_valid=false`、`pressure_valid=false`、年龄字段缺失/非法或 `> 5000 ms`、单字段字符串数字/`NaN` ⇒ `null`/`Stale` | `数据陈旧` | 保留最近有效值并标陈旧；`Stale` 样本可入曲线并标陈旧（§6.3），**不进入阈值状态机** | 下一轮 `Valid` 自动恢复 `已连接` |
| 正常 | `ParseResult.Valid` 且新鲜 | `已连接` | 更新数值、曲线与阈值状态机 | — |

- `InvalidProtocol` 表示服务端返回不符合契约，**不等于网络断线**，不得被当成 `onAvailable` 恢复证据；
- 三类分流均需 JVM 单元测试覆盖，M0 真机验收验证“网络断开与协议异常显示可区分”。

## 7. 里程碑与验收

| 阶段 | 任务 | 验收标准 |
|---|---|---|
| **M0 骨架与安全基线（独立交付门槛）** | `android/` Gradle + Compose 工程（`libs.versions.toml` + Wrapper 锁定）；`TelemetryParser` 独立模型层（`ParseResult` §3）+ §6.6 三路分流；`Endpoint` 校验 + NSC 静态白名单；**固定主机**（默认 `esp32s3-env-5bf8.local`，**无设置页改地址、无 actor/epoch/网络恢复事件**）、单协程串行轮询 + 基本重试（仅 `ON_STOP` 取消 `pollingJob`、`ON_START` 重启）；居中主页数值区 + 日期 `YYYY-MM-DD 星期X` 与 `HH:MM:SS` 实时时钟 + 状态标签；**用户确认的 M0 扩展**：七天本地日汇总（`SharedPrefsDailyStore` 按天聚合温湿度、仅新鲜样本、保留 7 天、缺天断点）+ 底部双象限七天温湿度曲线（`SevenDayChart` Canvas 自绘）；CI push/PR 产出 `dev-debug`（`.dev` 包名，无需 release Secret）并跑 JVM 单测/lint | **真机同 Wi-Fi 侧载 dev 包打开 1–2 s 内显示温湿度/气压；`null` 显示 `--`；非白名单/带路径/畸形端口/公网地址被拒绝；`重试中` 与 `协议异常` 可区分；ESP32 断电显示断开/陈旧、恢复后自动回到正常；日期/时钟每秒刷新且信息居中；七天曲线按真实日均值累积、缺天断线不连线；dev 包 `com.tesla.envtelemetry.dev` 可与正式包（若已安装）共存**；**未通过真机验收不得进入 M1** |
| **M1 稳定态与轮询** | 将 M0 的起停收敛为 desired-state reconcile actor（**两阶段初始化、单 actor 独占 `pollingJob`/期望状态/epoch、保序事件通道 + 幂等 reconcile**）；串行轮询 + 指数退避（2→4→8→30 s）；`STOPPED` 原子取消 OkHttp Call；`STARTED`/前台 `onAvailable`/地址修改发事件唤醒 actor；设置页改地址存 `SharedPreferences`（dev/正式不共享） | 并发 Stop/Restart/网络恢复不丢 Stop 语义、无重叠请求、旧 epoch 不回写；单测覆盖首次 STARTED 前不启动、两阶段初始化、actor reconcile/取消/STOPPED 竞态；退后台停止、回前台立即一轮恢复 |
| **M2 曲线** | `HistoryBuffer` 600 点（按 `uptime_ms`、回退/连续相等断点、无有效样本 >10 s 断点、字段独立有效位；`InvalidProtocol` 不入曲线）+ `HistoryChart` Canvas + 阈值虚线 + 曲线切换 | 曲线随轮询滚动刷新；设备重启/断线恢复后出现断点不连线；单次 `uptime_ms` 相等不误断；无效字段正确断开；满 600 点覆盖最旧 |
| **M3 提醒** | 高/低温独立状态机（边界 `>`/`<`、解除 `<= high-0.5`/`>= low+0.5`）、回差 0.5℃、独立冷却 5 分钟（`elapsedRealtime`）、阈值范围/交叉校验（`high-low ≥1.0℃`）、无效/陈旧/`InvalidProtocol` 不改状态、改阈值重估与通知规则（NORMAL→ACTIVE 受冷却约束）、`AlertNotifier` + 横幅 + JVM 单元测试 | 阈值设到当前温度以下可触发通知与横幅；边界值（等于阈值不激活、等于回差线解除）、回差/冷却/无效样本/陈旧样本/阈值冲突均单测覆盖；冲突保存被拒且保留旧配置；改阈值进入 ACTIVE 遵守冷却；拒绝通知权限仍显示横幅 |
| **M4 发现与发布** | `NsdDiscovery`（`_http._tcp.` + MulticastLock best-effort；**固件 TXT 未落地，暂不依赖**；只回填真机验证过的 `.local` 主机名，不回填 IP）+ 回退手输白名单 IP（≥2 台真机验证 `NsdManager`/系统 DNS/OkHttp）；固定 release keystore（仅 tag 路径要求 Secret）；`app-v*` tag 发布 Release（已签名 Release APK + `SHA256SUMS.txt` + `release-meta.json`）+ 仓库清单 `android/release-manifest.json` 双写；发布门禁脚本 `tools/check_android_release_gate.py`：统一 `GITHUB_TOKEN` 认证口径与分页到末页、同名 Release 不存在、全部正式 Release 的 meta 资产 + 仓库清单 SHA256 交叉校验（缺资产/缺条目/格式错/SHA 不符/API 失败 fail-closed）、tag 提交==构建提交、证书/包名/versionCode/versionName/tag 校验；仓库启用 tag 保护规则集/Release immutability；脚本 `--selftest` 覆盖 §2 第 7 点全部负例；密钥恢复演练 | **≥2 台真机验证 `.local` 可被 OkHttp 实际请求**（失败则提示并回退手输白名单 IP），DHCP 换址仍可访问；Release 页面可直接下载安装；同签名 + versionCode 递增可覆盖安装；门禁 `--selftest` 全过且并入 CI；重复发布/漏增版本/资产被替换/API 失败发布均被拦截；密钥恢复流程演练通过；文末真机验收项通过 |

**阶段冻结与版本门槛**：每阶段使用独立 CI Artifact 标签 `app-m<N>-<shortsha>` 与独立真机验收日志
（`android/acceptance/M<N>.md`，记录机型/Android 版本/Wi-Fi/时间/用例结果/证据摘要），并冻结该阶段
`versionCode` 基线；未通过上阶段真机验收不得进入下一阶段。后续阶段只新增能力，**不得反向改变已冻结
行为与契约**（`ParseResult` 解析语义、NSC 白名单、端点校验、状态分流口径）。
每个阶段独立交付、独立验收，**不允许用 CI 绿灯替代真机证据**；M0 真机验收通过前不进入 M1。
工作量预估：M0–M4 约 **5–8 天**开发 + 真机联调（含网络安全配置、签名密钥管理与发布门禁、通知渠道、
轮询取消/Stop 竞态、多厂商 mDNS/DHCP 换址与 TXT 验证、通知权限拒绝、后台恢复、APK 更新签名、
至少两台不同 Android 版本/厂商真机矩阵），v1 不含固件改动。

## 8. 验收清单（总）

1. 手机允许未知来源安装，安装后同一 Wi-Fi 打开 1–2 s 内出温湿度/气压；
2. ESP32 断电/恢复：App 显示“断开/数据陈旧”，恢复后自动继续，不崩溃；
3. 温度阈值设到当前温度以下能收到系统通知且横幅出现；边界：`T == high`/`T == low` 不进入 ACTIVE，
   `T <= high - 0.5` / `T >= low + 0.5` 解除；回落后解除；重复提醒遵守冷却；
   拒绝通知权限时仅横幅；`th_valid=false`/`th_age_ms>5000` 不触发；
4. 阈值校验：`low ≥ high` 或 `high - low < 1.0℃` 或超出 `[-40, 85]℃` 的保存被拒绝、保留旧配置并提示；
   合法保存后用最近有效温度立即重估；改阈值导致 `NORMAL→ACTIVE` 受该方向冷却约束（冷却中不重复通知但显示横幅）；
5. 曲线持续更新、超过 600 点自动滚动，`pressure_kpa:null` 不显示错值；设备重启（`uptime_ms` 回退或连续相等）
   与无有效样本 >10 s 恢复后均出现断点不连线；单次 `uptime_ms` 相等不误断；
6. 退后台/`STOPPED` 由 desired-state reconcile actor 原子停止（两阶段初始化：首次 STARTED 前不轮询、
   actor 独占 `pollingJob`/期望状态/epoch、保序事件通道不丢 Stop；`lifecycleWanted=false`、`cancelAndJoin`、`epoch++`；
   旧网络回调无法在后台重启）；`STARTED` 立即恢复一轮；前台 `onAvailable` 通过
   `backoffResetEpoch++` 清退避优先重启；连续 Restart/Stop 由 reconcile 计算最终状态不丢 Stop 语义；
   旧 epoch 请求不回写；地址修改与网络恢复同时触发只产生一次实际请求；
7. JSON 独立模型层 `ParseResult`（单测）：`v!=1`/`uptime_ms` 非非负整数 ⇒ `InvalidProtocol` 整条无效；
   缺失字段/字符串数字/`NaN`/`Infinity`/`1e309`/溢出 ⇒ `null` 或 `Stale`；`-0.0` 规范化为 `0.0`；
   缺有效位/年龄字段 ⇒ `Stale` 不进阈值引擎；不依赖隐式字符串转换；**§6.6 三路分流**：
   网络异常 `重试中`、HTTP 非 200/`InvalidProtocol` `协议异常`（不更新曲线与阈值状态机、不因
   `onAvailable` 绕过校验）、单字段缺失/陈旧 `数据陈旧`（保留最近有效值、陈旧样本标陈旧入曲线）；
8. 普通 push/PR 构建上传 `dev` 包（`applicationId=com.tesla.envtelemetry.dev`、`versionName` 带 `-dev`、
   debug 签名，无需 release Secret），可与正式包同机共存（**但不共享 SharedPreferences 数据**，需各自设置）；
   **仅 `push` tag `app-v*`** 才构建已签名 Release APK（`com.tesla.envtelemetry`）并生成 GitHub Release
   （+ SHA256SUMS + `release-meta.json`）+ 仓库清单 `android/release-manifest.json` 记账；
   `workflow_dispatch` 仅 dry-run 不建 Release；
   发布门禁：统一 `GITHUB_TOKEN` 认证口径（最小权限 `contents: read`，禁匿名降级）与分页到末页判据；
   同名 Release 必须不存在（tag 触发时已存在，不再检查“tag 不存在”）、tag 提交==构建提交、
   证书指纹==Secret 期望值、包名固定；**全部已发布正式 `app-v*` Release 的 `release-meta.json` 资产
   与仓库清单按 tag 集合一致且 SHA256 交叉校验**（只接受机器可读 JSON 资产，不认 Release body 标记；
   缺资产/缺清单条目/格式错/URL 查询失败/SHA 不符/API 失败或限流 ⇒ fail-closed）且 versionCode 更大、
   versionName 变化、tag 与 versionName 一致；**tag 保护规则集禁止删除/重建同名 tag + Release immutability**
   一次性配置到位；门禁脚本 `tools/check_android_release_gate.py --selftest` 覆盖空列表/重复发布/
   截断分页/限流/资产被替换/清单不一致/版本相同或下降/API 失败/证书错/包名错/tag 提交不一致并纳入 CI；
   同签名可覆盖安装升级；
9. 自动发现：同一局域网可发现 `esp32s3-env-*` 服务；**现存固件未带 mDNS TXT `host=`**，App 不依赖 TXT；
   ≥2 台不同 Android 版本/厂商真机实测 `NsdManager`/系统 DNS/OkHttp 能解析 `.local` 后才启用回填；
   只回填校验过的 `.local` 主机名（不回填发现 IP）；失败则提示并回退 NSC 白名单内手输 IP；DHCP 换址后仍可访问；
   若未来启用 TXT：固件按 §6.1 仅写入 `host=<主机名>.local`（禁 IP/MAC/凭据）+ 启动日志 + 重编烧录核对
   ELF SHA256，并留存 ≥2 台真机 TXT 读取与请求证据；
10. 安全校验：非白名单地址（公网域名/IP、file://、含路径/查询/用户名密码、畸形端口、非 80 端口）被拒绝；
    重定向禁用、代理禁用；
11. 密钥管理：离线加密双备份可恢复；keystore/密码不入库不入日志；缺 Secret 只在 tag 发布路径 fail-closed；
    证书指纹/有效期/包名记录在文档；无“吊销”表述，泄露按新 `applicationId` 处置；
12. 真机覆盖：至少 2 种 Android 版本或厂商机型（前台/后台切换、断网重连、通知权限拒绝/允许、升级安装、
    dev/release 共存切换与配置独立）。

## 9. 默认参数

| 参数 | 默认值 | 备注 |
|---|---|---|
| 轮询周期 | 2 s（串行，成功后计时） | 失败退避 2→4→8→30 s，成功后重置；生命周期/网络/改地址走 desired-state reconcile actor |
| 高温阈值 | 30.0 ℃ | 设置页可改；范围 `[-40,85]℃` |
| 低温阈值 | 5.0 ℃ | 设置页可改；范围 `[-40,85]℃` |
| 阈值校验 | `high - low ≥ 1.0 ℃`（2×回差） | 不合法拒保存、保留旧配置 |
| 回差 | 0.5 ℃ | 固定（后续可调） |
| 通知冷却 | 5 分钟/方向，独立计时 | `elapsedRealtime` 单调时钟 |
| 历史点数 | 600（≈20 min） | 内存环形缓冲；断点：`uptime_ms` 回退/连续相等 或 无有效样本 >10 s |
| 默认主机 | `esp32s3-env-5bf8.local` | 结构化端点 http/80；NSC 静态白名单含 `.local` 与 `192.168.1.5`；发现只回填 `.local` 不回填 IP |
| 签名 | 固定 release keystore（仅 `app-v*` 发布要求 Secret，缺失/指纹不符 fail-closed） | 密钥离线双备份、泄露换 applicationId（无吊销机制）；dev 构建 `applicationIdSuffix=.dev`/`versionNameSuffix=-dev` + debug key，与正式包共存但 SharedPreferences 独立 |
| 发布构建 | 仅 `push` tag `app-v*`：`assembleRelease`（签名 Release APK）；`workflow_dispatch` 仅 dry-run | CI 门禁：统一 token 认证 + 分页到末页；同名 Release 不存在、tag 提交==构建提交、全部正式 Release 的 `release-meta.json` 资产与 `android/release-manifest.json` 按 tag 集合一致且 SHA256 交叉校验、versionCode 更大（缺资产/缺清单/格式错/SHA 不符/API 失败 fail-closed）、versionName 变化、tag/证书/包名一致；tag 保护规则+Release immutability；push/PR 只发 dev 包 |
| 版本 | `versionCode` 每次发布 +1，`versionName` 语义化 | `libs.versions.toml` + Gradle Wrapper 锁定 |
| 后台提醒 | 不做（仅前台） | 如需要列为 v2 前台服务 |

## 10. 明确不做（v1 边界）

- 不改 ESP32 固件与 `/api/sensor` 协议（mDNS TXT `host=` 为未来可选固件增强，不在 v1 范围）；
- 不做登录、加密、证书、VPN、外网穿透；
- 不做多设备管理、全量原始采样持久化、云同步、iOS 客户端（仅保留已确认的七天温湿度日均值汇总，见 §6.3）；
- 不做应用商店发布（仅固定 keystore 签名后 GitHub Release 侧载）。
