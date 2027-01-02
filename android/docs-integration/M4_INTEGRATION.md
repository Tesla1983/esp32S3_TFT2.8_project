# M4 发现与发布模块 — 集成说明

对应《Android 环境遥测 App 开发方案》§6.1（设备发现）、§2「构建与分发」（发布门禁第 1–7 点）、§7 M4 行、§10（v1 边界）。

本模块交付 4 个文件：

| 文件 | 作用 |
|---|---|
| `android/app/src/main/java/com/tesla/envtelemetry/NsdDiscovery.kt` | `NsdManager` mDNS 发现（只展示，不回填 IP） |
| `tools/check_android_release_gate.py` | 正式发布门禁（纯逻辑核心 + 注入 fetcher，`--selftest` 离线自测） |
| `.github/workflows/android-app.yml` | `app-v*` tag 正式发布 workflow（+ `workflow_dispatch` dry-run） |
| `android/release-manifest.json` | 仓库侧发布清单（初始 `{"releases": []}`，发布后记账追加；条目含 tag/versionCode/versionName/commit/certSha256/packageName/metaSha256/apkSha256/checksumsSha256） |

## 1. App 侧集成步骤

### 1.1 AndroidManifest 加权限（必需，一次性）

`android/app/src/main/AndroidManifest.xml`（当前未改动，集成时添加）：

```xml
<uses-permission android:name="android.permission.CHANGE_WIFI_MULTICAST_STATE" />
```

`INTERNET` / `ACCESS_NETWORK_STATE` / `POST_NOTIFICATIONS` 已在现有 Manifest 中，无需重复。

### 1.2 设置页接入发现（回填入口）

`NsdDiscovery` 用法（建议在设置页「自动发现（mDNS）」按钮触发）：

```kotlin
val discovery = NsdDiscovery(applicationContext)   // 超时默认 5s
discovery.start { devices ->
    // devices: List<DiscoveredDevice>，列表展示 serviceName / 解析 IP（仅排障）
    // 点击某一项时按下面规则回填
}
// 5 s 后自动停止并释放 MulticastLock；也可提前 discovery.stop()
```

回填规则（不可放宽）：

1. **只回填主机名，绝不回填解析 IP**。`displayIps` 仅用于人工排障展示。
2. 优先回填 `device.trustedHost`（当前实现来自 NSD 解析结果
   `InetAddress.hostName`——Android 常返回 IP 字面量，由
   `endsWith(".local")` + `Endpoint.isValidHost()` 双校验自然过滤；
   **注意这不是** `NsdServiceInfo.hostName`，后者仅 API 34+ 才有且行为随
   版本变化，见 §3 的 NSD 版本兼容分层计划）。
3. `trustedHost` 为空时，可展示 `device.candidateHost`（实例名匹配
   `esp32s3-env-[0-9a-f]{4}` 推导的 `esp32s3-env-xxxx.local`）。**回填该候选属于
   真机门槛功能**：必须先完成 §3 的 ≥2 台真机验证后才允许把 `candidateHost`
   作为可点击回填项；未验证通过前只展示不回填。
4. `serviceName`（实例名）不是主机名，任何情况下不得当主机名回填。
5. 回填后仍走 `Endpoint.parse()` 保存（http/80、无路径/查询/用户信息、
   `.local` 或 NSC 白名单内私有 IP）。
6. 发现失败（移动数据/访客 Wi-Fi/AP 隔离）不阻塞主流程：界面提示原因，
   回退路径为**手输 NSC 白名单 IP**（当前默认 `192.168.1.5`）。

注意：dev 包（`com.tesla.envtelemetry.dev`）与正式包 `SharedPreferences` 独立，发现回填配置需各自设置。

## 2. 一次性仓库配置清单（发布路径，按顺序执行）

1. **生成 release keystore（本机离线，仅一次）**：

   ```bash
   keytool -genkeypair -v -keystore envtelemetry-release.p12 -storetype PKCS12 \
     -alias envtelemetry-release -keyalg RSA -keysize 2048 -validity 9125
   ```

   记录：alias、证书 SHA-256 指纹（`keytool -list -v`）、有效期（≥25 年）。

2. **密钥离线双备份（至少 2 份、不同物理介质）**：keystore 文件 + 密码 + alias +
   指纹清单加密备份；记录恢复流程（恢复 keystore → Base64 填 Secret → CI
   `apksigner` 指纹校验通过 → 构建验证）。**密钥恢复演练在密钥生成后执行一次**
   （当前待办）。

3. **录入 GitHub Secrets**（仓库 Settings → Secrets and variables → Actions）：

   | Secret | 内容 |
   |---|---|
   | `ANDROID_KEYSTORE_B64` | `base64 -w0 envtelemetry-release.p12` 的输出（单行） |
   | `ANDROID_KEYSTORE_PASSWORD` | keystore 口令 |
   | `ANDROID_KEY_ALIAS` | `envtelemetry-release` |
   | `ANDROID_KEY_PASSWORD` | key 口令（PKCS12 通常与 store 口令一致） |
   | `ANDROID_CERT_SHA256` | 第 1 步记录的证书 SHA-256（带不带冒号均可，CI 会归一化） |

   keystore/密码绝不入库、不入日志；指纹非秘密可记录在案。

