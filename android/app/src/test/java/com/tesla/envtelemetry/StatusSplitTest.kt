package com.tesla.envtelemetry

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class StatusSplitTest {
    private val valid = """{"v":1,"uptime_ms":100,"temperature_c":20.0,"humidity_pct":50.0,
        "th_valid":true,"th_age_ms":100,"pressure_kpa":100.0,"pressure_valid":true,
        "pressure_age_ms":100}"""
    private val stale = """{"v":1,"uptime_ms":100,"temperature_c":null,"humidity_pct":50.0,
        "th_valid":false,"th_age_ms":9000,"pressure_kpa":null,"pressure_valid":false,
        "pressure_age_ms":9000}"""

    @Test
    fun networkFailureIsRetrying() {
        val (status, parsed) = StatusClassifier.classify(FetchOutcome.NetworkFailure("timeout"))
        assertEquals(ConnectionStatus.RETRYING, status)
        assertEquals(null, parsed)
    }

    @Test
    fun httpNon200IsProtocolInvalid() {
        val (status, parsed) = StatusClassifier.classify(FetchOutcome.HttpResponse(404, valid))
        assertEquals(ConnectionStatus.PROTOCOL_INVALID, status)
        assertEquals(ParseResult.InvalidProtocol, parsed)
    }

    @Test
    fun invalidProtocolIsDistinctFromNetwork() {
        val (status, parsed) = StatusClassifier.classify(FetchOutcome.HttpResponse(200, """{"v":9}"""))
        assertEquals(ConnectionStatus.PROTOCOL_INVALID, status)
        assertEquals(ParseResult.InvalidProtocol, parsed)
    }

    @Test
    fun staleAndValidSplit() {
        val staleResult = StatusClassifier.classify(FetchOutcome.HttpResponse(200, stale))
        assertEquals(ConnectionStatus.STALE, staleResult.first)
        assertTrue(staleResult.second is ParseResult.Stale)

        val validResult = StatusClassifier.classify(FetchOutcome.HttpResponse(200, valid))
        assertEquals(ConnectionStatus.CONNECTED, validResult.first)
        assertTrue(validResult.second is ParseResult.Valid)
    }

    @Test
    fun backoffSequence() {
        assertEquals(4_000L, BackoffPolicy.next(2_000L))
        assertEquals(8_000L, BackoffPolicy.next(4_000L))
        assertEquals(30_000L, BackoffPolicy.next(8_000L))
        assertEquals(30_000L, BackoffPolicy.next(30_000L))
    }
}
