package com.tesla.envtelemetry

import java.util.Collections
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.UnconfinedTestDispatcher
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

@OptIn(ExperimentalCoroutinesApi::class)
class TelemetryViewModelTest {
    private val valid = """{"v":1,"uptime_ms":100,"temperature_c":20.0,"humidity_pct":50.0,
        "th_valid":true,"th_age_ms":100,"pressure_kpa":100.0,"pressure_valid":true,"pressure_age_ms":100}"""

    private class FakeClient : TelemetryClient {
        val urls = Collections.synchronizedList(mutableListOf<String>())
        var cancellations = 0
        var response: FetchOutcome = FetchOutcome.HttpResponse(200, "")

        override fun fetch(endpoint: Endpoint): FetchOutcome {
            urls.add(endpoint.apiUrl)
            return response
        }

        override fun cancelActive() {
            cancellations++
        }
    }

    @Test
    fun noPollingBeforeFirstStart() = runTest(UnconfinedTestDispatcher()) {
        val client = FakeClient().apply { response = FetchOutcome.HttpResponse(200, valid) }
        val vm = TelemetryViewModel(client = client, externalScope = this, ioDispatcher = UnconfinedTestDispatcher(testScheduler))
        advanceTimeBy(10_000)
        assertEquals(0, client.urls.size)
        vm.onStart()
        assertEquals(1, client.urls.size)
        assertEquals(ConnectionStatus.CONNECTED, vm.ui.value.status)
        vm.onStop()
    }

    @Test
    fun consecutiveStopRestartNeverLosesStop() = runTest(UnconfinedTestDispatcher()) {
        val client = FakeClient().apply { response = FetchOutcome.HttpResponse(200, valid) }
        val vm = TelemetryViewModel(client = client, externalScope = this, ioDispatcher = UnconfinedTestDispatcher(testScheduler))
        vm.onStart()
        vm.onStop()
        vm.onStart()
        vm.onStop()
        val settled = client.urls.size
        advanceTimeBy(60_000)
        assertEquals(settled, client.urls.size)
        assertTrue(client.cancellations > 0)
    }

    @Test
    fun endpointChangeRestartsWithValidatedHost() = runTest(UnconfinedTestDispatcher()) {
        val client = FakeClient().apply { response = FetchOutcome.HttpResponse(200, valid) }
        val vm = TelemetryViewModel(client = client, externalScope = this, ioDispatcher = UnconfinedTestDispatcher(testScheduler))
        vm.onStart()
        assertFalse(vm.setHost("8.8.8.8"))
        assertTrue(vm.setHost("192.168.1.5"))
        assertEquals("192.168.1.5", vm.ui.value.host)
        assertEquals("http://192.168.1.5:80/api/sensor", client.urls.last())
        vm.onStop()
    }

    @Test
    fun networkAvailableResetsBackoffOnlyInForeground() = runTest(UnconfinedTestDispatcher()) {
        val client = FakeClient().apply { response = FetchOutcome.NetworkFailure("timeout") }
        val vm = TelemetryViewModel(client = client, externalScope = this, ioDispatcher = UnconfinedTestDispatcher(testScheduler))
        vm.onStart()
        advanceTimeBy(40_000)
        val before = client.urls.size
        vm.onNetworkAvailable()
        assertEquals(before + 1, client.urls.size)
        vm.onStop()
        val stopped = client.urls.size
        vm.onNetworkAvailable()
        advanceTimeBy(40_000)
        assertEquals(stopped, client.urls.size)
    }

    @Test
    fun protocolInvalidKeepsLastValidSample() = runTest(UnconfinedTestDispatcher()) {
        val client = FakeClient().apply { response = FetchOutcome.HttpResponse(200, valid) }
        val vm = TelemetryViewModel(client = client, externalScope = this, ioDispatcher = UnconfinedTestDispatcher(testScheduler))
        vm.onStart()
        val good = vm.ui.value.sample
        assertNotNull(good)
        client.response = FetchOutcome.HttpResponse(500, valid)
        advanceTimeBy(2_000)
        assertEquals(ConnectionStatus.PROTOCOL_INVALID, vm.ui.value.status)
        assertEquals(good, vm.ui.value.sample)
        vm.onStop()
    }
}
