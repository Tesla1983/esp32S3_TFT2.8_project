package com.tesla.envtelemetry

object BackoffPolicy {
    const val SUCCESS_INTERVAL_MS = 2_000L

    fun next(currentMs: Long): Long = when (currentMs) {
        2_000L -> 4_000L
        4_000L -> 8_000L
        else -> 30_000L
    }
}
