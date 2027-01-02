package com.tesla.envtelemetry

import androidx.compose.foundation.background
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.width
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.produceState
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import java.time.LocalDateTime
import java.time.format.DateTimeFormatter
import java.util.Locale
import kotlinx.coroutines.delay

private val Bg = Color(0xFF07140B)
private val Main = Color(0xFF5DFF8A)
private val Dim = Color(0xFF2C9A52)
private val DateFmt: DateTimeFormatter = DateTimeFormatter.ofPattern("yyyy-MM-dd E", Locale.CHINA)
private val TimeFmt: DateTimeFormatter = DateTimeFormatter.ofPattern("HH:mm:ss", Locale.CHINA)

@Composable
fun TelemetryScreen(
    state: UiState,
    dailyPoints: List<DailyPoint> = emptyList(),
    onOpenSettings: () -> Unit = {},
) {
    val now by produceState(initialValue = LocalDateTime.now()) {
        while (true) {
            value = LocalDateTime.now()
            delay(1_000L)
        }
    }
    Column(
        modifier = Modifier
            .fillMaxSize()
            .background(Bg)
            .verticalScroll(rememberScrollState())
            .padding(16.dp),
        horizontalAlignment = Alignment.CenterHorizontally,
        verticalArrangement = Arrangement.Center,
    ) {
        Text(
            text = DateFmt.format(now),
            color = Dim,
            fontFamily = FontFamily.Monospace,
            fontSize = 13.sp,
        )
        Spacer(Modifier.height(4.dp))
        Text(
            text = TimeFmt.format(now),
            color = Main,
            fontFamily = FontFamily.Monospace,
            fontSize = 20.sp,
            fontWeight = FontWeight.Bold,
        )
        Spacer(Modifier.height(12.dp))
        Spacer(Modifier.height(1.dp).width(170.dp).background(Dim))
        Spacer(Modifier.height(16.dp))
        Text(
            text = "ESP32-S3 环境遥测",
            color = Main,
            fontFamily = FontFamily.Monospace,
            fontSize = 17.sp,
            fontWeight = FontWeight.Bold,
        )
        Spacer(Modifier.height(6.dp))
        Text(
            text = "状态: ${state.status.label}${state.detail?.let { " ($it)" } ?: ""}",
            color = Dim,
            fontFamily = FontFamily.Monospace,
            fontSize = 13.sp,
        )
        Spacer(Modifier.height(18.dp))
        val s = state.sample
        MetricRow("温度", s?.temperatureC?.let { "${fmt(it, 1)} C" })
        MetricRow("湿度", s?.humidityPct?.let { "${fmt(it, 1)} %" })
        MetricRow("气压", s?.pressureKpa?.let { "${fmt(it, 2)} kPa" })
        MetricRow("运行", s?.uptimeMs?.let { "${it / 1000} s" })
        Text(
            text = "时龄 " + (s?.let {
                "温湿度=${it.thAgeMs?.let { a -> "${a}ms" } ?: "--"} " +
                    "气压=${it.pressureAgeMs?.let { a -> "${a}ms" } ?: "--"}"
            } ?: "--"),
            color = Main,
            fontFamily = FontFamily.Monospace,
            fontSize = 13.sp,
        )
        Spacer(Modifier.height(14.dp))
        Text("地址: ${state.host}", color = Dim, fontFamily = FontFamily.Monospace, fontSize = 12.sp)
        Spacer(Modifier.height(14.dp))
        SevenDayChart(dailyPoints)
        Spacer(Modifier.height(8.dp))
        TextButton(onClick = onOpenSettings) {
            Text("设置", color = Main, fontFamily = FontFamily.Monospace, fontSize = 13.sp)
        }
        Text("M1 · dev-debug · 可配置主机", color = Dim, fontFamily = FontFamily.Monospace, fontSize = 12.sp)
    }
}

@Composable
private fun MetricRow(label: String, value: String?) {
    Row(
        horizontalArrangement = Arrangement.Center,
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(
            text = label,
            color = Main,
            fontFamily = FontFamily.Monospace,
            fontSize = 17.sp,
            textAlign = TextAlign.End,
            modifier = Modifier.width(56.dp),
        )
        Spacer(Modifier.width(14.dp))
        Text(
            text = value ?: "--",
            color = Main,
            fontFamily = FontFamily.Monospace,
            fontSize = 17.sp,
        )
    }
    Spacer(Modifier.height(8.dp))
}

private fun fmt(v: Double, digits: Int): String =
    String.format(Locale.US, "%.${digits}f", v)
