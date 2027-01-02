package com.tesla.envtelemetry

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * M2 HistoryBuffer 纯 JVM 单元测试（JUnit4，无协程——不涉及协程故不使用 runTest）。
 * 覆盖场景：回退断点、单次相等容错、连续相等断点、>10s 断点（含 10s 边界）、
 * 字段独立断开、600 点覆盖最旧、陈旧标记、stale 点透传、
 * monotonicMs 统一横轴语义（重启新段位于旧段右侧、多段按采样先后排序、环形覆盖后映射正确）。
 */
class HistoryBufferTest {

    private fun sample(
        uptimeMs: Long,
        temp: Double? = 20.0,
        hum: Double? = 50.0,
        press: Double? = 100.0,
        thValid: Boolean = true,
        pValid: Boolean = true,
        thAge: Long? = 100L,
        pAge: Long? = 100L,
    ): HistorySample = HistorySample(
        uptimeMs = uptimeMs,
        temperatureC = temp,
        humidityPct = hum,
        pressureKpa = press,
        thValid = thValid,
        pressureValid = pValid,
        thAgeMs = thAge,
        pressureAgeMs = pAge,
    )

    private fun newBuffer(): HistoryBuffer = HistoryBuffer()

    // ---- 基础 ----

    @Test
    fun firstSample_startsSingleSegment() {
        val b = newBuffer()
        b.append(sample(uptimeMs = 1000L), nowMs = 0L)
        val segs = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(1, segs.size)
        assertEquals(1, segs[0].points.size)
        // 横轴为单调时钟：首点 monotonicMs == 注入的 nowMs
        assertEquals(0L, segs[0].points[0].monotonicMs)
        assertEquals(20.0, segs[0].points[0].value, 1e-9)
    }

    @Test
    fun emptyBuffer_yieldsNoSegments() {
        val b = newBuffer()
        assertTrue(b.snapshot(ChartMetric.PRESSURE).isEmpty())
        assertEquals(0, b.size)
    }

    // ---- 规则①：设备重启 / uptime 回退 ----

    @Test
    fun uptimeFallback_insertsBreakpoint_newSegmentRightOfOld() {
        val b = newBuffer()
        b.append(sample(1000L), 0L)
        b.append(sample(2000L), 2000L)
        b.append(sample(500L), 4000L) // 设备重启，uptime 回退
        val segs = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(2, segs.size)
        assertEquals(2, segs[0].points.size)
        assertEquals(1, segs[1].points.size)
        // 统一单调横轴：新段首点 monotonicMs == 其入缓冲时刻，且大于旧段全部点
        assertEquals(4000L, segs[1].points[0].monotonicMs)
        val oldMax = segs[0].points.maxOf { it.monotonicMs }
        assertTrue(segs[1].points[0].monotonicMs > oldMax)
    }

    // ---- 规则②：单次相等容错 / 连续相等断点 ----

    @Test
    fun singleEqualUptime_tolerated_sampleNotStored_noBreak() {
        val b = newBuffer()
        b.append(sample(1000L), 0L)
        b.append(sample(2000L), 2000L)
        b.append(sample(2000L), 4000L) // 单次相等：抖动容错
        assertEquals(2, b.size) // 相等样本未入缓冲
        val segs = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(1, segs.size) // 不断线
        assertEquals(2, segs[0].points.size)
    }

    @Test
    fun consecutiveEqualUptime_insertsBreakpoint() {
        val b = newBuffer()
        b.append(sample(1000L), 0L)
        b.append(sample(2000L), 2000L)
        b.append(sample(2000L), 4000L) // 单次相等：跳过
        b.append(sample(2000L), 6000L) // 连续第 2 次相等：断点，本样本入缓冲为新段起点
        assertEquals(3, b.size)
        val segs = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(2, segs.size)
        assertEquals(2, segs[0].points.size)
        assertEquals(1, segs[1].points.size)
        assertEquals(6000L, segs[1].points[0].monotonicMs)
    }

    // ---- 规则③：无有效样本 > 10 s 断点（单调时钟） ----

    @Test
    fun gapOver10s_insertsBreakpoint() {
        val b = newBuffer()
        b.append(sample(1000L), 0L)
        b.append(sample(2000L), 10_001L) // > 10000 ms
        val segs = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(2, segs.size)
    }

    @Test
    fun gapExactly10s_staysContinuous() {
        val b = newBuffer()
        b.append(sample(1000L), 0L)
        b.append(sample(2000L), 10_000L) // == 10000 ms 不断（严格大于才断）
        val segs = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(1, segs.size)
    }

    // ---- 规则④：字段独立有效位断开 ----

