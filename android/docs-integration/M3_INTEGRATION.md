# M3 阈值提醒模块 — 集成说明

对应 `docs/android-app-plan.md` §6.2（阈值提醒）、§6.6（三路分流）、§7 表格 M3 行。
本模块为独立交付：只新增文件，未修改任何现有源码/构建文件。

## 交付文件

| 文件 | 角色 |
|---|---|
| `android/app/src/main/java/com/tesla/envtelemetry/ThresholdEngine.kt` | 纯 JVM 阈值状态机（高/低温独立 NORMAL↔ACTIVE、回差 0.5 ℃、独立冷却 5 min、阈值校验、改阈值重估）；含 `ThresholdStore` 持久化接口 |
| `android/app/src/main/java/com/tesla/envtelemetry/AlertNotifier.kt` | 系统通知封装（`temp_alert` 高优先级渠道、Android 13+ 权限检查、notify/dismiss） |
| `android/app/src/test/java/com/tesla/envtelemetry/ThresholdEngineTest.kt` | JUnit4 纯 JVM 单测（同步，无协程） |

## 关键接口签名

```kotlin
interface ThresholdStore {
    fun save(highC: Double, lowC: Double)
    fun load(): ThresholdEngine.Thresholds?   // 从未保存过返回 null
}

enum class ThresholdAction { SHOW_BANNER_AND_NOTIFY, SHOW_BANNER_ONLY, DISMISS, NONE }

class ThresholdEngine(
    store: ThresholdStore? = null,
    initialHighC: Double = 30.0,   // DEFAULT_HIGH_C
    initialLowC: Double = 5.0,     // DEFAULT_LOW_C
) {
    data class Thresholds(val highC: Double, val lowC: Double)
    sealed interface SaveResult {
        data class Saved(val action: ThresholdAction) : SaveResult
        data class Rejected(val reason: String) : SaveResult   // reason 可直接展示
    }
    fun validate(highC: Double, lowC: Double): String?          // null = 合法
    fun observe(sample: TelemetrySample, nowMs: Long): ThresholdAction
    fun saveThresholds(highC: Double, lowC: Double, nowMs: Long): SaveResult
    val isHighActive: Boolean; val isLowActive: Boolean
    val isBannerActive: Boolean          // 任一方向 ACTIVE
    val currentThresholds: Thresholds
}

class AlertNotifier(context: Context) {
    fun ensureChannel()                  // 幂等；MainActivity.onCreate 调用
    fun canNotify(): Boolean             // false = 仅横幅（权限拒绝/关闭）
    fun notifyHigh(currentC: Double, thresholdC: Double)
    fun notifyLow(currentC: Double, thresholdC: Double)
    fun dismissAll()
}
```

## 集成步骤（后续里程碑执行，届时只改挂接点）

1. **AlertNotifier 初始化渠道**：`MainActivity.onCreate` 中 `alertNotifier.ensureChannel()`（幂等）。
2. **通知权限（Android 13+）**：首次进入主页（主页首次 compose 后）经
   `registerForActivityResult(ActivityResultContracts.RequestPermission())` 请求
   `Manifest.permission.POST_NOTIFICATIONS`；只请求一次，拒绝不反复弹窗（§6.2）。
   拒绝后 `canNotify()==false`，仅消费横幅动作。
3. **ViewModel 挂接（TelemetryViewModel）**：持有 `ThresholdEngine`（构造时从
   `ThresholdStore.load()` 回填 `initialHighC/initialLowC`，null 则用默认 30/5）。
   在每轮 `StatusClassifier.classify` 得到结果后：
   - `ParseResult.Valid` 且新鲜 → `val action = engine.observe(sample, SystemClock.elapsedRealtime())`
   - `ParseResult.Stale` / `InvalidProtocol` / 网络失败 → **不调用 observe**（等价于 NONE，
     状态机保持）；
   - 按 action 消费：
     - `SHOW_BANNER_AND_NOTIFY`：横幅显示 + 若 `alertNotifier.canNotify()` 按方向调
       `notifyHigh(sample.temperatureC!!, engine.currentThresholds.highC)` / `notifyLow(...)`；
     - `SHOW_BANNER_ONLY`：仅横幅；
     - `DISMISS`：横幅消失 + `alertNotifier.dismissAll()`；
     - `NONE`：无动作（横幅状态由 `engine.isBannerActive` 派生）。
   - 把 `action`/`isBannerActive` 并入 `UiState`（或独立 `StateFlow`）供屏幕渲染。
