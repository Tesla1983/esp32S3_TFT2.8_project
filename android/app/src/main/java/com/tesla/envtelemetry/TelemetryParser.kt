package com.tesla.envtelemetry

import org.json.JSONObject

/** 纯函数解析层：严格协议校验，不做字符串数字隐式转换。 */
object TelemetryParser {
    private const val PROTOCOL_VERSION = 1

    fun parse(text: String): ParseResult {
        val obj = try {
            JSONObject(text)
        } catch (_: Exception) {
            return ParseResult.InvalidProtocol
        }
        val version = integerOf(obj, "v") ?: return ParseResult.InvalidProtocol
        if (version != PROTOCOL_VERSION.toLong()) return ParseResult.InvalidProtocol
        val uptime = integerOf(obj, "uptime_ms") ?: return ParseResult.InvalidProtocol
        if (uptime < 0L) return ParseResult.InvalidProtocol

        val thValid = boolOf(obj, "th_valid")
        val pressureValid = boolOf(obj, "pressure_valid")
        val sample = TelemetrySample(
            uptimeMs = uptime,
            temperatureC = if (thValid == true) finiteDoubleOf(obj, "temperature_c") else null,
            humidityPct = if (thValid == true) finiteDoubleOf(obj, "humidity_pct") else null,
            thValid = thValid == true,
            thAgeMs = if (thValid == true) nonNegativeIntOf(obj, "th_age_ms") else null,
            thSeq = integerOf(obj, "th_seq"),
            pressureKpa = if (pressureValid == true) finiteDoubleOf(obj, "pressure_kpa") else null,
            pressureValid = pressureValid == true,
            pressureAgeMs = if (pressureValid == true) nonNegativeIntOf(obj, "pressure_age_ms") else null,
            pressureSeq = integerOf(obj, "pressure_seq"),
        )
        return if (sample.thFresh || sample.pressureFresh) {
            ParseResult.Valid(sample)
        } else {
            ParseResult.Stale(sample)
        }
    }

    private fun integerOf(obj: JSONObject, key: String): Long? {
        val v = obj.opt(key) ?: return null
        if (v is Boolean) return null
        return when (v) {
            is Int -> v.toLong()
            is Long -> v
            else -> null
        }
    }

    private fun nonNegativeIntOf(obj: JSONObject, key: String): Long? {
        val v = integerOf(obj, key) ?: return null
        return if (v >= 0L) v else null
    }

    private fun boolOf(obj: JSONObject, key: String): Boolean? = obj.opt(key) as? Boolean

    private fun finiteDoubleOf(obj: JSONObject, key: String): Double? {
        val v = obj.opt(key) ?: return null
        if (v is Boolean) return null
        val d = (v as? Number)?.toDouble() ?: return null
        if (!d.isFinite()) return null
        return if (d == 0.0) 0.0 else d // 规范化 -0.0 -> +0.0
    }
}

/** v6 §6.6：网络断开 / 协议无效 / 单字段陈旧三路分流。 */
object StatusClassifier {
    fun classify(outcome: FetchOutcome): Pair<ConnectionStatus, ParseResult?> = when (outcome) {
        is FetchOutcome.NetworkFailure -> ConnectionStatus.RETRYING to null
        is FetchOutcome.HttpResponse -> {
            if (outcome.code != 200) {
                ConnectionStatus.PROTOCOL_INVALID to ParseResult.InvalidProtocol
            } else {
                when (val parsed = TelemetryParser.parse(outcome.body)) {
                    ParseResult.InvalidProtocol -> ConnectionStatus.PROTOCOL_INVALID to parsed
                    is ParseResult.Stale -> ConnectionStatus.STALE to parsed
                    is ParseResult.Valid -> ConnectionStatus.CONNECTED to parsed
                }
            }
        }
    }
}
