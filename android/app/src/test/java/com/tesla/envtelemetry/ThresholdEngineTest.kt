package com.tesla.envtelemetry

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * M3 ThresholdEngine 纯 JVM 单元测试（JUnit4，同步，无协程、无 Android 依赖）。
 * 覆盖：边界（==阈值不激活 / ==回差线解除）、回差、冷却、无效/陈旧样本、
 * 阈值冲突拒绝、改阈值重估四条规则、方向独立冷却、ThresholdStore 落盘、
 * 落盘失败不更新内存不重估、load 非法数据回退默认、事件方向与温度/阈值携带。
 */
class ThresholdEngineTest {

    // ---------- 构造工具 ----------

    private fun sample(tempC: Double?, thValid: Boolean = true, thAgeMs: Long? = 100L) =
        TelemetrySample(
            uptimeMs = 1000L,
            temperatureC = tempC,
            humidityPct = 50.0,
            thValid = thValid,
            thAgeMs = thAgeMs,
            thSeq = 1L,
            pressureKpa = null,
            pressureValid = false,
            pressureAgeMs = null,
            pressureSeq = null,
        )

    private class FakeStore : ThresholdStore {
        var saved: Pair<Double, Double>? = null
        var failSave = false
        override fun save(highC: Double, lowC: Double): Boolean {
            if (failSave) return false // 模拟持久化失败：不落盘
            saved = highC to lowC
            return true
        }
        override fun load(): ThresholdEngine.Thresholds? =
            saved?.let { ThresholdEngine.Thresholds(it.first, it.second) }
    }

    private fun engine(store: ThresholdStore? = null): ThresholdEngine =
        ThresholdEngine(store = store, initialHighC = 30.0, initialLowC = 5.0)

    private val COOL = ThresholdEngine.NOTIFY_COOLDOWN_MS

    /** 观察一次并取方向级动作列表（便于沿用既有按动作断言）。 */
    private fun ThresholdEngine.observeActions(sample: TelemetrySample, nowMs: Long): List<ThresholdAction> =
        observe(sample, nowMs).events.map { it.action }

    // ---------- 高温边界 ----------

    @Test
    fun tempEqualToHighDoesNotActivate() {
        val e = engine()
        val result = e.observe(sample(30.0), nowMs = 0L)
        assertTrue(result.events.isEmpty()) // 等价 NONE：无事件
        assertFalse(result.bannerActive)
        assertFalse(e.isHighActive)
        assertFalse(e.isBannerActive)
    }

    @Test
    fun highActivatesStrictlyAboveThreshold() {
        val e = engine()
        val result = e.observe(sample(30.01), 0L)
        assertEquals(listOf(ThresholdAction.SHOW_BANNER_AND_NOTIFY), result.events.map { it.action })
        assertTrue(result.bannerActive)
        assertTrue(e.isHighActive)
        assertTrue(e.isBannerActive)
    }

    @Test
    fun highDismissesAtExactHysteresisLine() {
        val e = engine()
        e.observe(sample(30.1), 0L) // ACTIVE
        assertTrue(e.observeActions(sample(29.8), 1000L).isEmpty()) // (29.8, 29.5] 区间仍 ACTIVE，无事件
        assertTrue(e.isHighActive)
        assertEquals(listOf(ThresholdAction.DISMISS), e.observeActions(sample(29.5), 2000L)) // == high - 0.5 即解除
        assertFalse(e.isHighActive)
        assertFalse(e.isBannerActive)
    }

    // ---------- 低温边界 ----------

    @Test
    fun tempEqualToLowDoesNotActivate() {
        val e = engine()
        assertTrue(e.observeActions(sample(5.0), 0L).isEmpty())
        assertFalse(e.isLowActive)
    }

    @Test
    fun lowActivatesStrictlyBelowThresholdAndDismissesAtHysteresis() {
        val e = engine()
        assertEquals(listOf(ThresholdAction.SHOW_BANNER_AND_NOTIFY), e.observeActions(sample(4.99), 0L))
        assertTrue(e.isLowActive)
        assertTrue(e.observeActions(sample(5.4), 1000L).isEmpty()) // < low + 0.5 仍 ACTIVE，无事件
        assertTrue(e.isLowActive)
        assertEquals(listOf(ThresholdAction.DISMISS), e.observeActions(sample(5.5), 2000L)) // == low + 0.5 即解除
        assertFalse(e.isLowActive)
        assertFalse(e.isBannerActive)
    }

    // ---------- 回差防抖 ----------

