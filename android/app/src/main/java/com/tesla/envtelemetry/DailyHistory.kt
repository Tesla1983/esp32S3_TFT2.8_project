package com.tesla.envtelemetry

import java.time.LocalDate

data class DailyEntry(
    val date: LocalDate,
    val tempSum: Double,
    val humSum: Double,
    val count: Int,
)

data class DailyPoint(
    val date: LocalDate,
    val avgTemperatureC: Double?,
    val avgHumidityPct: Double?,
)

/** 纯 JVM 日汇总逻辑：按天累计温湿度均值，保留最近 7 天，缺天输出 null 断点。 */
class DailyAggregator(private val maxDays: Int = 7) {
    private val buckets = LinkedHashMap<LocalDate, DailyEntry>()

    @Synchronized
    fun record(date: LocalDate, temperatureC: Double, humidityPct: Double) {
        if (!temperatureC.isFinite() || !humidityPct.isFinite()) return
        val old = buckets[date]
        val entry = if (old == null) {
            DailyEntry(date, temperatureC, humidityPct, 1)
        } else {
            DailyEntry(date, old.tempSum + temperatureC, old.humSum + humidityPct, old.count + 1)
        }
        buckets[date] = entry
        prune(date)
    }

    @Synchronized
    fun load(entry: DailyEntry) {
        if (entry.count <= 0) return
        if (!entry.tempSum.isFinite() || !entry.humSum.isFinite()) return
        buckets[entry.date] = entry
        prune(entry.date)
    }

    @Synchronized
    fun entries(): List<DailyEntry> = buckets.values.sortedBy { it.date }

    @Synchronized
    fun snapshot(today: LocalDate = LocalDate.now()): List<DailyPoint> {
        val out = ArrayList<DailyPoint>(maxDays)
        for (i in maxDays - 1 downTo 0) {
            val d = today.minusDays(i.toLong())
            val e = buckets[d]
            out += DailyPoint(
                date = d,
                avgTemperatureC = e?.let { it.tempSum / it.count },
                avgHumidityPct = e?.let { it.humSum / it.count },
            )
        }
        return out
    }

    private fun prune(reference: LocalDate) {
        val cutoff = reference.minusDays((maxDays - 1).toLong())
        buckets.keys.removeAll { it.isBefore(cutoff) }
    }
}
