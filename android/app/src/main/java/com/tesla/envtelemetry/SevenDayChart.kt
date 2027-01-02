package com.tesla.envtelemetry

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Box
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.material3.Text
import androidx.compose.runtime.Composable
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.drawscope.DrawScope
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.drawText
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.rememberTextMeasurer
import androidx.compose.ui.text.style.TextAlign
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import java.time.format.DateTimeFormatter
import java.util.Locale

private val ChartDim = Color(0xFF2C9A52)
private val ChartMain = Color(0xFF5DFF8A)
private val ChartYellow = Color(0xFFFFD54F)
private const val TEMP_MIN = 0.0
private const val TEMP_MAX = 45.0
private const val HUM_MIN = 0.0
private const val HUM_MAX = 100.0
private val DayLabelFmt: DateTimeFormatter = DateTimeFormatter.ofPattern("MM/dd", Locale.US)

@Composable
fun SevenDayChart(points: List<DailyPoint>, modifier: Modifier = Modifier) {
    val temps = points.map { it.avgTemperatureC }
    val hums = points.map { it.avgHumidityPct }
    val textMeasurer = rememberTextMeasurer()

    Column(modifier = modifier.fillMaxWidth(), horizontalAlignment = Alignment.CenterHorizontally) {
        Row(horizontalArrangement = Arrangement.Center) {
            Text("温度 ℃", color = ChartMain, fontFamily = FontFamily.Monospace, fontSize = 11.sp)
            Spacer(Modifier.padding(horizontal = 10.dp))
            Text("湿度 %", color = ChartYellow, fontFamily = FontFamily.Monospace, fontSize = 11.sp)
        }
        Spacer(Modifier.height(6.dp))
        Box(
            modifier = Modifier
                .fillMaxWidth()
                .height(150.dp)
                .border(0.5.dp, ChartDim)
                .padding(2.dp),
        ) {
            Canvas(modifier = Modifier.fillMaxSize()) {
                val left = 32.dp.toPx()
                val right = size.width - 4.dp.toPx()
                val top = 8.dp.toPx()
                val mid = 66.dp.toPx()
                val bottom = 124.dp.toPx()
                val upperBottom = mid - 6.dp.toPx()
                val lowerTop = mid + 6.dp.toPx()
                val xs = (0 until 7).map { left + it * (right - left) / 6f }
                val axisStyle = TextStyle(color = ChartDim, fontSize = 11.sp, fontFamily = FontFamily.Monospace)

                for (v in listOf(45.0, 30.0, 15.0, 0.0)) {
                    val y = yFor(v, TEMP_MIN, TEMP_MAX, top, upperBottom)
                    drawLine(ChartDim, Offset(left, y), Offset(right, y), strokeWidth = 0.5.dp.toPx(), alpha = 0.45f)
                    drawText(textMeasurer, fmt0(v), topLeft = Offset(2.dp.toPx(), y - 5.dp.toPx()), style = axisStyle)
                }
                drawLine(ChartDim, Offset(left, mid), Offset(right, mid), strokeWidth = 0.8.dp.toPx(), alpha = 0.8f)
                for (v in listOf(100.0, 75.0, 50.0, 25.0, 0.0)) {
                    val y = yFor(v, HUM_MIN, HUM_MAX, lowerTop, bottom)
                    drawLine(ChartDim, Offset(left, y), Offset(right, y), strokeWidth = 0.5.dp.toPx(), alpha = 0.45f)
                    if (v == 100.0 || v == 50.0 || v == 0.0) {
                        drawText(textMeasurer, fmt0(v), topLeft = Offset(2.dp.toPx(), y - 5.dp.toPx()), style = axisStyle)
                    }
                }
                for (x in xs) {
                    drawLine(ChartDim, Offset(x, top), Offset(x, bottom), strokeWidth = 0.5.dp.toPx(), alpha = 0.25f)
                }
                drawLine(ChartDim, Offset(left, top), Offset(left, bottom), strokeWidth = 0.5.dp.toPx(), alpha = 0.45f)
                drawLine(ChartDim, Offset(right, top), Offset(right, bottom), strokeWidth = 0.5.dp.toPx(), alpha = 0.45f)

                drawSeries(temps, TEMP_MIN, TEMP_MAX, top, upperBottom, xs, ChartMain, 1.6.dp.toPx(), 2.5.dp.toPx())
                drawSeries(hums, HUM_MIN, HUM_MAX, lowerTop, bottom, xs, ChartYellow, 1.6.dp.toPx(), 2.5.dp.toPx())
            }
            Row(
                modifier = Modifier
                    .fillMaxWidth()
                    .align(Alignment.BottomCenter)
                    .padding(start = 28.dp, end = 2.dp),
            ) {
                points.forEach { p ->
                    Text(
                        text = DayLabelFmt.format(p.date),
                        color = ChartDim,
                        fontFamily = FontFamily.Monospace,
                        fontSize = 11.sp,
                        textAlign = TextAlign.Center,
                        modifier = Modifier.weight(1f),
                    )
                }
            }
        }
    }
}

private fun fmt0(v: Double): String = String.format(Locale.US, "%.0f", v)

private fun yFor(v: Double, min: Double, max: Double, yTop: Float, yBottom: Float): Float {
    val ratio = ((v - min) / (max - min)).toFloat().coerceIn(0f, 1f)
    return yBottom - ratio * (yBottom - yTop)
}

private fun DrawScope.drawSeries(
    values: List<Double?>,
    min: Double,
    max: Double,
    yTop: Float,
    yBottom: Float,
    xs: List<Float>,
    color: Color,
    lineWidth: Float,
    dotRadius: Float,
) {
    var previous: Offset? = null
    var lastValid: Offset? = null
    for (i in values.indices) {
        val v = values[i]
        if (v == null || i >= xs.size) {
            previous = null
            continue
        }
        val point = Offset(xs[i], yFor(v, min, max, yTop, yBottom))
        previous?.let { drawLine(color, it, point, strokeWidth = lineWidth) }
        previous = point
        lastValid = point
    }
    if (values.lastOrNull() != null) {
        lastValid?.let { drawCircle(color, radius = dotRadius, center = it) }
    }
}