4. **tag 保护规则集**（Settings → Rules → Rulesets）：新建 ruleset，target =
   tags，tag name pattern `app-v*`，勾选 **Restrict deletions / Restrict
   updates**（禁止删除与更新同名 tag）。这是「防删后重建同名 tag」的仓库层防线
   （GitHub API 无法证明历史从未删除过同名 tag）。

5. **Release 资产三层不可变保护**：
   ① 平台不可变保护——GitHub 已提供 **Immutable Releases**（仓库
   Settings → General → Releases 启用），**必须在首次正式发布前启用**；
   该开关主要对启用后创建的 Release 生效，对既有历史 Release 不追溯；
   ② 仓库清单 SHA256 交叉校验——`release-meta.json` / `app-release.apk` /
   `SHA256SUMS.txt` 三资产一经上传不得修改/删除/替换（维护纪律），其 SHA256
   （`metaSha256` / `apkSha256` / `checksumsSha256`）记账进
   `android/release-manifest.json`；
   ③ 发布门禁 fail-closed——门禁对每个历史正式 Release 下载三资产实测
   SHA256 并与清单条目交叉校验，任何替换都会被下一次发布拦截。
   第 4 步的 tag 保护 ruleset 继续保留，作为「防删后重建同名 tag」的独立防线。

6. **发布流程**（每次）：
   - 在默认分支提交递增 `gradle.properties` 的 `app.versionCode`、
     `app.versionName`（`versionName` 必须等于 tag 去掉 `app-v` 前缀，如 tag
     `app-v1.0.0` ↔ versionName `1.0.0`）；
   - 打 tag `app-v<versionName>` 并 push → workflow 自动执行：Secret 检查 →
     `assembleRelease` → apksigner 签名 → 指纹/包名/版本核验 → **门禁脚本** →
     创建 Release（签名 APK + `release-meta.json` + `SHA256SUMS.txt`）；
   - **发布后记账（人工，必需）**：从 `SHA256SUMS.txt` 取 `release-meta.json`
     一行的 SHA256 作为 `metaSha256`、`app-release.apk` 一行的 SHA256 作为
     `apkSha256`，并用 `sha256sum SHA256SUMS.txt` 对清单文件自身计算
     `checksumsSha256`，连同 tag/versionCode/versionName/commit/certSha256/
     packageName 追加进 `android/release-manifest.json` 并提交到默认分支。
     **未记账时下一次发布门禁 fail-closed，直到补齐。**

7. **dry-run 预演**：`workflow_dispatch` 手动触发只构建 dev 候选包并上传
   `app-m4-dry-run-*` Artifact（含门禁脚本 `--selftest`），不创建 Release。

## 3. 已知限制与真机门槛

- **固件 mDNS TXT `host=` 未落地**：本模块不依赖、不读取 TXT；未来固件按方案
  §6.1 单独提交接入（仅 `host=<主机名>.local`，禁 IP/MAC/凭据），且需 ≥2 台真机
  证据后才可启用「TXT 主机名优先」。
- **≥2 台不同 Android 版本/厂商真机验证是 M4 真机门槛**：需实测
  `NsdManager` 发现、系统 DNS 与 OkHttp 能否解析 `esp32s3-env-[0-9a-f]{4}.local`；
  通过前 `candidateHost` 推导回填保持禁用（只展示），回退为默认/手输 `.local`
  主机名 + NSC 白名单 IP。
- **NSC 白名单是编译期静态资源**：手输 IP 仅允许 NSC 中显式列出的地址；
  DHCP 换址后应使用 `.local` 访问，或重新构建更新白名单。
- **密钥恢复演练**：待 release keystore 生成后按 §2 第 2 步执行一次并记录。
- **NSD 版本兼容分层计划（M4 集成阶段实施，本轮不改代码）**：当前实现统一走
  旧 `resolveService()` 路径并以解析结果 `InetAddress.hostName` 过滤；后续分层：
  API 26–33 保留旧 `resolveService()` 路径；API 34–35 改用
  `registerServiceInfoCallback()`；API 36+ 可用时用 `NsdServiceInfo.getHostname()`。
- **门禁脚本的 GitHub API 分页**：`per_page=100` 直到 `Link` 无 `rel="next"`，
  403/429/5xx/网络错误/截断一律 fail-closed；统一 `GITHUB_TOKEN` 认证，无匿名降级。
- **自测**：`python tools/check_android_release_gate.py --selftest`（离线、无网络、
  仅标准库）覆盖正例 2 个 + 负例 29 个（§2 第 7 点全量，含 APK/SHA256SUMS 资产
  替换、meta 与 tag_name 一致性、清单缺 `apkSha256`/`checksumsSha256` 字段），
  退出码 0=全过。
