package com.tesla.envtelemetry

import java.lang.Double.doubleToRawLongBits
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class TelemetryParserTest {
    private val realResponse = """
        {"v":1,"uptime_ms":26110,"temperature_c":18.16,"humidity_pct":41.53,"th_valid":true,
         "th_age_ms":3211,"th_seq":5,"pressure_kpa":100.12,"pressure_valid":true,
         "pressure_age_ms":3262,"pressure_seq":4}
    """.trimIndent()

    @Test
    fun realFirmwareResponseIsValid() {
        val result = TelemetryParser.parse(realResponse)
        assertTrue(result is ParseResult.Valid)
        val s = (result as ParseResult.Valid).sample
        assertEquals(26110L, s.uptimeMs)
        assertEquals(18.16, s.temperatureC!!, 0.0001)
        assertEquals(41.53, s.humidityPct!!, 0.0001)
        assertEquals(100.12, s.pressureKpa!!, 0.0001)
        assertEquals(3211L, s.thAgeMs)
        assertEquals(5L, s.thSeq)
        assertEquals(3262L, s.pressureAgeMs)
        assertEquals(4L, s.pressureSeq)
    }

    @Test
    fun invalidProtocolCases() {
        val bad = listOf(
            "",
            "[]",
            "not json",
            "null",
            """{"v":2,"uptime_ms":1}""",
            """{"v":"1","uptime_ms":1}""",
            """{"v":1.0,"uptime_ms":1}""",
            """{"v":1,"uptime_ms":-1}""",
            """{"v":1,"uptime_ms":1.5}""",
            """{"v":1,"uptime_ms":"100"}""",
            """{"v":1}""",
            """{"v":1,"uptime_ms":9223372036854775808}""",
        )
        bad.forEach { assertEquals("should reject: $it", ParseResult.InvalidProtocol, TelemetryParser.parse(it)) }
    }

    @Test
    fun nullFieldsAndStale() {
        val json = """{"v":1,"uptime_ms":100,"temperature_c":null,"humidity_pct":41.0,
            "th_valid":false,"th_age_ms":9000,"pressure_kpa":null,"pressure_valid":false,
            "pressure_age_ms":9000}"""
        val result = TelemetryParser.parse(json)
        assertTrue(result is ParseResult.Stale)
        val s = (result as ParseResult.Stale).sample
        assertNull(s.temperatureC)
        assertNull(s.humidityPct)
        assertNull(s.pressureKpa)
        assertNull(s.thAgeMs)
        assertNull(s.pressureAgeMs)
    }

    @Test
    fun stringNumberAndOverflowRejected() {
        val json = """{"v":1,"uptime_ms":100,"temperature_c":"18.2","humidity_pct":40.0,
            "th_valid":true,"th_age_ms":100,"pressure_kpa":1e309,"pressure_valid":true,
            "pressure_age_ms":100}"""
        val result = TelemetryParser.parse(json)
        assertTrue(result is ParseResult.Stale)
        val s = (result as ParseResult.Stale).sample
        assertNull(s.temperatureC)
        assertNull(s.pressureKpa)
    }

    @Test
    fun minusZeroNormalizedToPlusZero() {
        val json = """{"v":1,"uptime_ms":100,"temperature_c":-0.0,"humidity_pct":0.0,
            "th_valid":true,"th_age_ms":100,"pressure_kpa":0.0,"pressure_valid":true,
            "pressure_age_ms":100}"""
        val result = TelemetryParser.parse(json)
        assertTrue(result is ParseResult.Valid)
        val s = (result as ParseResult.Valid).sample
        assertEquals(0L, doubleToRawLongBits(s.temperatureC!!))
    }

    @Test
    fun freshnessBoundaryAt5000Ms() {
        val fresh = """{"v":1,"uptime_ms":100,"temperature_c":20.0,"humidity_pct":50.0,
            "th_valid":true,"th_age_ms":5000,"pressure_kpa":100.0,"pressure_valid":true,
            "pressure_age_ms":5000}"""
        assertTrue(TelemetryParser.parse(fresh) is ParseResult.Valid)
        assertTrue(TelemetryParser.parse(fresh.replace("5000", "5001")) is ParseResult.Stale)
    }
}
