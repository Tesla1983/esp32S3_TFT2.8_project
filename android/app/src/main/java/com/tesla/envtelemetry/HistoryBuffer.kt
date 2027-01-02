package com.tesla.envtelemetry

/**
 * M2 历史曲线模块：600 点环形缓冲（纯 JVM，无 Android 依赖，便于单元测试）。
 *
 * 断点规则（docs/android-app-plan.md §6.3 / §7-M2）：
 *  1. 设备重启/回绕：样本 `uptimeMs < 上一点 uptimeMs` ⇒ 插入断点（新段横轴位置由
 *     手机单调时钟自然落在旧段右侧，无需重置任何基线）；
 *  2. 单次相等容错：`uptimeMs == 上一点` 单次相等视为重复采样抖动——该样本**不入缓冲**、
 *     **不断线**；连续 ≥2 次相等才判定异常并插入断点（断点前的该样本作为新段起点入缓冲）；
 *  3. 长期断线：调用方传入单调时钟时刻 `nowMs`（Android 上用 `SystemClock.elapsedRealtime()`，
 *     通过 Long 参数注入，禁止使用 wall clock），距上次成功样本时刻 > 10000 ms ⇒ 插入断点；
 *  4. 字段无效按独立有效位断开：温湿度一组按 `thValid`，气压按 `pressureValid`；
 *     无效字段不产生曲线点，且该指标序列在该样本处断开（前后不连线）。
 *
 * 重要约定（调用方保证，见 §6.6 三路分流）：`ParseResult.InvalidProtocol` 与网络失败的响应
 * **绝不调用 [append]**——只有 `ParseResult.Valid` / `ParseResult.Stale` 才允许入缓冲；
 * Stale 样本（age > 5000 ms 或年龄字段缺失）可入缓冲并带 stale 标记（§6.3）。
 *
 * 线程模型：非线程安全，约定仅在主线程（UI/ViewModel 主协程）读写。
 * 仅内存，App 退出即清空，不落盘。
 */

/** 曲线指标枚举：温度 / 湿度 / 气压三选一切换。 */
enum class ChartMetric { TEMPERATURE, HUMIDITY, PRESSURE }

/**
 * 曲线点：`monotonicMs` 为该样本入缓冲时由调用方注入的**手机单调时钟**时刻
 * （Android：`SystemClock.elapsedRealtime()`，禁止 wall clock）。所有段的点共用同一
 * 单调时钟刻度，图表按全体点的 `monotonicMs` 最小/最大值做**统一横轴**——设备重启后的
 * 新段不会与旧段时间位置重叠，而是自然排在旧段右侧；断点段之间不连线但先后顺序真实。
 * `stale` 为该点对应字段组的陈旧标记。
 */
data class ChartPoint(
    val monotonicMs: Long,
    val value: Double,
    val stale: Boolean,
)

/** 分段序列：断点之间的可连线片段；段与段之间不连线。 */
data class HistorySegment(val points: List<ChartPoint>)

/**
 * 曲线缓冲样本（与解析模型 [TelemetrySample] 字段对齐，额外派生陈旧标记）。
 * 温度/湿度/气压数值均可空；数值为 null 或对应 valid 位为 false 时该字段组无效。
 */
data class HistorySample(
    val uptimeMs: Long,
    val temperatureC: Double?,
    val humidityPct: Double?,
    val pressureKpa: Double?,
    val thValid: Boolean,
    val pressureValid: Boolean,
    val thAgeMs: Long?,
    val pressureAgeMs: Long?,
) {
    /** 温湿度组陈旧：valid 但年龄缺失/非法（视为陈旧）或 age > 5000 ms。 */
    val thStale: Boolean
        get() = thValid && (thAgeMs == null || thAgeMs > STALE_AGE_MS)

    /** 气压组陈旧：valid 但年龄缺失/非法（视为陈旧）或 age > 5000 ms。 */
    val pressureStale: Boolean
        get() = pressureValid && (pressureAgeMs == null || pressureAgeMs > STALE_AGE_MS)

    /** 任一字段组陈旧即为陈旧样本（可入曲线，界面标陈旧，不进阈值状态机）。 */
    val stale: Boolean
        get() = thStale || pressureStale

    companion object {
        /** 新鲜度阈值（§3）：age <= 5000 ms 才算新鲜。 */
        const val STALE_AGE_MS = 5000L

        /** 从既有解析模型转换（`ParseResult.Valid` / `Stale` 的 sample 均可）。 */
        fun from(s: TelemetrySample): HistorySample = HistorySample(
            uptimeMs = s.uptimeMs,
            temperatureC = s.temperatureC,
            humidityPct = s.humidityPct,
            pressureKpa = s.pressureKpa,
            thValid = s.thValid,
            pressureValid = s.pressureValid,
            thAgeMs = s.thAgeMs,
            pressureAgeMs = s.pressureAgeMs,
        )
    }
}

/**
 * 600 点环形历史缓冲：满后覆盖最旧；`snapshot` 输出按断点切分的可连线分段序列。
 *
 * @param capacity 缓冲容量，默认 600（2 s 间隔 ≈ 20 分钟）。
 */