4. **设置页保存阈值**：校验用 `engine.validate(high, low)`（返回原因即提示、不保存）；
   通过后调 `engine.saveThresholds(high, low, SystemClock.elapsedRealtime())`，
   返回的 `Saved.action` 按第 3 步同样消费（重估规则已内置：NORMAL→ACTIVE 受冷却约束、
   ACTIVE→ACTIVE 不重通知不重置、ACTIVE→NORMAL 解除不通知、无效/陈旧最近温度只保存）。
5. **横幅 UI（TelemetryScreen）**：主页数值区顶部展示醒目横幅，内容含当前温度与阈值
   （如 `⚠ 高温 31.5 ℃ > 30.0 ℃`，绿光终端风配色反色/警示），`DISMISS` 后消失。
6. **ThresholdStore 落盘实现（集成时新增 `ThresholdStoreImpl`）**：用 `SharedPreferences`
   （键如 `threshold_high_c`/`threshold_low_c`，`putLong(bits)` 存 Double）；dev/正式包
   `applicationId` 不同（`.dev` 后缀），SharedPreferences 天然隔离，无跨包污染。
   读取在引擎构造前完成，写入仅发生在 `saveThresholds` 校验通过后（引擎回调 `store.save`）。

## 验证

```bash
./gradlew :app:testDebugUnitTest --tests "com.tesla.envtelemetry.ThresholdEngineTest"
```

单测覆盖点（共 25 个用例）：
- 高温边界：`T == high` 不激活、`T > high` 激活、`T == high - 0.5` 即解除；区间内抖动不解除；
- 低温边界：`T == low` 不激活、`T < low` 激活、`T == low + 0.5` 即解除；
- 冷却：持续越界冷却内不重复通知、`nowMs == lastNotify + COOLDOWN` 到点再通知、
  解除后再越界（冷却已过期）立即触发、冷却未过期仅横幅；
- 方向独立：高温冷却不影响低温立即通知；一方向解除另一方向仍 ACTIVE 时横幅保持；
- 无效/陈旧样本：`thValid=false`、`thAgeMs>5000`、`thAgeMs=null`、温度缺失均不改状态；
  边界 `thAgeMs==5000` 正常处理；恢复新鲜样本后才解除；
- 阈值校验：范围 `[-40,85]`、差值 `≥1.0`（含边界合法值）、`NaN/Infinity` 拒绝；
  拒绝时不落盘、不重估、保留旧配置；
- 改阈值重估四条规则：NORMAL→ACTIVE（冷却空闲通知 / 冷却受限仅横幅）、
  ACTIVE→ACTIVE（不重通知、用「到点即再通知」证明冷却未重置）、ACTIVE→NORMAL（解除不通知）、
  NORMAL→NORMAL（无变化）；最近温度无效时用上一有效温度重估（反证用例）；从未有有效温度只落盘；
- `ThresholdStore` 落盘与读回。

## 已知限制与待协调事项

1. **v1 仅前台提醒**：退后台即停止轮询（§6.5），锁屏/后台常驻提醒为 v2（前台服务 +
   `FOREGROUND_SERVICE_DATA_SYNC`）。
2. **挂接点未落地**：按交付纪律本模块未改 `TelemetryViewModel.kt` / `TelemetryScreen.kt` /
   `MainActivity.kt` / `AndroidManifest.xml`；`POST_NOTIFICATIONS` 权限声明与 `ThresholdStoreImpl`
   需在集成阶段由相应文件负责人加入（Manifest 现缺 `POST_NOTIFICATIONS`，Android 13+ 动态请求前必须先声明）。
3. **冷却跨解除生效**：冷却时间戳在解除后保留（否则 §6.2「改阈值重估 NORMAL→ACTIVE 受冷却约束」
   不可达）；「解除后再次越界立即触发」语义为触发事件立即（横幅即时），系统通知仍受该方向
   5 min 冷却约束。
4. `AlertNotifier` 使用框架 `Notification.Builder`（minSdk 26，无需 `NotificationCompat`），
   小图标暂用系统 `android.R.drawable.ic_dialog_alert`，未新增 res 资源；如需品牌图标在集成阶段替换。
5. 通知点击不打开 Activity（无 `contentIntent`）：v1 前台场景用户已在界面，横幅即主提示。
