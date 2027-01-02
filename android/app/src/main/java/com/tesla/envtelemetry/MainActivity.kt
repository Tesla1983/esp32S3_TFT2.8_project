package com.tesla.envtelemetry

import android.os.Bundle
import androidx.activity.ComponentActivity
import androidx.activity.compose.setContent
import androidx.compose.runtime.collectAsState
import androidx.compose.runtime.getValue
import androidx.lifecycle.DefaultLifecycleObserver
import androidx.lifecycle.LifecycleOwner
import androidx.lifecycle.ViewModel
import androidx.lifecycle.ViewModelProvider

class MainActivity : ComponentActivity() {
    private lateinit var viewModel: TelemetryViewModel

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
            override fun onStart(owner: LifecycleOwner) = viewModel.onStart()
            override fun onStop(owner: LifecycleOwner) = viewModel.onStop()
        })
        setContent {
            val state by viewModel.ui.collectAsState()
            val daily by viewModel.daily.collectAsState()
            TelemetryScreen(state, daily)
        }
    }
}
