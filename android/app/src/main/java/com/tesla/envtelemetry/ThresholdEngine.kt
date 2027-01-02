package com.tesla.envtelemetry

/**
 * M3 阈值提醒引擎（纯 JVM，无 Android 依赖，可被 JVM 单测直接覆盖）。
 *
 * 设计要点（android-app-plan.md §6.2 / §7-M3）：
 * - 高温、低温各自独立状态机 NORMAL ↔ ACTIVE：
 *   - 高温激活 `temperatureC > high`（`T == high` 不激活）；解除 `temperatureC <= high - 0.5`
 *     （`T == high - 0.5` 即解除）；
 *   - 低温激活 `temperatureC < low`（`T == low` 不激活）；解除 `temperatureC >= low + 0.5`
 *     （`T == low + 0.5` 即解除）；
 * - 仅处理新鲜样本：`thValid == true && thAgeMs != null && thAgeMs <= 5000`；
 *   无效 / 陈旧样本不改状态、不触发通知（§6.6 三路分流）；
 * - 通知冷却：每方向独立 5 分钟，时刻由调用方注入单调 `nowMs`
 *   （集成层传 `SystemClock.elapsedRealtime()`；引擎内部禁止读时钟，保持纯函数可测）；
 *   持续越界（ACTIVE→ACTIVE）期间按冷却决定是否再次通知；解除后再次越界立即触发
 *   （横幅立即，系统通知仍受该方向冷却约束）；
 * - 阈值校验：`high/low ∈ [-40, 85]` 且 `high - low >= 1.0`（校验失败拒保存、不落盘、不重估）；
 * - 改阈值重估：校验通过并保存后，用最近一次有效温度同时重估两个状态机：
 *   NORMAL→ACTIVE 横幅立即、通知受冷却约束；ACTIVE→ACTIVE 不重新通知、不重置冷却；
 *   ACTIVE→NORMAL 解除不通知；NORMAL→NORMAL 无变化；最近温度无效/陈旧则只保存不改状态机。
 *
 * 时间注入约定：所有 `nowMs` 均为单调毫秒（`SystemClock.elapsedRealtime()`），
 * 本文件不得 import 任何 `android.*`。
 */

/** 阈值持久化接口；实现（SharedPreferences）留到集成阶段（见 android/docs-integration/M3_INTEGRATION.md）。 */
interface ThresholdStore {
    /** 保存阈值（调用前已通过 [ThresholdEngine.validate] 校验）。 */
    fun save(highC: Double, lowC: Double)

    /** 读取已保存阈值；从未保存过返回 null（调用方回落默认值）。 */
    fun load(): ThresholdEngine.Thresholds?
}

/** 单次观察 / 重估输出的动作，供 UI 层与 AlertNotifier 消费。 */
enum class ThresholdAction {
    /** 显示/保持横幅，并发系统通知。 */
    SHOW_BANNER_AND_NOTIFY,

    /** 仅显示/保持横幅（通知被该方向冷却约束拦截）。 */
    SHOW_BANNER_ONLY,

    /** 解除横幅（两方向均已恢复正常）。 */
    DISMISS,

    /** 无动作。 */
    NONE,
}