    @Test
    fun thInvalid_breaksOnlyTemperatureAndHumidity_pressureContinues() {
        val b = newBuffer()
        b.append(sample(1000L), 0L)
        b.append(
            sample(2000L, temp = null, hum = null, press = 101.0, thValid = false, pValid = true),
            2000L,
        )
        b.append(sample(3000L), 4000L)

        val temps = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(2, temps.size) // th 组断开
        assertEquals(1, temps[0].points.size)
        assertEquals(1, temps[1].points.size)

        val hums = b.snapshot(ChartMetric.HUMIDITY)
        assertEquals(2, hums.size)

        val press = b.snapshot(ChartMetric.PRESSURE)
        assertEquals(1, press.size) // 气压独立有效位，保持连续
        assertEquals(3, press[0].points.size)
    }

    @Test
    fun nullValueWithValidFlag_producesNoPointAndBreaks() {
        val b = newBuffer()
        b.append(sample(1000L), 0L)
        b.append(sample(2000L, temp = null, thValid = true), 2000L) // valid 但数值 null
        b.append(sample(3000L), 4000L)
        val segs = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(2, segs.size)
    }

    // ---- 陈旧标记 ----

    @Test
    fun staleAgeOver5000ms_markedStale_inBuffer() {
        val b = newBuffer()
        b.append(sample(1000L, thAge = 5001L), 0L) // age > 5000 ⇒ 陈旧，仍可入缓冲
        assertEquals(1, b.size)
        val pt = b.snapshot(ChartMetric.TEMPERATURE)[0].points[0]
        assertTrue(pt.stale)
    }

    @Test
    fun freshAge5000ms_notStale() {
        val b = newBuffer()
        b.append(sample(1000L, thAge = 5000L), 0L)
        val pt = b.snapshot(ChartMetric.TEMPERATURE)[0].points[0]
        assertFalse(pt.stale)
    }

    @Test
    fun missingAgeField_treatedAsStale() {
        val s = sample(1000L, thAge = null, pAge = null)
        assertTrue(s.stale)
        assertFalse(s.thStale && s.pressureStale && !s.stale)
    }

    @Test
    fun pressureStaleness_independent() {
        val b = newBuffer()
        b.append(sample(1000L, thAge = 100L, pAge = 9000L), 0L)
        val t = b.snapshot(ChartMetric.TEMPERATURE)[0].points[0]
        val p = b.snapshot(ChartMetric.PRESSURE)[0].points[0]
        assertFalse(t.stale)
        assertTrue(p.stale)
    }

    @Test
    fun invalidGroup_neverMarkedStale() {
        val s = sample(1000L, thValid = false, thAge = 9000L)
        assertFalse(s.thStale)
    }

    // ---- 600 点环形覆盖最旧 ----

    @Test
    fun capacityOverwriteOldest_at600Points() {
        val b = HistoryBuffer(capacity = 600)
        for (i in 0 until 601) {
            b.append(sample(uptimeMs = i * 1000L), nowMs = i * 2000L)
        }
        assertEquals(600, b.size)
        val segs = b.snapshot(ChartMetric.PRESSURE)
        assertEquals(1, segs.size)
        // 最旧（uptime=0, nowMs=0）已被覆盖：首点为 uptime=1000 ⇒ monotonicMs=2000
        assertEquals(2000L, segs[0].points[0].monotonicMs)
        assertEquals(4000L, segs[0].points[1].monotonicMs)
        assertEquals(100.0, segs[0].points[0].value, 1e-9)
    }

    @Test
    fun customCapacitySmallest_overwriteWorks() {
        val b = HistoryBuffer(capacity = 3)
        for (i in 0 until 5) {
            b.append(sample(uptimeMs = i * 1000L), nowMs = i * 2000L)
        }
        assertEquals(3, b.size)
        val segs = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(1, segs.size)
        assertEquals(3, segs[0].points.size)
        // monotonicMs 为注入的绝对单调时刻：覆盖后首点 nowMs=4000
        assertEquals(4000L, segs[0].points[0].monotonicMs)
        assertEquals(6000L, segs[0].points[1].monotonicMs)
        assertEquals(8000L, segs[0].points[2].monotonicMs)
    }

    // ---- monotonicMs 统一横轴语义 ----

    @Test
    fun deviceRestart_newSegmentMonotonicMsGreaterThanOldSegment() {
        val b = newBuffer()
        b.append(sample(uptimeMs = 90_000L), nowMs = 1000L)
        b.append(sample(uptimeMs = 92_000L), nowMs = 3000L)
        // 设备重启：uptime 回退到小值，但手机单调时钟继续前进
        b.append(sample(uptimeMs = 300L), nowMs = 5000L)
        b.append(sample(uptimeMs = 500L), nowMs = 7000L)
        val segs = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(2, segs.size)
        // 新段整体位于旧段右侧：新段最小 monotonicMs > 旧段最大 monotonicMs
        val oldMax = segs[0].points.maxOf { it.monotonicMs }
        val newMin = segs[1].points.minOf { it.monotonicMs }
        assertTrue(newMin > oldMax)
        assertEquals(5000L, segs[1].points[0].monotonicMs)
        assertEquals(7000L, segs[1].points[1].monotonicMs)
    }

