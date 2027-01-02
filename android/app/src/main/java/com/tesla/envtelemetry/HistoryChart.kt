package com.tesla.envtelemetry

import androidx.compose.foundation.Canvas
import androidx.compose.foundation.border
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.runtime.Composable
import androidx.compose.ui.Modifier
import androidx.compose.ui.geometry.Offset
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.PathEffect
import androidx.compose.ui.text.TextStyle
import androidx.compose.ui.text.drawText
import androidx.compose.ui.text.font.FontFamily
import androidx.compose.ui.text.rememberTextMeasurer
import androidx.compose.ui.unit.dp
import androidx.compose.ui.unit.sp
import kotlin.math.abs
import kotlin.math.max
import kotlin.math.min

// 视觉规范：绿光终端风（与 TelemetryScreen / SevenDayChart 一致）
private val ChartBg = Color(0xFF07140B)
private val ChartMain = Color(0xFF5DFF8A)
private val ChartDim = Color(0xFF2C9A52)
private val ChartYellow = Color(0xFFFFD54F)

private const val GRID_LINES = 4

/**
 * M2 历史曲线（Compose Canvas 自绘折线，无第三方图表库）。
 *
 * 横轴语义：所有段共用 [ChartPoint.monotonicMs]（手机单调时钟，`elapsedRealtime`）统一
 * 刻度——取全体点的最小/最大 `monotonicMs` 线性映射到画布宽度，设备重启后的新段自然排在
 * 旧段右侧；段与段之间（断点）不连线，但横轴位置代表真实采样先后。
 *
 * @param series 由 [HistoryBuffer.snapshot] 输出的分段序列；段内依次连线，
 *   段与段之间（断点）不连线；`ChartPoint.stale == true` 的点以黄色圆点强调。
 * @param metric 当前指标（决定单位标签与数值格式），由外层切换控件传入。
 * @param thresholdHighC 高温阈值虚线（M3 ThresholdEngine 输出接入点；null 不绘制）。
 *   **仅 `metric == ChartMetric.TEMPERATURE` 时生效**，其他指标下该参数被忽略
 *   （阈值是温度专属概念，不参与湿度/气压图的纵轴范围与绘制）。
 * @param thresholdLowC 低温阈值虚线（同上）。生效时纳入纵轴自适应范围计算。
 */
