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
import kotlin.math.ceil
import kotlin.math.floor

private val ChartDim = Color(0xFF2C9A52)
private val ChartMain = Color(0xFF5DFF8A)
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
            Text("湿度 %", color = ChartDim, fontFamily = FontFamily.Monospace, fontSize = 11.sp)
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
                val (tMin, tMax) = axisRange(temps, 4.0, 1.0)
                val (hMin, hMax) = axisRange(hums, 10.0, 2.0)

                for (y in listOf(top, (top + upperBottom) / 2f, upperBottom, mid, lowerTop, (lowerTop + bottom) / 2f, bottom)) {
                    drawLine(ChartDim, Offset(left, y), Offset(right, y), strokeWidth = 0.5.dp.toPx(), alpha = 0.45f)
                }
                drawLine(ChartDim, Offset(left, mid), Offset(right, mid), strokeWidth = 0.8.dp.toPx(), alpha = 0.8f)
                for (x in xs) {
                    drawLine(ChartDim, Offset(x, top), Offset(x, bottom), strokeWidth = 0.5.dp.toPx(), alpha = 0.25f)
                }
                drawLine(ChartDim, Offset(left, top), Offset(left, bottom), strokeWidth = 0.5.dp.toPx(), alpha = 0.45f)
                drawLine(ChartDim, Offset(right, top), Offset(right, bottom), strokeWidth = 0.5.dp.toPx(), alpha = 0.45f)

                listOf(tMax, (tMax + tMin) / 2, tMin).forEachIndexed { idx, v ->
                    val y = top + idx * (upperBottom - top) / 2f - 5.dp.toPx()
                    drawText(textMeasurer, fmt0(v), topLeft = Offset(2.dp.toPx(), y), style = axisStyle)
                }
                listOf(hMax, (hMax + hMin) / 2, hMin).forEachIndexed { idx, v ->
                    val y = lowerTop + idx * (bottom - lowerTop) / 2f - 5.dp.toPx()
                    drawText(textMeasurer, fmt0(v), topLeft = Offset(2.dp.toPx(), y), style = axisStyle)
                }

                drawSeries(temps, tMin, tMax, top, upperBottom, xs, ChartMain, 1.6.dp.toPx(), 2.5.dp.toPx())
                drawSeries(hums, hMin, hMax, lowerTop, bottom, xs, ChartDim, 1.6.dp.toPx(), 2.5.dp.toPx())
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

private fun axisRange(values: List<Double?>, minSpan: Double, pad: Double): Pair<Double, Double> {
    val valid = values.filterNotNull()
    if (valid.isEmpty()) return 0.0 to minSpan
    var lo = floor(valid.min() - pad)
    var hi = ceil(valid.max() + pad)
    if (hi - lo < minSpan) {
        val mid = (hi + lo) / 2.0
        lo = mid - minSpan / 2.0
        hi = mid + minSpan / 2.0
    }
    return lo to hi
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
        val ratio = ((v - min) / (max - min)).toFloat().coerceIn(0f, 1f)
        val point = Offset(xs[i], yBottom - ratio * (yBottom - yTop))
        previous?.let { drawLine(color, it, point, strokeWidth = lineWidth) }
        previous = point
        lastValid = point
    }
    if (values.lastOrNull() != null) {
        lastValid?.let { drawCircle(color, radius = dotRadius, center = it) }
    }
}
