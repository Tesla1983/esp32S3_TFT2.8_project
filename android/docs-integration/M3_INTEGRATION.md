# M3 阈值提醒模块 — 集成说明

对应 `docs/android-app-plan.md` §6.2（阈值提醒）、§6.6（三路分流）、§7 表格 M3 行。
本模块为独立交付：只新增/修改本模块内文件，未修改任何其他现有源码/构建文件。

## 交付文件

| 文件 | 角色 |
|---|---|
| `android/app/src/main/java/com/tesla/envtelemetry/ThresholdEngine.kt` | 纯 JVM 阈值状态机（高/低温独立 NORMAL↔ACTIVE、回差 0.5 ℃、独立冷却 5 min、阈值校验、改阈值重估）；含 `ThresholdStore` 持久化接口、`Direction`/`ThresholdEvent`/`ThresholdResult` 事件模型 |
| `android/app/src/main/java/com/tesla/envtelemetry/AlertNotifier.kt` | 系统通知封装（`temp_alert` 高优先级渠道、`canNotify()` 三条件检查、notify/dismiss） |
| `android/app/src/test/java/com/tesla/envtelemetry/ThresholdEngineTest.kt` | JUnit4 纯 JVM 单测（同步，无协程） |

## 关键接口签名

```kotlin
interface ThresholdStore {
    fun save(highC: Double, lowC: Double): Boolean  // false = 持久化失败（引擎不更新内存、不重估）
    fun load(): ThresholdEngine.Thresholds?         // 从未保存过返回 null
}

enum class ThresholdAction { SHOW_BANNER_AND_NOTIFY, SHOW_BANNER_ONLY, DISMISS, NONE }
enum class Direction { HIGH, LOW }

/** 方向级事件：集成层据此知道通知方向与内容（当前温度 + 阈值）。 */
data class ThresholdEvent(
    val direction: Direction,           // HIGH / LOW
    val action: ThresholdAction,        // 保留原语义
    val currentTemperature: Double?,    // 触发时温度（无效样本为 null）
    val thresholdTemperature: Double?,  // 该方向阈值
)

/** 一次 observe / 重估的完整结果；双方向同时动作时 events 含两条（HIGH 在前、LOW 在后）。 */
data class ThresholdResult(
    val events: List<ThresholdEvent>,
    val bannerActive: Boolean,
)

class ThresholdEngine(
    store: ThresholdStore? = null,
    initialHighC: Double = 30.0,   // DEFAULT_HIGH_C
    initialLowC: Double = 5.0,     // DEFAULT_LOW_C
) {
    data class Thresholds(val highC: Double, val lowC: Double)
    sealed interface SaveResult {
        data class Saved(val result: ThresholdResult) : SaveResult   // 落盘成功 + 重估结果
        data class SaveFailed(val reason: String) : SaveResult       // 落盘失败：内存/状态机未变更
        data class Rejected(val reason: String) : SaveResult         // 校验失败：不落盘、不重估
    }
    fun validate(highC: Double, lowC: Double): String?               // null = 合法
    fun observe(sample: TelemetrySample, nowMs: Long): ThresholdResult
    fun saveThresholds(highC: Double, lowC: Double, nowMs: Long): SaveResult
    // 读回校验 + 默认回退：load 为 null 或数据非法（篡改/脏数据）时返回默认 30.0/5.0
    fun loadValidatedOrDefault(store: ThresholdStore): Thresholds  // companion
    val isHighActive: Boolean; val isLowActive: Boolean
    val isBannerActive: Boolean          // 任一方向 ACTIVE
    val currentThresholds: Thresholds
}

class AlertNotifier(context: Context) {
    fun ensureChannel()                  // 幂等；MainActivity.onCreate 调用
    fun canNotify(): Boolean             // 三条件（见下），false = 仅横幅
    fun notifyHigh(currentC: Double, thresholdC: Double)
    fun notifyLow(currentC: Double, thresholdC: Double)
    fun dismissAll()
}
```

### `canNotify()` 三条件（任一不满足返回 false，界面据此只显横幅）

1. **Android 13+ 运行时权限**：`POST_NOTIFICATIONS` 已授权（API < 33 跳过）；
2. **应用级通知总开关**：`NotificationManager.areNotificationsEnabled()` 为 true（所有版本都查）；
3. **渠道开关**：`NotificationManager.getNotificationChannel("temp_alert")` 存在且
   `importance != NotificationManager.IMPORTANCE_NONE`（用户未在系统设置中关闭该渠道）。

