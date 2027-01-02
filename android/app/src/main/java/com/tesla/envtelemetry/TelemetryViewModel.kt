package com.tesla.envtelemetry

import android.os.SystemClock
import androidx.lifecycle.ViewModel
import androidx.lifecycle.viewModelScope
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * M1 desired-state reconcile：单 actor 独占 pollingJob / 期望状态 / epoch。
 * 事件保序入队，Stop 最高优先；CONFLATED 不用于命令传递，避免覆盖 Stop。
 */
class TelemetryViewModel(
    private val client: TelemetryClient = OkHttpTelemetryClient(),
    host: String = Endpoint.DEFAULT_HOST,
    private val dailyStore: DailyStore? = null,
    externalScope: CoroutineScope? = null,
    private val ioDispatcher: CoroutineDispatcher = Dispatchers.IO,
) : ViewModel() {
    private val scope: CoroutineScope = externalScope ?: viewModelScope
    private val _ui = MutableStateFlow(UiState(host = host))
    val ui: StateFlow<UiState> = _ui.asStateFlow()
    private val _daily = MutableStateFlow(dailyStore?.snapshot().orEmpty())
    val daily: StateFlow<List<DailyPoint>> = _daily.asStateFlow()

    private sealed interface ReconcileEvent {
        data class LifecycleChanged(val wanted: Boolean) : ReconcileEvent
        data class EndpointChanged(val endpoint: Endpoint) : ReconcileEvent
        data object BackoffReset : ReconcileEvent
    }

    private val events = Channel<ReconcileEvent>(Channel.UNLIMITED)
    private var lifecycleWanted = false
    private var endpointEpoch = 0L
    private var backoffResetEpoch = 0L
    private var pollingJob: Job? = null
    private var runningEndpoint = -1L
    private var runningBackoff = -1L
    private var epoch = 0L
    private var currentEndpoint: Endpoint = Endpoint.parse(host) ?: error("invalid host: $host")

    private val actorJob: Job = scope.launch {
        for (event in events) {
            apply(event)
            reconcile()
        }
    }

    fun onStart() {
        events.trySend(ReconcileEvent.LifecycleChanged(true))
    }

    fun onStop() {
        events.trySend(ReconcileEvent.LifecycleChanged(false))
    }

    fun onNetworkAvailable() {
        events.trySend(ReconcileEvent.BackoffReset)
    }

    fun setHost(rawHost: String): Boolean {
        val endpoint = Endpoint.parse(rawHost) ?: return false
        events.trySend(ReconcileEvent.EndpointChanged(endpoint))
        return true
    }

    private fun apply(event: ReconcileEvent) {
        when (event) {
            is ReconcileEvent.LifecycleChanged -> lifecycleWanted = event.wanted
            is ReconcileEvent.EndpointChanged -> {
                currentEndpoint = event.endpoint
                endpointEpoch++
                _ui.value = _ui.value.copy(host = event.endpoint.host)
            }
            ReconcileEvent.BackoffReset -> backoffResetEpoch++
        }
    }

    /** 非阻塞 reconcile：actor 不 join 子协程；取消在途请求 + epoch 隔离保证旧结果不回写。 */
    private fun reconcile() {
        if (!lifecycleWanted) {
            client.cancelActive()
            pollingJob?.cancel()
            pollingJob = null
            epoch++
            return
        }
        val needRestart = pollingJob == null ||
            runningEndpoint != endpointEpoch || runningBackoff != backoffResetEpoch
        if (needRestart) {
            client.cancelActive()
            pollingJob?.cancel()
            val myEpoch = ++epoch
            runningEndpoint = endpointEpoch
            runningBackoff = backoffResetEpoch
            pollingJob = scope.launch { pollLoop(currentEndpoint, myEpoch) }
        }
    }

    private suspend fun pollLoop(endpoint: Endpoint, myEpoch: Long) {
        var intervalMs = BackoffPolicy.SUCCESS_INTERVAL_MS
        while (currentCoroutineContext().isActive) {
            val outcome = try {
                withContext(ioDispatcher) {
                    client.fetch(endpoint)
                }
            } catch (e: CancellationException) {
                client.cancelActive()
                throw e
            }
            if (myEpoch != epoch || !lifecycleWanted) return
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
                host = endpoint.host,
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

    /** 显式停机：ViewModel 清理与单测收尾共用。 */
    internal fun shutdown() {
        client.cancelActive()
        pollingJob?.cancel()
        events.close()
        actorJob.cancel()
    }

    override fun onCleared() {
        shutdown()
        super.onCleared()
    }
}
