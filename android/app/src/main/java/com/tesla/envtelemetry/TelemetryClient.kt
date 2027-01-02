package com.tesla.envtelemetry

import java.io.IOException
import java.net.Proxy
import java.util.concurrent.TimeUnit
import okhttp3.Call
import okhttp3.OkHttpClient
import okhttp3.Request

interface TelemetryClient {
    fun fetch(endpoint: Endpoint): FetchOutcome

    /** 取消在途请求；M1 actor 取消 pollingJob 时调用，默认空实现兼容测试桩。 */
    fun cancelActive() = Unit
}

class OkHttpTelemetryClient : TelemetryClient {
    private val client: OkHttpClient = OkHttpClient.Builder()
        .connectTimeout(3, TimeUnit.SECONDS)
        .readTimeout(3, TimeUnit.SECONDS)
        .callTimeout(4, TimeUnit.SECONDS)
        .followRedirects(false)
        .followSslRedirects(false)
        .proxy(Proxy.NO_PROXY)
        .retryOnConnectionFailure(false)
        .build()

    @Volatile
    private var activeCall: Call? = null

    @Synchronized
    override fun cancelActive() {
        activeCall?.cancel()
        activeCall = null
    }

    override fun fetch(endpoint: Endpoint): FetchOutcome {
        val request = Request.Builder()
            .url(endpoint.apiUrl)
            .get()
            .header("Connection", "close")
            .build()
        val call = client.newCall(request)
        synchronized(this) { activeCall = call }
        return try {
            call.execute().use { response ->
                FetchOutcome.HttpResponse(response.code, response.body?.string().orEmpty())
            }
        } catch (e: IOException) {
            FetchOutcome.NetworkFailure(e.message ?: "network error")
        } finally {
            synchronized(this) {
                if (activeCall === call) activeCall = null
            }
        }
    }
}