    @Test
    fun hysteresisPreventsChatterAroundThreshold() {
        val e = engine()
        e.observe(sample(30.2), 0L) // ACTIVE + notify
        // 在 (high-0.5, high] 区间抖动：状态保持 ACTIVE，不解除也不重新激活
        for (t in 1L..5L) {
            assertTrue(e.observeActions(sample(if (t % 2L == 0L) 29.7 else 30.0), t * 1000L).isEmpty())
        }
        assertTrue(e.isHighActive)
    }

    // ---------- 冷却 ----------

    @Test
    fun continuousActiveWithinCooldownDoesNotRenotify() {
        val e = engine()
        assertEquals(listOf(ThresholdAction.SHOW_BANNER_AND_NOTIFY), e.observeActions(sample(31.0), 0L))
        assertTrue(e.observeActions(sample(31.5), COOL - 1).isEmpty())
    }

    @Test
    fun continuousActiveAfterCooldownRenotifies() {
        val e = engine()
        e.observe(sample(31.0), 0L)
        assertEquals(listOf(ThresholdAction.SHOW_BANNER_AND_NOTIFY), e.observeActions(sample(31.5), COOL))
        assertTrue(e.observeActions(sample(32.0), COOL + 1).isEmpty())
        assertEquals(listOf(ThresholdAction.SHOW_BANNER_AND_NOTIFY), e.observeActions(sample(32.0), 2 * COOL))
    }

    @Test
    fun recrossAfterDismissTriggersImmediatelyWhenCooldownExpired() {
        val e = engine()
        e.observe(sample(31.0), 0L) // ACTIVE + notify
        assertEquals(listOf(ThresholdAction.DISMISS), e.observeActions(sample(29.0), 1000L))
        // 冷却已过期（> 5 min）后再次越界：立即触发
        assertEquals(listOf(ThresholdAction.SHOW_BANNER_AND_NOTIFY), e.observeActions(sample(31.0), COOL + 2000L))
    }

    @Test
    fun recrossAfterDismissWithinCooldownShowsBannerOnly() {
        val e = engine()
        e.observe(sample(31.0), 0L) // notify
        e.observe(sample(29.0), 1000L) // DISMISS（冷却时间戳保留）
        // 冷却未过期再次越界：横幅立即、通知被约束
        assertEquals(listOf(ThresholdAction.SHOW_BANNER_ONLY), e.observeActions(sample(31.0), 60_000L))
    }

    @Test
    fun cooldownsAreIndependentPerDirection() {
        val e = engine()
        // t=0：高温激活并通知
        e.observe(sample(31.0), 0L)
        // t=1s：温度骤降到低温区：低温激活立即通知（不受高温冷却影响），高温同时解除
        val actions = e.observeActions(sample(4.0), 1000L)
        assertTrue(ThresholdAction.SHOW_BANNER_AND_NOTIFY in actions) // 低温激活通知
        assertTrue(ThresholdAction.DISMISS in actions) // 高温解除
        assertTrue(e.isLowActive)
        assertFalse(e.isHighActive)
        // 高温解除、低温横幅仍在
        assertTrue(e.isBannerActive)
    }

    // ---------- 无效 / 陈旧样本 ----------

    @Test
    fun invalidSampleDoesNotChangeState() {
        val e = engine()
        e.observe(sample(31.0), 0L)
        assertTrue(e.isHighActive)
        val result = e.observe(sample(20.0, thValid = false), 1000L)
        assertTrue(result.events.isEmpty())
        assertTrue(result.bannerActive) // 横幅状态保持
        assertTrue(e.isHighActive) // 状态不变
        assertTrue(e.isBannerActive)
    }

    @Test
    fun staleSampleDoesNotChangeState() {
        val e = engine()
        assertTrue(e.observeActions(sample(31.0, thAgeMs = 5001L), 0L).isEmpty())
        assertFalse(e.isHighActive)
        // 边界：age == 5000 仍新鲜，正常处理
        assertEquals(listOf(ThresholdAction.SHOW_BANNER_AND_NOTIFY), e.observeActions(sample(31.0, thAgeMs = 5000L), 1000L))
        assertTrue(e.isHighActive)
    }

    @Test
    fun missingAgeOrMissingTempDoesNotChangeState() {
        val e = engine()
        assertTrue(e.observeActions(sample(31.0, thAgeMs = null), 0L).isEmpty())
        assertFalse(e.isHighActive)
        assertTrue(e.observeActions(sample(null), 1000L).isEmpty())
        assertFalse(e.isLowActive)
    }

