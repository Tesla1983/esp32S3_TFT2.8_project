package com.tesla.envtelemetry

import android.content.Context
import java.time.LocalDate
import org.json.JSONArray
import org.json.JSONObject

interface DailyStore {
    fun recordToday(temperatureC: Double, humidityPct: Double): List<DailyPoint>
    fun snapshot(): List<DailyPoint>
}

/** 七天日汇总持久化：SharedPreferences 单键 JSON，损坏数据清空重建，不崩溃。 */
class SharedPrefsDailyStore(context: Context, maxDays: Int = 7) : DailyStore {
    private val prefs = context.applicationContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
    private val aggregator = DailyAggregator(maxDays)

    init {
        val raw = prefs.getString(KEY_BUCKETS, null)
        if (!raw.isNullOrEmpty()) {
            try {
                val arr = JSONArray(raw)
                for (i in 0 until arr.length()) {
                    val o = arr.getJSONObject(i)
                    aggregator.load(
                        DailyEntry(
                            date = LocalDate.parse(o.getString("date")),
                            tempSum = o.getDouble("tempSum"),
                            humSum = o.getDouble("humSum"),
                            count = o.getInt("count"),
                        ),
                    )
                }
            } catch (_: Exception) {
                prefs.edit().remove(KEY_BUCKETS).apply()
            }
        }
    }

    @Synchronized
    override fun recordToday(temperatureC: Double, humidityPct: Double): List<DailyPoint> {
        aggregator.record(LocalDate.now(), temperatureC, humidityPct)
        persist()
        return snapshot()
    }

    @Synchronized
    override fun snapshot(): List<DailyPoint> = aggregator.snapshot()

    private fun persist() {
        val arr = JSONArray()
        for (e in aggregator.entries()) {
            arr.put(
                JSONObject()
                    .put("date", e.date.toString())
                    .put("tempSum", e.tempSum)
                    .put("humSum", e.humSum)
                    .put("count", e.count),
            )
        }
        prefs.edit().putString(KEY_BUCKETS, arr.toString()).apply()
    }

    companion object {
        private const val PREFS_NAME = "env_daily_history_v1"
        private const val KEY_BUCKETS = "buckets"
    }
}