    @Test
    fun twoDisconnectRecoveries_segmentsOrderedBySamplingTime() {
        val b = newBuffer()
        b.append(sample(1000L), 0L)
        b.append(sample(2000L), 2000L)
        // 第一次断线恢复（> 10s）
        b.append(sample(3000L), 20_000L)
        b.append(sample(4000L), 22_000L)
        // 第二次断线恢复（> 10s）
        b.append(sample(5000L), 40_000L)
        val segs = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(3, segs.size)
        assertEquals(2, segs[0].points.size)
        assertEquals(2, segs[1].points.size)
        assertEquals(1, segs[2].points.size)
        // 三段按实际采样先后排列：后一段的最小单调时刻严格大于前一段的最大单调时刻
        for (i in 0 until segs.size - 1) {
            val prevMax = segs[i].points.maxOf { it.monotonicMs }
            val nextMin = segs[i + 1].points.minOf { it.monotonicMs }
            assertTrue("segment $i -> ${i + 1} out of order", nextMin > prevMax)
        }
        assertEquals(0L, segs[0].points[0].monotonicMs)
        assertEquals(20_000L, segs[1].points[0].monotonicMs)
        assertEquals(40_000L, segs[2].points[0].monotonicMs)
    }

    @Test
    fun ringOverwrite_remainingPointsMonotonicMsMatchAppendOrder() {
        val b = HistoryBuffer(capacity = 4)
        // 依次注入 6 个样本：nowMs 与 append 次序严格递增
        for (i in 0 until 6) {
            b.append(sample(uptimeMs = i * 1000L), nowMs = i * 2000L + 100L)
        }
        assertEquals(4, b.size)
        val pts = b.snapshot(ChartMetric.TEMPERATURE)[0].points
        assertEquals(4, pts.size)
        // 最旧两个样本（i=0/1）被覆盖，剩余点 monotonicMs 与 append 顺序一一对应
        assertEquals(4100L, pts[0].monotonicMs)
        assertEquals(6100L, pts[1].monotonicMs)
        assertEquals(8100L, pts[2].monotonicMs)
        assertEquals(10100L, pts[3].monotonicMs)
        // 剩余点单调递增（图表横轴映射正确的前提）
        for (i in 0 until pts.size - 1) {
            assertTrue(pts[i].monotonicMs < pts[i + 1].monotonicMs)
        }
    }

    // ---- snapshotAll / clear / from ----

    @Test
    fun snapshotAll_coversAllThreeMetrics() {
        val b = newBuffer()
        b.append(sample(1000L), 0L)
        val all = b.snapshotAll()
        assertEquals(3, all.size)
        assertTrue(all.containsKey(ChartMetric.TEMPERATURE))
        assertTrue(all.containsKey(ChartMetric.HUMIDITY))
        assertTrue(all.containsKey(ChartMetric.PRESSURE))
        assertEquals(1, all[ChartMetric.HUMIDITY]!!.size)
    }

    @Test
    fun clear_resetsBreakpointBaseline() {
        val b = newBuffer()
        b.append(sample(1000L), 0L)
        b.clear()
        assertEquals(0, b.size)
        b.append(sample(50_000L), 1000L) // 与清空前历史相比是回退，但已重置 ⇒ 不应断点
        val segs = b.snapshot(ChartMetric.TEMPERATURE)
        assertEquals(1, segs.size)
        assertEquals(1, segs[0].points.size)
    }

    @Test
    fun fromTelemetrySample_mapsFields() {
        val ts = TelemetrySample(
            uptimeMs = 42L,
            temperatureC = 18.16,
            humidityPct = 41.53,
            thValid = true,
            thAgeMs = 3211L,
            thSeq = 5L,
            pressureKpa = null,
            pressureValid = false,
            pressureAgeMs = null,
            pressureSeq = null,
        )
        val hs = HistorySample.from(ts)
        assertEquals(42L, hs.uptimeMs)
        assertEquals(18.16, hs.temperatureC!!, 1e-9)
        assertEquals(41.53, hs.humidityPct!!, 1e-9)
        assertEquals(null, hs.pressureKpa)
        assertTrue(hs.thValid)
        assertFalse(hs.pressureValid)
        assertFalse(hs.stale) // age 3211 <= 5000，新鲜
    }
}
