package com.tesla.envtelemetry

import java.io.IOException
import java.net.Proxy
import java.util.concurrent.TimeUnit
import okhttp3.OkHttpClient
import okhttp3.Request

interface TelemetryClient {
    fun fetch(endpoint: Endpoint): FetchOutcome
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

    override fun fetch(endpoint: Endpoint): FetchOutcome {
        val request = Request.Builder()
            .url(endpoint.apiUrl)
            .get()
            .header("Connection", "close")
            .build()
        return try {
            client.newCall(request).execute().use { response ->
                FetchOutcome.HttpResponse(response.code, response.body?.string().orEmpty())
            }
        } catch (e: IOException) {
            FetchOutcome.NetworkFailure(e.message ?: "network error")
        }
    }
}
