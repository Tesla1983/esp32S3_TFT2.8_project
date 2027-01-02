package com.tesla.envtelemetry

import android.os.SystemClock
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * M0 固定主机轮询：单协程串行 + 基本退避；仅生命周期 ON_STOP/ON_START 起停。
 * 不引入 desired-state actor、epoch、网络恢复事件或设置页（M1 交付）。
 */
class TelemetryViewModel(
    private val client: TelemetryClient = OkHttpTelemetryClient(),
    private val host: String = Endpoint.DEFAULT_HOST,
    private val dailyStore: DailyStore? = null,
) : ViewModel() {
    private val _ui = MutableStateFlow(UiState(host = host))
    val ui: StateFlow<UiState> = _ui.asStateFlow()
    private val _daily = MutableStateFlow(dailyStore?.snapshot().orEmpty())
    val daily: StateFlow<List<DailyPoint>> = _daily.asStateFlow()

    private var pollingJob: Job? = null

    fun onStart() {
        if (pollingJob?.isActive == true) return
        pollingJob = viewModelScope.launch { pollLoop() }
    }

    fun onStop() {
        pollingJob?.cancel()
        pollingJob = null
    }

    private suspend fun pollLoop() {
        val endpoint = Endpoint.parse(host) ?: error("invalid fixed host: $host")
        var intervalMs = BackoffPolicy.SUCCESS_INTERVAL_MS
        while (currentCoroutineContext().isActive) {
            val outcome = withContext(Dispatchers.IO) { client.fetch(endpoint) }
            val (status, parsed) = StatusClassifier.classify(outcome)
            val current = _ui.value
            val sample = when (parsed) {
                is ParseResult.Valid -> parsed.sample
                is ParseResult.Stale -> parsed.sample
                ParseResult.InvalidProtocol, null -> current.sample
            }
            val detail = when (outcome) {
                is FetchOutcome.NetworkFailure -> outcome.reason
                is FetchOutcome.HttpResponse -> if (outcome.code != 200) "HTTP ${outcome.code}" else null
            }
            if (parsed is ParseResult.Valid && parsed.sample.thFresh && dailyStore != null) {
                _daily.value = dailyStore.recordToday(
                    parsed.sample.temperatureC!!,
                    parsed.sample.humidityPct!!,
                )
            }
            _ui.value = UiState(
                status = status,
                sample = sample,
                host = host,
                lastSuccessAtMs = if (status == ConnectionStatus.CONNECTED) {
                    SystemClock.elapsedRealtime()
                } else {
                    current.lastSuccessAtMs
                },
                detail = detail,
            )
            intervalMs = if (status == ConnectionStatus.CONNECTED) {
                BackoffPolicy.SUCCESS_INTERVAL_MS
            } else {
                BackoffPolicy.next(intervalMs)
            }
            delay(intervalMs)
        }
    }

    override fun onCleared() {
        onStop()
        super.onCleared()
    }
}