    @Test
    fun freshSampleAfterInvalidRecoversNormally() {
        val e = engine()
        e.observe(sample(31.0), 0L)
        e.observe(sample(null, thValid = false), 1000L) // 无效：不解除
        assertTrue(e.isHighActive)
        assertEquals(listOf(ThresholdAction.DISMISS), e.observeActions(sample(20.0), 2000L)) // 恢复新鲜样本才解除
        assertFalse(e.isHighActive)
    }

    // ---------- 阈值校验与拒绝保存 ----------

    @Test
    fun validThresholdsPass() {
        val e = engine()
        assertNull(e.validate(30.0, 5.0))
        assertNull(e.validate(6.0, 5.0)) // 差值恰为 1.0 合法
        assertNull(e.validate(-39.0, -40.0)) // 下界 -40：high=-39 ≥ low=-40，差 1.0 合法
        assertNull(e.validate(85.0, 84.0))
    }

    @Test
    fun conflictingOrOutOfRangeThresholdsRejected() {
        val e = engine()
        assertTrue(e.validate(10.0, 10.0)?.contains("差值") == true) // 差 0
        assertTrue(e.validate(5.4, 5.0)?.contains("差值") == true) // 差 0.4 < 1.0
        assertTrue(e.validate(90.0, 5.0)?.contains("高温") == true) // 超上界
        assertTrue(e.validate(30.0, -45.0)?.contains("低温") == true) // 超下界
        assertTrue(e.validate(Double.NaN, 5.0) != null)
        assertTrue(e.validate(30.0, Double.POSITIVE_INFINITY) != null)
    }

    @Test
    fun rejectedSaveDoesNotPersistOrReevaluate() {
        val store = FakeStore()
        val e = engine(store)
        e.observe(sample(31.0), 0L) // 高温 ACTIVE + notify
        val result = e.saveThresholds(10.0, 10.0, nowMs = 1000L) // 冲突：差 0
        assertTrue(result is ThresholdEngine.SaveResult.Rejected)
        assertNull(store.saved) // 不落盘
        assertTrue(e.isHighActive) // 不重估：状态不变
        assertEquals(30.0, e.currentThresholds.highC, 0.0) // 保留旧配置
        assertEquals(5.0, e.currentThresholds.lowC, 0.0)
    }

    @Test
    fun savedThresholdsPersistToStore() {
        val store = FakeStore()
        val e = engine(store)
        val result = e.saveThresholds(28.0, 4.0, nowMs = 0L)
        assertTrue(result is ThresholdEngine.SaveResult.Saved)
        assertEquals(28.0 to 4.0, store.saved) // 已落盘
        assertEquals(ThresholdEngine.Thresholds(28.0, 4.0), store.load()) // 可读回
    }

    // ---------- 落盘失败（SaveResult.SaveFailed） ----------

    @Test
    fun storeSaveFailureDoesNotUpdateMemoryOrReevaluate() {
        val store = FakeStore().apply { failSave = true }
        val e = engine(store)
        e.observe(sample(31.0), 0L) // 高温 ACTIVE + notify
        val result = e.saveThresholds(28.0, 4.0, nowMs = 1000L)
        assertTrue(result is ThresholdEngine.SaveResult.SaveFailed)
        assertNull(store.saved) // 未落盘
        assertEquals(30.0, e.currentThresholds.highC, 0.0) // 内存阈值未更新
        assertEquals(5.0, e.currentThresholds.lowC, 0.0)
        assertTrue(e.isHighActive) // 未重估：状态机不变
        assertTrue(e.isBannerActive)
    }

    @Test
    fun storeSaveFailureKeepsOldThresholdsInSubsequentObservation() {
        val store = FakeStore().apply { failSave = true }
        val e = engine(store)
        e.saveThresholds(28.0, 4.0, nowMs = 0L) // 落盘失败
        // 若内存被错误更新为 28：28.5 > 27.5 会激活高温；正确行为（仍 30）：28.5 ≤ 30 不激活
        assertTrue(e.observeActions(sample(28.5), 1000L).isEmpty())
        assertFalse(e.isHighActive)
    }

    // ---------- load 校验与默认回退 ----------

    @Test
    fun loadValidatedOrDefaultFallsBackOnMissingOrInvalidData() {
        val store = FakeStore()
        val defaults = ThresholdEngine.Thresholds(ThresholdEngine.DEFAULT_HIGH_C, ThresholdEngine.DEFAULT_LOW_C)
        // 从未保存：回退默认
        assertEquals(defaults, ThresholdEngine.loadValidatedOrDefault(store))
        // 超上界（high=90）：非法 → 默认
        store.saved = 90.0 to 5.0
        assertEquals(defaults, ThresholdEngine.loadValidatedOrDefault(store))
        // 差值 0：非法 → 默认
        store.saved = 10.0 to 10.0
        assertEquals(defaults, ThresholdEngine.loadValidatedOrDefault(store))
        // 合法数据：原样返回
        store.saved = 28.0 to 4.0
        assertEquals(ThresholdEngine.Thresholds(28.0, 4.0), ThresholdEngine.loadValidatedOrDefault(store))
    }

