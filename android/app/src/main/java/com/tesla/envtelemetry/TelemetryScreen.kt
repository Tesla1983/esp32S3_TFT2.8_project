package com.tesla.envtelemetry

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import java.util.Locale

private val Bg = Color(0xFF07140B)
private val Main = Color(0xFF5DFF8A)
private val Dim = Color(0xFF2C9A52)

@Composable
fun TelemetryScreen(state: UiState) {
    Column(
        modifier = Modifier
            .fillMaxSize()
            .background(Bg)
            .verticalScroll(rememberScrollState())
            .padding(16.dp),
    ) {
        Text(
            text = "ESP32-S3 环境遥测",
            color = Main,
            fontFamily = FontFamily.Monospace,
            fontSize = 20.sp,
            fontWeight = FontWeight.Bold,
        )
        Spacer(Modifier.height(6.dp))
        Text(
            text = "状态: ${state.status.label}${state.detail?.let { " ($it)" } ?: ""}",
            color = Dim,
            fontFamily = FontFamily.Monospace,
            fontSize = 14.sp,
        )
        Spacer(Modifier.height(18.dp))
        val s = state.sample
        RowText("温度", s?.temperatureC?.let { "${fmt(it, 1)} C" })
        RowText("湿度", s?.humidityPct?.let { "${fmt(it, 1)} %" })
        RowText("气压", s?.pressureKpa?.let { "${fmt(it, 2)} kPa" })
        RowText("运行", s?.uptimeMs?.let { "${it / 1000} s" })
        RowText(
            "时龄",
            s?.let {
                "温湿度=${it.thAgeMs?.let { a -> "${a}ms" } ?: "--"} " +
                    "气压=${it.pressureAgeMs?.let { a -> "${a}ms" } ?: "--"}"
            },
        )
        Spacer(Modifier.height(18.dp))
        Text("地址: ${state.host}", color = Dim, fontFamily = FontFamily.Monospace, fontSize = 13.sp)
        Text("M0 · dev-debug · 固定主机", color = Dim, fontFamily = FontFamily.Monospace, fontSize = 12.sp)
    }
}

@Composable
private fun RowText(label: String, value: String?) {
    Text(
        text = "$label  ${value ?: "--"}",
        color = Main,
        fontFamily = FontFamily.Monospace,
        fontSize = 18.sp,
    )
    Spacer(Modifier.height(8.dp))
}

private fun fmt(v: Double, digits: Int): String =
    String.format(Locale.US, "%.${digits}f", v)
