package com.tesla.envtelemetry

data class TelemetrySample(
    val uptimeMs: Long,
    val temperatureC: Double?,
    val humidityPct: Double?,
    val thValid: Boolean,
    val thAgeMs: Long?,
    val thSeq: Long?,
    val pressureKpa: Double?,
    val pressureValid: Boolean,
    val pressureAgeMs: Long?,
    val pressureSeq: Long?,
) {
    val thFresh: Boolean
        get() = thValid && thAgeMs != null && thAgeMs <= FRESH_AGE_MS &&
            temperatureC != null && humidityPct != null

    val pressureFresh: Boolean
        get() = pressureValid && pressureAgeMs != null && pressureAgeMs <= FRESH_AGE_MS &&
            pressureKpa != null

    companion object {
        const val FRESH_AGE_MS = 5000L
    }
}

sealed interface ParseResult {
    data class Valid(val sample: TelemetrySample) : ParseResult
    data class Stale(val sample: TelemetrySample) : ParseResult
    data object InvalidProtocol : ParseResult
}

enum class ConnectionStatus(val label: String) {
    CONNECTED("已连接"),
    RETRYING("重试中"),
    PROTOCOL_INVALID("协议异常"),
    STALE("数据陈旧"),
}

sealed interface FetchOutcome {
    data class HttpResponse(val code: Int, val body: String) : FetchOutcome
    data class NetworkFailure(val reason: String) : FetchOutcome
}

data class UiState(
    val status: ConnectionStatus = ConnectionStatus.RETRYING,
    val sample: TelemetrySample? = null,
    val host: String = Endpoint.DEFAULT_HOST,
    val lastSuccessAtMs: Long? = null,
    val detail: String? = null,
)
