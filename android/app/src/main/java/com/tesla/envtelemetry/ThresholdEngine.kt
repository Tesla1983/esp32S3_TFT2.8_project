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
 * - 落盘失败处理：`store.save` 返回 false 时返回 `SaveResult.SaveFailed`，
 *   内存阈值与状态机均不变更、不重估；`load` 读回数据须经校验，非法回退默认 30.0/5.0；
 * - 改阈值重估：校验通过并保存后，用最近一次有效温度同时重估两个状态机：
 *   NORMAL→ACTIVE 横幅立即、通知受冷却约束；ACTIVE→ACTIVE 不重新通知、不重置冷却；
 *   ACTIVE→NORMAL 解除不通知；NORMAL→NORMAL 无变化；最近温度无效/陈旧则只保存不改状态机。
 *
 * 时间注入约定：所有 `nowMs` 均为单调毫秒（`SystemClock.elapsedRealtime()`），
 * 本文件不得 import 任何 `android.*`。
 */

/** 阈值持久化接口；实现（SharedPreferences）留到集成阶段（见 android/docs-integration/M3_INTEGRATION.md）。 */
interface ThresholdStore {
    /**
     * 保存阈值（调用前已通过 [ThresholdEngine.validate] 校验）。
     * 返回 `true` 表示持久化成功；返回 `false` 表示写入失败（调用方不更新内存阈值、不重估）。
     */
    fun save(highC: Double, lowC: Double): Boolean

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

/** 越界方向（高温 / 低温）。 */
enum class Direction { HIGH, LOW }

/**
 * 单方向带上下文的事件：集成层据此知道通知方向（高温/低温）与通知内容所需的温度、阈值。
 * [action] 保留 [ThresholdAction] 原有语义（横幅/通知/冷却规则不变）。
 */
data class ThresholdEvent(
    /** 事件方向：HIGH = 越高温阈值，LOW = 越低温阈值。 */
    val direction: Direction,

    /** 该方向的动作（SHOW_BANNER_AND_NOTIFY / SHOW_BANNER_ONLY / DISMISS）。 */
    val action: ThresholdAction,

    /** 触发时温度（无效样本为 null；本次实现中事件仅在有效样本路径产生，故非 null）。 */
    val currentTemperature: Double?,

    /** 该方向阈值（产生事件时所用配置的高/低阈值）。 */
    val thresholdTemperature: Double?,
)

/**
 * 一次 observe / 改阈值重估的完整结果：
 * - [events]：本触发的方向级事件列表；双方向同时动作（如高温解除 + 低温激活）时含两条，
 *   顺序为 HIGH 在前、LOW 在后；
 * - [bannerActive]：处理后横幅是否应显示（任一方向 ACTIVE）。
 */
data class ThresholdResult(
    val events: List<ThresholdEvent>,
    val bannerActive: Boolean,
)

class ThresholdEngine(
    private val store: ThresholdStore? = null,
    initialHighC: Double = DEFAULT_HIGH_C,
    initialLowC: Double = DEFAULT_LOW_C,
) {

    data class Thresholds(val highC: Double, val lowC: Double)

    /** 保存阈值结果；[Rejected] 携带错误原因，供设置页直接展示。 */
    sealed interface SaveResult {
        /** 保存成功（含落盘成功后的重估结果；无有效温度时 events 为空）。 */
        data class Saved(val result: ThresholdResult) : SaveResult

        /** 落盘失败：内存阈值与状态机均未变更，可提示用户重试。 */
        data class SaveFailed(val reason: String) : SaveResult

        /** 校验失败：携带错误原因，不落盘、不重估。 */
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
     * 空事件列表（等价 NONE），不改变任何状态；[ThresholdResult.bannerActive] 保持当前横幅状态。
     */
    fun observe(sample: TelemetrySample, nowMs: Long): ThresholdResult {
        val tempC = freshTempC(sample) ?: return ThresholdResult(emptyList(), isBannerActive)
        lastFreshTempC = tempC
        val highStep = step(tempC, nowMs, active = highActive, isHigh = true, allowRepeatNotify = true)
        val lowStep = step(tempC, nowMs, active = lowActive, isHigh = false, allowRepeatNotify = true)
        return buildResult(highStep, lowStep, tempC)
    }

    /**
     * 保存阈值（设置页「保存」入口），顺序：validate → store.save → 成功才更新内存并重估：
     * - 校验失败：返回 [SaveResult.Rejected]，不落盘、不重估；
     * - 落盘失败（[ThresholdStore.save] 返回 false）：返回 [SaveResult.SaveFailed]，
     *   **不更新内存阈值、不重估**（内存配置与状态机保持原样）；
     * - 落盘成功：更新内存阈值，并用最近一次有效温度同时重估两个状态机；
     *   最近温度无效/陈旧（[lastFreshTempC] 为 null）则只保存阈值、不改变状态机（events 为空）。
     */
    fun saveThresholds(highC: Double, lowC: Double, nowMs: Long): SaveResult {
        val reason = validate(highC, lowC)
        if (reason != null) return SaveResult.Rejected(reason)
        val persisted = store?.save(highC, lowC) ?: true // 无 store：纯内存引擎视为成功
        if (!persisted) {
            return SaveResult.SaveFailed(
                "阈值持久化失败：内存配置未变更（high=${thresholds.highC}, low=${thresholds.lowC}），请重试",
            )
        }
        thresholds = Thresholds(highC, lowC)
        val tempC = lastFreshTempC
            ?: return SaveResult.Saved(ThresholdResult(emptyList(), isBannerActive)) // 只保存，不改状态机
        // 重估：ACTIVE→ACTIVE 不重新通知（allowRepeatNotify = false）、不重置冷却
        val highStep = step(tempC, nowMs, active = highActive, isHigh = true, allowRepeatNotify = false)
        val lowStep = step(tempC, nowMs, active = lowActive, isHigh = false, allowRepeatNotify = false)
        return SaveResult.Saved(buildResult(highStep, lowStep, tempC))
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

    /** 把两方向的步骤转为方向级事件列表 + 横幅状态（HIGH 事件在前、LOW 在后）。 */
    private fun buildResult(high: Step, low: Step, tempC: Double): ThresholdResult {
        val highEvent = toEvent(high, Direction.HIGH, thresholds.highC, tempC)
        val lowEvent = toEvent(low, Direction.LOW, thresholds.lowC, tempC)
        return ThresholdResult(
            events = listOfNotNull(highEvent, lowEvent),
            bannerActive = isBannerActive,
        )
    }

    /** 单方向步骤 → 事件；STILL_ACTIVE / NO_CHANGE 无对外动作，返回 null。 */
    private fun toEvent(step: Step, direction: Direction, thresholdC: Double, tempC: Double): ThresholdEvent? = when (step) {
        Step.NEW_ACTIVE_NOTIFIED, Step.REPEAT_NOTIFY ->
            ThresholdEvent(direction, ThresholdAction.SHOW_BANNER_AND_NOTIFY, tempC, thresholdC)
        Step.NEW_ACTIVE_COOLDOWN_BLOCKED ->
            ThresholdEvent(direction, ThresholdAction.SHOW_BANNER_ONLY, tempC, thresholdC)
        Step.DISMISSED ->
            ThresholdEvent(direction, ThresholdAction.DISMISS, tempC, thresholdC)
        Step.STILL_ACTIVE, Step.NO_CHANGE -> null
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

        /**
         * 读取持久化阈值并经 [ThresholdEngine.validate] 校验：
         * 从未保存（load 返回 null）或读回数据非法（被篡改/历史脏数据）时，
         * 回退默认阈值 30.0/5.0。集成层构造引擎前调用：
         * `ThresholdEngine(store, loadValidatedOrDefault(store))`。
         */
        fun loadValidatedOrDefault(store: ThresholdStore): Thresholds {
            val loaded = store.load() ?: return Thresholds(DEFAULT_HIGH_C, DEFAULT_LOW_C)
            val valid = ThresholdEngine().validate(loaded.highC, loaded.lowC) == null
            return if (valid) loaded else Thresholds(DEFAULT_HIGH_C, DEFAULT_LOW_C)
        }
    }
}