## 权限现状（截至本次交付）

| 事项 | 状态 |
|---|---|
| Manifest 声明 `POST_NOTIFICATIONS` | **已完成**（commit 3ca476a） |
| Android 13+ 运行时授权请求（`RequestPermission`） | **未完成**，待集成（见集成步骤 2） |
| 拒绝授权 → 仅横幅、系统关闭通知总开关/渠道 → `canNotify()` 识别 | 代码已具备（三条件），**待集成验收** |

## 集成步骤（后续里程碑执行，届时只改挂接点）

1. **AlertNotifier 初始化渠道**：`MainActivity.onCreate` 中 `alertNotifier.ensureChannel()`（幂等）。
2. **通知权限（Android 13+）**：首次进入主页（主页首次 compose 后）经
   `registerForActivityResult(ActivityResultContracts.RequestPermission())` 请求
   `Manifest.permission.POST_NOTIFICATIONS`；只请求一次，拒绝不反复弹窗（§6.2）。
   拒绝后 `canNotify()==false`，仅消费横幅动作；用户后续在系统设置关闭通知总开关或
   `temp_alert` 渠道，同样由 `canNotify()` 三条件识别（仅横幅）。
3. **ViewModel 挂接（TelemetryViewModel）**：持有 `ThresholdEngine`，构造时用读回校验回填阈值：

   ```kotlin
   private val store = ThresholdStoreImpl(context)
   private val engine = ThresholdEngine(
       store = store,
       initialHighC = ThresholdEngine.loadValidatedOrDefault(store).highC,
       initialLowC = ThresholdEngine.loadValidatedOrDefault(store).lowC,
   )
   ```

   在每轮 `StatusClassifier.classify` 得到结果后：
   - `ParseResult.Valid` 且新鲜 →
     `val result = engine.observe(sample, SystemClock.elapsedRealtime())`
   - `ParseResult.Stale` / `InvalidProtocol` / 网络失败 → **不调用 observe**（等价于空事件，
     状态机保持）；
   - 按事件消费（方向信息直接来自事件，无需集成层再判断）：

     ```kotlin
     for (event in result.events) {
         when (event.action) {
             ThresholdAction.SHOW_BANNER_AND_NOTIFY -> {
                 // 横幅显示；若 alertNotifier.canNotify() 按方向通知：
                 if (alertNotifier.canNotify()) {
                     when (event.direction) {
                         Direction.HIGH -> alertNotifier.notifyHigh(
                             event.currentTemperature!!, event.thresholdTemperature!!)
                         Direction.LOW -> alertNotifier.notifyLow(
                             event.currentTemperature!!, event.thresholdTemperature!!)
                     }
                 }
             }
             ThresholdAction.SHOW_BANNER_ONLY -> { /* 仅横幅 */ }
             ThresholdAction.DISMISS -> alertNotifier.dismissAll()
             ThresholdAction.NONE -> { /* 无动作 */ }
         }
     }
     // 横幅是否显示以 result.bannerActive（或 engine.isBannerActive）为准
     ```
4. **设置页保存阈值**：校验用 `engine.validate(high, low)`（返回原因即提示、不保存）；
   通过后调 `engine.saveThresholds(high, low, SystemClock.elapsedRealtime())`，按三分支消费：

   ```kotlin
   when (val r = engine.saveThresholds(high, low, SystemClock.elapsedRealtime())) {
       is ThresholdEngine.SaveResult.Saved ->
           r.result.events.forEach { /* 同第 3 步的事件消费逻辑 */ }
       is ThresholdEngine.SaveResult.SaveFailed ->
           toast("保存失败：${r.reason}")   // 内存阈值与状态机未变更，可安全重试
       is ThresholdEngine.SaveResult.Rejected ->
           showError(r.reason)              // 校验失败，直接展示原因
   }
   ```
   重估规则已内置：NORMAL→ACTIVE 受冷却约束、ACTIVE→ACTIVE 不重通知不重置、
   ACTIVE→NORMAL 解除不通知、无效/陈旧最近温度只保存不重估。
5. **横幅 UI（TelemetryScreen）**：主页数值区顶部展示醒目横幅，内容含当前温度与阈值
   （如 `⚠ 高温 31.5 ℃ > 30.0 ℃`，绿光终端风配色反色/警示），`DISMISS` 后消失。
   横幅文案方向可直接取 `ThresholdEvent.direction` 与两个温度字段。
