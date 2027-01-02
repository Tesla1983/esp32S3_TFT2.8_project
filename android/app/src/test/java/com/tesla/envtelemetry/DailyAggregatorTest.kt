package com.tesla.envtelemetry

import java.time.LocalDate
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class DailyAggregatorTest {
    private val today = LocalDate.of(2027, 1, 2)

    @Test
    fun averagesSameDaySamples() {
        val agg = DailyAggregator(7)
        agg.record(today, 18.0, 40.0)
        agg.record(today, 20.0, 44.0)
        val snap = agg.snapshot(today)
        assertEquals(7, snap.size)
        assertEquals(19.0, snap.last().avgTemperatureC!!, 0.0001)
        assertEquals(42.0, snap.last().avgHumidityPct!!, 0.0001)
        assertEquals(1, snap.count { it.avgTemperatureC != null })
    }

    @Test
    fun missingDaysAreNullBreakpoints() {
        val agg = DailyAggregator(7)
        agg.record(today.minusDays(2), 17.5, 45.0)
        val snap = agg.snapshot(today)
        assertEquals(7, snap.size)
        assertNull(snap[3].avgTemperatureC)
        assertEquals(17.5, snap[4].avgTemperatureC!!, 0.0001)
        assertNull(snap[5].avgTemperatureC)
        assertNull(snap[6].avgTemperatureC)
    }

    @Test
    fun prunesOlderThanSevenDays() {
        val agg = DailyAggregator(7)
        agg.record(today.minusDays(10), 10.0, 10.0)
        agg.record(today, 20.0, 50.0)
        assertEquals(1, agg.entries().size)
        assertEquals(today, agg.entries().first().date)
    }

    @Test
    fun entriesRoundTripThroughLoad() {
        val src = DailyAggregator(7)
        src.record(today.minusDays(1), 19.2, 43.1)
        src.record(today, 18.1, 43.5)
        val dst = DailyAggregator(7)
        src.entries().forEach { dst.load(it) }
        assertEquals(src.entries(), dst.entries())
        assertEquals(src.snapshot(today), dst.snapshot(today))
    }

    @Test
    fun ignoresInvalidValues() {
        val agg = DailyAggregator(7)
        agg.record(today, Double.NaN, 40.0)
        agg.record(today, 18.0, Double.POSITIVE_INFINITY)
        agg.load(DailyEntry(today, 0.0, 0.0, 0))
        assertTrue(agg.entries().isEmpty())
    }
}
