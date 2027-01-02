package com.tesla.envtelemetry

import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Test

class EndpointTest {
    @Test
    fun acceptsDefaultLocalHost() {
        val ep = Endpoint.parse(Endpoint.DEFAULT_HOST)
        assertNotNull(ep)
        assertEquals("http", ep!!.scheme)
        assertEquals("esp32s3-env-5bf8.local", ep.host)
        assertEquals(80, ep.port)
        assertEquals("http://esp32s3-env-5bf8.local:80/api/sensor", ep.apiUrl)
    }

    @Test
    fun acceptsExplicitSchemeAndPrivateIpv4() {
        assertEquals(80, Endpoint.parse("http://esp32s3-env-5bf8.local:80")!!.port)
        assertEquals("192.168.1.5", Endpoint.parse("192.168.1.5")!!.host)
        assertEquals("10.0.0.8", Endpoint.parse("10.0.0.8")!!.host)
        assertEquals("172.16.0.1", Endpoint.parse("172.16.0.1")!!.host)
        assertEquals("169.254.1.2", Endpoint.parse("169.254.1.2")!!.host)
    }

    @Test
    fun rejectsUnsafeEndpoints() {
        val bad = listOf(
            "",
            "   ",
            "https://esp32s3-env-5bf8.local",
            "http://example.com",
            "8.8.8.8",
            "192.168.1.5:8080",
            "192.168.1.5:abc",
            "192.168.1.5:",
            "192.168.1.5/",
            "http://esp32s3-env-5bf8.local/api/sensor",
            "esp32s3-env-5bf8.local?x=1",
            "esp32s3-env-5bf8.local#frag",
            "user@esp32s3-env-5bf8.local",
            "esp32s3-env-5bf8.local\n",
            "esp32s3-env-5bf8.local\u0000",
            "-bad.local",
            "bad-.local",
            "bad..local",
            "192.168.01.5",
            "192.168.1.256",
            "::1",
        )
        bad.forEach { assertNull("should reject: $it", Endpoint.parse(it)) }
    }
}