6. **ThresholdStore 落盘实现（集成时新增 `ThresholdStoreImpl`）**：用 `SharedPreferences`
   （键如 `threshold_high_c`/`threshold_low_c`，`putLong(bits)` 存 Double）；
   `save()` 内部 try/catch，异常/提交失败返回 `false`（引擎会返回 `SaveFailed`，
   不更新内存、不重估）；dev/正式包 `applicationId` 不同（`.dev` 后缀），
   SharedPreferences 天然隔离，无跨包污染。读取在引擎构造前完成（经
   `ThresholdEngine.loadValidatedOrDefault` 校验，非法回退默认 30/5），
   写入仅发生在 `saveThresholds` 校验通过后（引擎回调 `store.save`）。

## 验证

```bash
./gradlew :app:testDebugUnitTest --tests "com.tesla.envtelemetry.ThresholdEngineTest"
```

单测覆盖场景（纯 JVM，无 Android 依赖；`AlertNotifier` 的通知/渠道行为属 Android
框架层，需 Robolectric 类环境，本套件不覆盖，由集成验收）：
- 高温边界：`T == high` 不激活、`T > high` 激活、`T == high - 0.5` 即解除；区间内抖动不解除；
- 低温边界：`T == low` 不激活、`T < low` 激活、`T == low + 0.5` 即解除；
- 冷却：持续越界冷却内不重复通知、`nowMs == lastNotify + COOLDOWN` 到点再通知、
  解除后再越界（冷却已过期）立即触发、冷却未过期仅横幅；
- 方向独立：高温冷却不影响低温立即通知；一方向解除另一方向仍 ACTIVE 时横幅保持；
- 无效/陈旧样本：`thValid=false`、`thAgeMs>5000`、`thAgeMs=null`、温度缺失均不改状态；
  边界 `thAgeMs==5000` 正常处理；恢复新鲜样本后才解除；
- 阈值校验：范围 `[-40,85]`、差值 `≥1.0`（含边界合法值）、`NaN/Infinity` 拒绝；
  拒绝时不落盘、不重估、保留旧配置；
- 落盘失败：`store.save` 返回 false → `SaveResult.SaveFailed`，内存阈值不变更、
  不重估，后续 observe 仍按旧阈值判定；
- 读回校验：`loadValidatedOrDefault` 对 null/超界/差值非法数据回退默认 30.0/5.0，
  合法数据原样返回；
- 事件模型：高温事件 `direction==HIGH`、低温事件 `direction==LOW`，事件携带
  触发温度与该方向阈值；高温解除+低温激活同帧产生两条方向级事件；
- 改阈值重估四条规则：NORMAL→ACTIVE（冷却空闲通知 / 冷却受限仅横幅）、
  ACTIVE→ACTIVE（不重通知、用「到点即再通知」证明冷却未重置）、ACTIVE→NORMAL（解除不通知）、
  NORMAL→NORMAL（无变化）；最近温度无效时用上一有效温度重估（反证用例）；从未有有效温度只落盘；
- `ThresholdStore` 落盘与读回。

## 已知限制与待协调事项

1. **v1 仅前台提醒**：退后台即停止轮询（§6.5），锁屏/后台常驻提醒为 v2（前台服务 +
   `FOREGROUND_SERVICE_DATA_SYNC`）。
2. **挂接点未落地**：按交付纪律本模块未改 `TelemetryViewModel.kt` / `TelemetryScreen.kt` /
   `MainActivity.kt` / `ThresholdStoreImpl`；Android 13+ 运行时授权请求、
   `canNotify()` 三条件与 `SaveFailed`/`ThresholdEvent` 消费需在集成阶段接入并验收
   （Manifest `POST_NOTIFICATIONS` 声明已完成，commit 3ca476a）。
3. **冷却跨解除生效**：冷却时间戳在解除后保留（否则 §6.2「改阈值重估 NORMAL→ACTIVE 受冷却约束」
   不可达）；「解除后再次越界立即触发」语义为触发事件立即（横幅即时），系统通知仍受该方向
   5 min 冷却约束。
4. `AlertNotifier` 使用框架 `Notification.Builder`（minSdk 26，无需 `NotificationCompat`），
   小图标暂用系统 `android.R.drawable.ic_dialog_alert`，未新增 res 资源；如需品牌图标在集成阶段替换。
5. 通知点击不打开 Activity（无 `contentIntent`）：v1 前台场景用户已在界面，横幅即主提示。