    // ---------- 事件方向与上下文（ThresholdEvent） ----------

    @Test
    fun highEventCarriesHighDirectionWithCurrentAndThresholdTemperature() {
        val e = engine()
        val result = e.observe(sample(31.0), 0L)
        assertEquals(1, result.events.size)
        val event = result.events.single()
        assertEquals(Direction.HIGH, event.direction)
        assertEquals(ThresholdAction.SHOW_BANNER_AND_NOTIFY, event.action)
        assertEquals(31.0, event.currentTemperature!!, 0.0)
        assertEquals(30.0, event.thresholdTemperature!!, 0.0)
        assertTrue(result.bannerActive)
    }

    @Test
    fun lowEventCarriesLowDirectionWithCurrentAndThresholdTemperature() {
        val e = engine()
        val result = e.observe(sample(4.0), 0L)
        assertEquals(1, result.events.size)
        val event = result.events.single()
        assertEquals(Direction.LOW, event.direction)
        assertEquals(ThresholdAction.SHOW_BANNER_AND_NOTIFY, event.action)
        assertEquals(4.0, event.currentTemperature!!, 0.0)
        assertEquals(5.0, event.thresholdTemperature!!, 0.0)
        assertTrue(result.bannerActive)
    }

    @Test
    fun dismissEventCarriesCorrectDirectionAndTemperature() {
        val e = engine()
        e.observe(sample(31.0), 0L)
        val result = e.observe(sample(20.0), 1000L)
        val event = result.events.single()
        assertEquals(Direction.HIGH, event.direction)
        assertEquals(ThresholdAction.DISMISS, event.action)
        assertEquals(20.0, event.currentTemperature!!, 0.0)
        assertEquals(30.0, event.thresholdTemperature!!, 0.0)
        assertFalse(result.bannerActive)
    }

    @Test
    fun simultaneousDismissAndActivateYieldTwoDirectionalEvents() {
        val e = engine()
        e.observe(sample(31.0), 0L) // 高温 ACTIVE
        // 温度骤降：高温 DISMISS + 低温 SHOW_BANNER_AND_NOTIFY，events 两条
        val result = e.observe(sample(4.0), 1000L)
        assertEquals(2, result.events.size)
        val high = result.events.first { it.direction == Direction.HIGH }
        val low = result.events.first { it.direction == Direction.LOW }
        assertEquals(ThresholdAction.DISMISS, high.action)
        assertEquals(4.0, high.currentTemperature!!, 0.0)
        assertEquals(30.0, high.thresholdTemperature!!, 0.0)
        assertEquals(ThresholdAction.SHOW_BANNER_AND_NOTIFY, low.action)
        assertEquals(4.0, low.currentTemperature!!, 0.0)
        assertEquals(5.0, low.thresholdTemperature!!, 0.0)
        assertTrue(result.bannerActive)
    }

    // ---------- 改阈值重估四条规则 ----------

    @Test
    fun reevaluateNormalToActiveNotifiesWhenCooldownFree() {
        val e = engine()
        e.observe(sample(20.0), 0L) // NORMAL，记住最近有效温度 20
        val result = e.saveThresholds(15.0, 4.0, nowMs = 1000L)
        assertTrue(result is ThresholdEngine.SaveResult.Saved)
        val events = (result as ThresholdEngine.SaveResult.Saved).result.events
        assertEquals(listOf(ThresholdAction.SHOW_BANNER_AND_NOTIFY), events.map { it.action })
        assertEquals(Direction.HIGH, events.single().direction)
        assertEquals(20.0, events.single().currentTemperature!!, 0.0)
        assertEquals(15.0, events.single().thresholdTemperature!!, 0.0)
        assertTrue(e.isHighActive)
    }

    @Test
    fun reevaluateNormalToActiveConstrainedByCooldown() {
        val e = engine()
        e.observe(sample(31.0), 0L) // 高温 ACTIVE + notify（t=0）
        e.observe(sample(29.0), 1000L) // 解除（冷却时间戳保留）
        // t=60s 改阈值 high=28：最近有效温度为 29 → 29 > 28 → NORMAL→ACTIVE，冷却未过期
        val result = e.saveThresholds(28.0, 4.0, nowMs = 60_000L)
        val events = (result as ThresholdEngine.SaveResult.Saved).result.events
        assertEquals(listOf(ThresholdAction.SHOW_BANNER_ONLY), events.map { it.action })
        assertTrue(e.isHighActive)
    }