class ThresholdEngine(
    private val store: ThresholdStore? = null,
    initialHighC: Double = DEFAULT_HIGH_C,
    initialLowC: Double = DEFAULT_LOW_C,
) {

    data class Thresholds(val highC: Double, val lowC: Double)

    /** 保存阈值结果；[Rejected] 携带错误原因，供设置页直接展示。 */
    sealed interface SaveResult {
        data class Saved(val action: ThresholdAction) : SaveResult
        data class Rejected(val reason: String) : SaveResult
    }

    /** 单方向状态机的一步结果（内部用）。 */
    private enum class Step {
        NEW_ACTIVE_NOTIFIED,
        NEW_ACTIVE_COOLDOWN_BLOCKED,
        REPEAT_NOTIFY,
        STILL_ACTIVE,
        DISMISSED,
        NO_CHANGE,
    }

    private var thresholds = Thresholds(initialHighC, initialLowC)
    private var highActive = false
    private var lowActive = false

    // 每方向最近一次系统通知时刻（null = 从未通知）。解除不清除时间戳：
    // 冷却约束跨解除持续有效（§6.2 改阈值重估 NORMAL→ACTIVE 受冷却约束的前提）。
    private var highLastNotifyMs: Long? = null
    private var lowLastNotifyMs: Long? = null

    /** 最近一次新鲜样本的温度；改阈值重估使用，无效/陈旧时保持不变（可为 null）。 */
    private var lastFreshTempC: Double? = null

    val isHighActive: Boolean get() = highActive
    val isLowActive: Boolean get() = lowActive

    /** 任一方向 ACTIVE 即显示横幅。 */
    val isBannerActive: Boolean get() = highActive || lowActive

    val currentThresholds: Thresholds get() = thresholds

    /**
     * 阈值校验：合法返回 null；非法返回错误原因（设置页直接展示，不落盘不重估）。
     * 规则：`high/low ∈ [-40, 85]` 且 `high - low >= 1.0`。
     */
    fun validate(highC: Double, lowC: Double): String? {
        if (!highC.isFinite() || !lowC.isFinite()) {
            return "阈值必须为有限数值"
        }
        if (highC < MIN_C || highC > MAX_C) {
            return "高温阈值须在 [$MIN_C, $MAX_C] ℃ 内（当前 $highC ℃）"
        }
        if (lowC < MIN_C || lowC > MAX_C) {
            return "低温阈值须在 [$MIN_C, $MAX_C] ℃ 内（当前 $lowC ℃）"
        }
        if (highC - lowC < MIN_GAP_C) {
            return "高温与低温差值须 ≥ $MIN_GAP_C ℃（当前差 ${(highC - lowC)} ℃）"
        }
        return null
    }

    /**
     * 每次收到解析结果后调用（ViewModel 在 classify 之后）。
     * 非新鲜样本（`thValid=false`、`thAgeMs` 缺失或 `> 5000`、温度缺失）直接返回
     * [ThresholdAction.NONE]，不改变任何状态。
     */
    fun observe(sample: TelemetrySample, nowMs: Long): ThresholdAction {
        val tempC = freshTempC(sample) ?: return ThresholdAction.NONE
        lastFreshTempC = tempC
        val highStep = step(tempC, nowMs, active = highActive, isHigh = true, allowRepeatNotify = true)
        val lowStep = step(tempC, nowMs, active = lowActive, isHigh = false, allowRepeatNotify = true)
        return combine(highStep, lowStep)
    }

    /**
     * 保存阈值（设置页「保存」入口）：
     * - 校验失败：返回 [SaveResult.Rejected]，不落盘、不重估；
     * - 校验通过：落盘（[ThresholdStore.save]），并用最近一次有效温度同时重估两个状态机；
     *   最近温度无效/陈旧（[lastFreshTempC] 为 null）则只保存阈值、不改变状态机。
     */
    fun saveThresholds(highC: Double, lowC: Double, nowMs: Long): SaveResult {
        val reason = validate(highC, lowC)
        if (reason != null) return SaveResult.Rejected(reason)
        thresholds = Thresholds(highC, lowC)
        store?.save(highC, lowC)
        val tempC = lastFreshTempC
            ?: return SaveResult.Saved(ThresholdAction.NONE) // 只保存，不改状态机
        // 重估：ACTIVE→ACTIVE 不重新通知（allowRepeatNotify = false）、不重置冷却
        val highStep = step(tempC, nowMs, active = highActive, isHigh = true, allowRepeatNotify = false)
        val lowStep = step(tempC, nowMs, active = lowActive, isHigh = false, allowRepeatNotify = false)
        return SaveResult.Saved(combine(highStep, lowStep))
    }

    /**
     * 单方向状态机一步。
     * `allowRepeatNotify=false` 时（改阈值重估），持续越界不重新通知、不重置冷却。
     */
    private fun step(tempC: Double, nowMs: Long, active: Boolean, isHigh: Boolean, allowRepeatNotify: Boolean): Step {
        val th = if (isHigh) thresholds.highC else thresholds.lowC
        // 激活：T > high / T < low；保持：T > high-0.5 / T < low+0.5（边界严格，== 即解除/不激活）
        val willBeActive = if (active) {
            if (isHigh) tempC > th - HYSTERESIS_C else tempC < th + HYSTERESIS_C
        } else {
            if (isHigh) tempC > th else tempC < th
        }
        val lastNotify = if (isHigh) highLastNotifyMs else lowLastNotifyMs
        val canNotify = lastNotify == null || nowMs - lastNotify >= NOTIFY_COOLDOWN_MS

        return when {
            !active && willBeActive -> {
                markActive(isHigh, true)
                if (canNotify) {
                    markNotified(isHigh, nowMs)
                    Step.NEW_ACTIVE_NOTIFIED
                } else {
                    Step.NEW_ACTIVE_COOLDOWN_BLOCKED
                }
            }
            active && willBeActive -> {
                if (allowRepeatNotify && canNotify) {
                    markNotified(isHigh, nowMs)
                    Step.REPEAT_NOTIFY
                } else {
                    Step.STILL_ACTIVE
                }
            }
            active && !willBeActive -> {
                markActive(isHigh, false) // 解除：状态清除；冷却时间戳保留
                Step.DISMISSED
            }
            else -> Step.NO_CHANGE
        }
    }

    /** 合并两个方向的一步结果为对外的 [ThresholdAction]。 */
    private fun combine(high: Step, low: Step): ThresholdAction = when {
        high == Step.NEW_ACTIVE_NOTIFIED || high == Step.REPEAT_NOTIFY ||
            low == Step.NEW_ACTIVE_NOTIFIED || low == Step.REPEAT_NOTIFY ->
            ThresholdAction.SHOW_BANNER_AND_NOTIFY
        high == Step.NEW_ACTIVE_COOLDOWN_BLOCKED || low == Step.NEW_ACTIVE_COOLDOWN_BLOCKED ->
            ThresholdAction.SHOW_BANNER_ONLY
        (high == Step.DISMISSED || low == Step.DISMISSED) && !isBannerActive -> ThresholdAction.DISMISS
        else -> ThresholdAction.NONE // STILL_ACTIVE（横幅已显示）、NO_CHANGE、解除后另一方向仍 ACTIVE
    }

    private fun markActive(isHigh: Boolean, value: Boolean) {
        if (isHigh) highActive = value else lowActive = value
    }

    private fun markNotified(isHigh: Boolean, nowMs: Long) {
        if (isHigh) highLastNotifyMs = nowMs else lowLastNotifyMs = nowMs
    }

    private fun freshTempC(sample: TelemetrySample): Double? {
        if (!sample.thValid) return null
        val age = sample.thAgeMs ?: return null
        if (age > FRESH_AGE_MS) return null
        return sample.temperatureC
    }

    companion object {
        const val DEFAULT_HIGH_C = 30.0
        const val DEFAULT_LOW_C = 5.0
        const val MIN_C = -40.0
        const val MAX_C = 85.0
        const val HYSTERESIS_C = 0.5
        const val MIN_GAP_C = 1.0
        const val FRESH_AGE_MS = 5000L
        const val NOTIFY_COOLDOWN_MS = 5L * 60L * 1000L
    }
}
