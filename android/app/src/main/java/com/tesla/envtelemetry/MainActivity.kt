package com.tesla.envtelemetry

import android.content.Context
import android.net.ConnectivityManager
import android.net.Network
import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.lifecycle.DefaultLifecycleObserver
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider

class MainActivity : ComponentActivity() {
    private lateinit var viewModel: TelemetryViewModel
    private var networkCallback: ConnectivityManager.NetworkCallback? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val factory = object : ViewModelProvider.Factory {
            @Suppress("UNCHECKED_CAST")
            override fun <T : ViewModel> create(modelClass: Class<T>): T {
                return TelemetryViewModel(
                    host = Endpoint.DEFAULT_HOST,
                    dailyStore = SharedPrefsDailyStore(applicationContext),
                ) as T
            }
        }
        viewModel = ViewModelProvider(this, factory)[TelemetryViewModel::class.java]
        lifecycle.addObserver(object : DefaultLifecycleObserver {
            override fun onStart(owner: LifecycleOwner) {
                viewModel.onStart()
                registerNetworkCallback()
            }

            override fun onStop(owner: LifecycleOwner) {
                unregisterNetworkCallback()
                viewModel.onStop()
            }
        })
        setContent {
            var showSettings by remember { mutableStateOf(false) }
            val state by viewModel.ui.collectAsState()
            val daily by viewModel.daily.collectAsState()
            if (showSettings) {
                SettingsScreen(
                    currentHost = state.host,
                    onSave = { viewModel.setHost(it) },
                    onBack = { showSettings = false },
                )
            } else {
                TelemetryScreen(state, daily, onOpenSettings = { showSettings = true })
            }
        }
    }

    private fun registerNetworkCallback() {
        if (networkCallback != null) return
        val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager ?: return
        val cb = object : ConnectivityManager.NetworkCallback() {
            override fun onAvailable(network: Network) {
                if (lifecycle.currentState.isAtLeast(Lifecycle.State.STARTED)) {
                    viewModel.onNetworkAvailable()
                }
            }
        }
        try {
            cm.registerDefaultNetworkCallback(cb)
            networkCallback = cb
        } catch (_: Exception) {
            // 部分定制 ROM 不支持默认网络回调，退避重试仍可恢复
        }
    }

    private fun unregisterNetworkCallback() {
        val cm = getSystemService(Context.CONNECTIVITY_SERVICE) as? ConnectivityManager ?: return
        networkCallback?.let { runCatching { cm.unregisterNetworkCallback(it) } }
        networkCallback = null
    }
}