    @Test
    fun reevaluateActiveToActiveDoesNotRenotifyOrResetCooldown() {
        val e = engine()
        e.observe(sample(31.0), 0L) // ACTIVE + notify（t=0）
        // t=1s 改阈值 high=31.2（31 > 31.2-0.5=30.7 仍 ACTIVE）
        val result = e.saveThresholds(31.2, 4.0, nowMs = 1000L)
        assertTrue((result as ThresholdEngine.SaveResult.Saved).result.events.isEmpty()) // 无新事件
        assertTrue(e.isHighActive)
        // 冷却未被重置：t=COOL（自 t=0 起 5 min）到点即再通知，若被重置为 t=1s 则要到 COOL+1000
        assertEquals(listOf(ThresholdAction.SHOW_BANNER_AND_NOTIFY), e.observeActions(sample(31.5), COOL))
    }

    @Test
    fun reevaluateActiveToNormalDismissesWithoutNotify() {
        val e = engine()
        e.observe(sample(31.0), 0L) // ACTIVE + notify
        // 改阈值 high=35：31 不再越界 → 解除、不通知
        val result = e.saveThresholds(35.0, 4.0, nowMs = 1000L)
        val events = (result as ThresholdEngine.SaveResult.Saved).result.events
        assertEquals(listOf(ThresholdAction.DISMISS), events.map { it.action })
        assertFalse(e.isHighActive)
        assertFalse(e.isBannerActive)
    }

    @Test
    fun reevaluateNormalToNormalIsNoChange() {
        val e = engine()
        e.observe(sample(20.0), 0L) // NORMAL（默认 high=30）
        val result = e.saveThresholds(32.0, 4.0, nowMs = 1000L)
        assertTrue((result as ThresholdEngine.SaveResult.Saved).result.events.isEmpty())
        assertFalse(e.isHighActive)
        assertFalse(e.isLowActive)
    }

    @Test
    fun saveReevaluatesWithLastFreshTempIgnoringInvalidSample() {
        val store = FakeStore()
        val e = engine(store)
        e.observe(sample(31.0), 0L) // ACTIVE + notify，记住有效温度 31
        e.observe(sample(45.0, thValid = false), 1000L) // 无效样本：不得更新最近有效温度
        // 改阈值 high=44：若用有效温度 31 重估 → 31 <= 43.5 解除（DISMISS）；
        // 若错误地用了无效的 45 → 45 > 43.5 会保持 ACTIVE。以此区分两条路径。
        val result = e.saveThresholds(44.0, 4.0, nowMs = 2000L)
        val events = (result as ThresholdEngine.SaveResult.Saved).result.events
        assertEquals(listOf(ThresholdAction.DISMISS), events.map { it.action })
        assertEquals(44.0 to 4.0, store.saved) // 已落盘
        assertFalse(e.isHighActive)
    }

    @Test
    fun saveBeforeAnyFreshSampleOnlyPersists() {
        val store = FakeStore()
        val e = engine(store)
        e.observe(sample(31.0, thValid = false), 0L) // 无有效温度
        val result = e.saveThresholds(10.0, 0.0, nowMs = 1000L)
        assertTrue(result is ThresholdEngine.SaveResult.Saved)
        assertTrue((result as ThresholdEngine.SaveResult.Saved).result.events.isEmpty()) // 只保存，不重估
        assertEquals(10.0 to 0.0, store.saved)
        assertFalse(e.isHighActive) // 状态机未动
    }

    // ---------- 双方向同时动作 ----------

    @Test
    fun lowActivationWhileHighDismissesKeepsBannerAndNotifies() {
        val e = engine()
        e.observe(sample(31.0), 0L) // 高温 ACTIVE + notify
        // 温度骤降到低温区：低温激活通知 + 高温解除 → 通知优先，横幅保持（低温）
        val result = e.observe(sample(4.0), 1000L)
        assertTrue(ThresholdAction.SHOW_BANNER_AND_NOTIFY in result.events.map { it.action })
        assertTrue(e.isLowActive)
        assertFalse(e.isHighActive)
        assertTrue(e.isBannerActive)
    }

    @Test
    fun bothDirectionsDismissTogether() {
        val e = engine()
        e.observe(sample(4.0), 0L) // 低温 ACTIVE
        assertEquals(listOf(ThresholdAction.DISMISS), e.observeActions(sample(20.0), 1000L))
        assertFalse(e.isBannerActive)
    }
}