@Composable
fun HistoryChart(
    series: List<HistorySegment>,
    metric: ChartMetric,
    modifier: Modifier = Modifier,
    thresholdHighC: Double? = null,
    thresholdLowC: Double? = null,
) {
    // 指标保护：阈值仅对温度图生效，湿度/气压图无条件忽略阈值参数
    val effThresholdHighC = if (metric == ChartMetric.TEMPERATURE) thresholdHighC else null
    val effThresholdLowC = if (metric == ChartMetric.TEMPERATURE) thresholdLowC else null
    val textMeasurer = rememberTextMeasurer()
    Canvas(
        modifier = modifier
            .fillMaxWidth()
            .height(160.dp)
            .border(0.5.dp, ChartDim),
    ) {
        drawRect(ChartBg)
        val left = 36.dp.toPx()
        val right = size.width - 6.dp.toPx()
        val top = 10.dp.toPx()
        val bottom = size.height - 18.dp.toPx()
        val axisStyle = TextStyle(
            color = ChartDim,
            fontSize = 10.sp,
            fontFamily = FontFamily.Monospace,
        )
        val allPoints = series.flatMap { it.points }

        if (allPoints.isEmpty()) {
            drawText(
                textMeasurer,
                "暂无数据",
                topLeft = Offset(left, (top + bottom) / 2f),
                style = axisStyle,
            )
            return@Canvas
        }

        // 纵轴自适应范围：覆盖全部数据点与（温度图生效的）阈值线，上下各留 10% 余量
        var lo = allPoints.minOf { it.value }
        var hi = allPoints.maxOf { it.value }
        effThresholdHighC?.let { hi = max(hi, it); lo = min(lo, it) }
        effThresholdLowC?.let { hi = max(hi, it); lo = min(lo, it) }
        val span = hi - lo
        val pad = if (span <= 0.0) max(1.0, abs(hi) * 0.1) else span * 0.1
        lo -= pad
        hi += pad

        // 横轴：全体点共用 monotonicMs（手机单调时钟）统一刻度，
        // 最小/最大值线性映射到画布宽度——断点新段位于旧段右侧，不重叠
        val minMonoMs = allPoints.minOf { it.monotonicMs }
        val maxMonoMs = allPoints.maxOf { it.monotonicMs }
        val monoSpanMs = (maxMonoMs - minMonoMs).coerceAtLeast(1L)

        // 水平网格 + 纵轴刻度
        for (i in 0..GRID_LINES) {
            val v = lo + (hi - lo) * i / GRID_LINES
            val y = yFor(v, lo, hi, top, bottom)
            drawLine(
                ChartDim,
                Offset(left, y),
                Offset(right, y),
                strokeWidth = 0.5.dp.toPx(),
                alpha = 0.4f,
            )
            drawText(
                textMeasurer,
                fmtAxis(v, metric),
                topLeft = Offset(2.dp.toPx(), y - 5.dp.toPx()),
                style = axisStyle,
            )
        }

        // 阈值高/低虚线（黄色，仅温度图生效，供 M3 ThresholdEngine 接入）
        val dash = PathEffect.dashPathEffect(floatArrayOf(8f, 6f))
        effThresholdHighC?.let { t ->
            val y = yFor(t, lo, hi, top, bottom)
            drawLine(
                ChartYellow,
                Offset(left, y),
                Offset(right, y),
                strokeWidth = 1.dp.toPx(),
                pathEffect = dash,
                alpha = 0.9f,
            )
        }
        effThresholdLowC?.let { t ->
            val y = yFor(t, lo, hi, top, bottom)
            drawLine(
                ChartYellow,
                Offset(left, y),
                Offset(right, y),
                strokeWidth = 1.dp.toPx(),
                pathEffect = dash,
                alpha = 0.9f,
            )
        }

        // 折线：段内连线，段间不连线；横轴为统一单调时钟刻度；陈旧点黄色圆点标记
        var lastOffset: Offset? = null
        val strokeWidth = 1.6.dp.toPx()
        val staleDot = 2.dp.toPx()
        for (seg in series) {
            var prev: Offset? = null
            for (p in seg.points) {
                val x = left + ((p.monotonicMs - minMonoMs).toDouble() / monoSpanMs * (right - left)).toFloat()
                val y = yFor(p.value, lo, hi, top, bottom)
                val pt = Offset(x, y)
                prev?.let { drawLine(ChartMain, it, pt, strokeWidth = strokeWidth) }
                if (p.stale) {
                    drawCircle(ChartYellow, radius = staleDot, center = pt)
                }
                prev = pt
                lastOffset = pt
            }
        }
        lastOffset?.let {
            drawCircle(ChartMain, radius = 2.5.dp.toPx(), center = it)
        }

        // 横轴时间刻度（相对最早采样点的秒数）
        val xStyle = TextStyle(
            color = ChartDim,
            fontSize = 9.sp,
            fontFamily = FontFamily.Monospace,
        )
        val halfMono = monoSpanMs / 2
        drawText(
            textMeasurer,
            "0s",
            topLeft = Offset(left, bottom + 2.dp.toPx()),
            style = xStyle,
        )
        drawText(
            textMeasurer,
            "${halfMono / 1000}s",
            topLeft = Offset((left + right) / 2f, bottom + 2.dp.toPx()),
            style = xStyle,
        )
        drawText(
            textMeasurer,
            "${monoSpanMs / 1000}s",
            topLeft = Offset(right - 18.dp.toPx(), bottom + 2.dp.toPx()),
            style = xStyle,
        )
    }
}

/** 数值 → 屏幕纵坐标（范围自适应后线性映射，越界钳制）。 */
private fun yFor(v: Double, lo: Double, hi: Double, yTop: Float, yBottom: Float): Float {
    val ratio = ((v - lo) / (hi - lo)).toFloat().coerceIn(0f, 1f)
    return yBottom - ratio * (yBottom - yTop)
}

/** 纵轴刻度格式：气压 2 位小数，温/湿 1 位小数。 */
private fun fmtAxis(v: Double, metric: ChartMetric): String =
    String.format(
        java.util.Locale.US,
        if (metric == ChartMetric.PRESSURE) "%.2f" else "%.1f",
        v,
    )
