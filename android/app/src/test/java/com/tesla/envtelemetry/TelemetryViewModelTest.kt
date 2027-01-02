package com.tesla.envtelemetry

import java.util.Collections
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.test.StandardTestDispatcher
import kotlinx.coroutines.test.advanceTimeBy
import kotlinx.coroutines.test.runCurrent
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

    private fun testDispatcher() = StandardTestDispatcher()

    @Test
    fun noPollingBeforeFirstStart() = runTest(testDispatcher()) {
        val io = StandardTestDispatcher(testScheduler)
        val client = FakeClient().apply { response = FetchOutcome.HttpResponse(200, valid) }
        val vm = TelemetryViewModel(client = client, externalScope = this, ioDispatcher = io)
        try {
            advanceTimeBy(10_000)
            runCurrent()
            assertEquals(0, client.urls.size)
            vm.onStart()
            runCurrent()
            assertEquals(1, client.urls.size)
            assertEquals(ConnectionStatus.CONNECTED, vm.ui.value.status)
        } finally {
            vm.onCleared()
        }
    }

    @Test
    fun consecutiveStopRestartNeverLosesStop() = runTest(testDispatcher()) {
        val io = StandardTestDispatcher(testScheduler)
        val client = FakeClient().apply { response = FetchOutcome.HttpResponse(200, valid) }
        val vm = TelemetryViewModel(client = client, externalScope = this, ioDispatcher = io)
        try {
            vm.onStart()
            vm.onStop()
            vm.onStart()
            vm.onStop()
            runCurrent()
            val settled = client.urls.size
            advanceTimeBy(60_000)
            runCurrent()
            assertEquals(settled, client.urls.size)
            assertTrue(client.cancellations > 0)
        } finally {
            vm.onCleared()
        }
    }

    @Test
    fun endpointChangeRestartsWithValidatedHost() = runTest(testDispatcher()) {
        val io = StandardTestDispatcher(testScheduler)
        val client = FakeClient().apply { response = FetchOutcome.HttpResponse(200, valid) }
        val vm = TelemetryViewModel(client = client, externalScope = this, ioDispatcher = io)
        try {
            vm.onStart()
            runCurrent()
            assertFalse(vm.setHost("8.8.8.8"))
            assertTrue(vm.setHost("192.168.1.5"))
            runCurrent()
            assertEquals("192.168.1.5", vm.ui.value.host)
            assertEquals("http://192.168.1.5:80/api/sensor", client.urls.last())
        } finally {
            vm.onCleared()
        }
    }

    @Test
    fun networkAvailableResetsBackoffOnlyInForeground() = runTest(testDispatcher()) {
        val io = StandardTestDispatcher(testScheduler)
        val client = FakeClient().apply { response = FetchOutcome.NetworkFailure("timeout") }
        val vm = TelemetryViewModel(client = client, externalScope = this, ioDispatcher = io)
        try {
            vm.onStart()
            runCurrent()
            advanceTimeBy(40_000)
            runCurrent()
            val before = client.urls.size
            vm.onNetworkAvailable()
            runCurrent()
            assertEquals(before + 1, client.urls.size)
            vm.onStop()
            runCurrent()
            val stopped = client.urls.size
            vm.onNetworkAvailable()
            advanceTimeBy(40_000)
            runCurrent()
            assertEquals(stopped, client.urls.size)
        } finally {
            vm.onCleared()
        }
    }

    @Test
    fun protocolInvalidKeepsLastValidSample() = runTest(testDispatcher()) {
        val io = StandardTestDispatcher(testScheduler)
        val client = FakeClient().apply { response = FetchOutcome.HttpResponse(200, valid) }
        val vm = TelemetryViewModel(client = client, externalScope = this, ioDispatcher = io)
        try {
            vm.onStart()
            runCurrent()
            val good = vm.ui.value.sample
            assertNotNull(good)
            client.response = FetchOutcome.HttpResponse(500, valid)
            advanceTimeBy(2_000)
            runCurrent()
            assertEquals(ConnectionStatus.PROTOCOL_INVALID, vm.ui.value.status)
            assertEquals(good, vm.ui.value.sample)
        } finally {
            vm.onCleared()
        }
    }
}