class HistoryBuffer(private val capacity: Int = DEFAULT_CAPACITY) {

    private class Entry(val sample: HistorySample, val breakBefore: Boolean, val nowMs: Long)

    private val entries = ArrayDeque<Entry>(capacity)
    private var lastUptimeMs: Long? = null
    private var equalUptimeCount = 0
    private var lastAppendAtMs: Long? = null

    /** 当前缓冲内样本数（含被跳过的单次相等样本之外的所有已存样本）。 */
    val size: Int
        get() = entries.size

    /**
     * 追加一条样本。`nowMs` 必须是单调时钟时刻（Android：`SystemClock.elapsedRealtime()`）。
     *
     * 调用方保证：仅 `ParseResult.Valid` / `ParseResult.Stale` 调用本方法；
     * `InvalidProtocol` 不入缓冲（协议异常 ≠ 断线，见 §6.6）。
     */
    fun append(sample: HistorySample, nowMs: Long) {
        require(capacity > 0) { "capacity must be positive" }
        var breakBefore = false
        val last = lastUptimeMs
        if (last != null) {
            if (sample.uptimeMs < last) {
                // 规则①：设备重启 / uptime 回退 ⇒ 断点并重置基线
                breakBefore = true
                equalUptimeCount = 0
            } else if (sample.uptimeMs == last) {
                equalUptimeCount++
                if (equalUptimeCount >= EQUAL_BREAK_COUNT) {
                    // 规则②：连续 ≥2 次相等 ⇒ 异常，插入断点（本样本作为新段起点入缓冲）
                    breakBefore = true
                    equalUptimeCount = 0
                } else {
                    // 规则②：单次相等 ⇒ 重复采样抖动容错：不入缓冲、不断线
                    lastAppendAtMs = nowMs
                    return
                }
            } else {
                equalUptimeCount = 0
            }
            // 规则③：长期断线（单调时钟判定，不用“失败 N 次”近似）
            val lastAt = lastAppendAtMs
            if (lastAt != null && nowMs - lastAt > GAP_BREAK_MS) {
                breakBefore = true
            }
        }
        if (entries.size >= capacity) {
            entries.removeFirst() // 环形缓冲：满后覆盖最旧
        }
        entries.addLast(Entry(sample, breakBefore, nowMs))
        lastUptimeMs = sample.uptimeMs
        lastAppendAtMs = nowMs
    }

    /**
     * 输出指定指标的分段序列（断点之间的可连线片段）。
     * 每个点携带入缓冲时的单调时钟时刻 [ChartPoint.monotonicMs]，跨段共用统一时间刻度。
     * 字段无效（valid 位 false 或数值 null）的样本在该指标上不产生点，并使该指标序列断开。
     */
    fun snapshot(metric: ChartMetric): List<HistorySegment> {
        val raw = mutableListOf<MutableList<ChartPoint>>()
        var current: MutableList<ChartPoint>? = null
        for (entry in entries) {
            if (entry.breakBefore) {
                current = null
            }
            val value = valueOf(entry.sample, metric)
            if (value == null) {
                // 规则④：字段无效 ⇒ 该指标独立断开，不产生点
                current = null
                continue
            }
            if (current == null) {
                current = mutableListOf()
                raw.add(current)
            }
            current.add(
                ChartPoint(
                    monotonicMs = entry.nowMs,
                    value = value,
                    stale = staleOf(entry.sample, metric),
                ),
            )
        }
        return raw.map { HistorySegment(it.toList()) }
    }

    /** 输出全部三个指标的分段序列（供 ViewModel 一次性刷新 StateFlow）。 */
    fun snapshotAll(): Map<ChartMetric, List<HistorySegment>> =
        ChartMetric.entries.associateWith { snapshot(it) }

    /** 清空缓冲并重置全部断点基线状态。 */
    fun clear() {
        entries.clear()
        lastUptimeMs = null
        equalUptimeCount = 0
        lastAppendAtMs = null
    }

    private fun valueOf(s: HistorySample, metric: ChartMetric): Double? = when (metric) {
        ChartMetric.TEMPERATURE -> if (s.thValid) s.temperatureC else null
        ChartMetric.HUMIDITY -> if (s.thValid) s.humidityPct else null
        ChartMetric.PRESSURE -> if (s.pressureValid) s.pressureKpa else null
    }

    private fun staleOf(s: HistorySample, metric: ChartMetric): Boolean = when (metric) {
        ChartMetric.TEMPERATURE, ChartMetric.HUMIDITY -> s.thStale
        ChartMetric.PRESSURE -> s.pressureStale
    }

    companion object {
        /** 默认 600 点（2 s 间隔 ≈ 20 分钟），满后覆盖最旧。 */
        const val DEFAULT_CAPACITY = 600

        /** 无成功样本超过 10 s ⇒ 断点（严格大于）。 */
        const val GAP_BREAK_MS = 10_000L

        /** uptime_ms 连续相等达到该次数即判异常断点。 */
        const val EQUAL_BREAK_COUNT = 2
    }
}
