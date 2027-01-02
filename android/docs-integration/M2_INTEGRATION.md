# M2 曲线模块集成说明（HistoryBuffer + HistoryChart）

对应方案：`docs/android-app-plan.md` §6.3（历史曲线）、§6.6（三路分流）、§7 表格 M2 行。
M2 交付为**纯新增文件**，未修改任何现有文件；下述集成改动需在合入阶段由 M1/主工程负责人执行。

## 1. 交付文件清单

| 文件 | 说明 |
|---|---|
| `android/app/src/main/java/com/tesla/envtelemetry/HistoryBuffer.kt` | 纯 JVM：`HistorySample` / `ChartPoint` / `HistorySegment` / `ChartMetric` / `HistoryBuffer`（600 点环形缓冲 + 断点规则） |
| `android/app/src/main/java/com/tesla/envtelemetry/HistoryChart.kt` | Compose：`@Composable HistoryChart(...)`，Canvas 自绘折线 + 自适应纵轴 + 阈值虚线 |
| `android/app/src/test/java/com/tesla/envtelemetry/HistoryBufferTest.kt` | 纯 JVM JUnit4 单测（无协程）。覆盖场景：①uptime 回退断点；②单次相等容错；③连续相等断点；④>10s 断线断点（含 10s 边界不断）；⑤温湿/气压字段独立断开；⑥null 数值断开；⑦陈旧标记（age>5000、边界=5000、年龄缺失、气压独立、无效组不标陈旧）；⑧600 点环形覆盖最旧（含自定义小容量）；⑨snapshotAll / clear / `HistorySample.from`；⑩monotonicMs 统一横轴语义（重启新段位于旧段右侧、两次断线恢复多段按采样先后排序、环形覆盖后剩余点映射正确） |

## 2. 关键接口签名

```kotlin
// HistoryBuffer.kt
enum class ChartMetric { TEMPERATURE, HUMIDITY, PRESSURE }
data class ChartPoint(val monotonicMs: Long, val value: Double, val stale: Boolean)
// monotonicMs = append 时注入的手机单调时钟（elapsedRealtime），全体点共用统一横轴刻度，
// 重启后的新段自然排在旧段右侧；禁止使用 System.currentTimeMillis()
data class HistorySegment(val points: List<ChartPoint>)
data class HistorySample(
    val uptimeMs: Long,
    val temperatureC: Double?, val humidityPct: Double?, val pressureKpa: Double?,
    val thValid: Boolean, val pressureValid: Boolean,
    val thAgeMs: Long?, val pressureAgeMs: Long?,
) {
    val thStale: Boolean      // thValid 且（age 缺失或 > 5000ms）
    val pressureStale: Boolean
    val stale: Boolean        // 任一组陈旧
    companion object {
        const val STALE_AGE_MS = 5000L
        fun from(s: TelemetrySample): HistorySample   // 复用既有解析模型
    }
}
class HistoryBuffer(val capacity: Int = 600) {
    val size: Int
    fun append(sample: HistorySample, nowMs: Long)    // nowMs = 单调时钟（elapsedRealtime）
    fun snapshot(metric: ChartMetric): List<HistorySegment>
    fun snapshotAll(): Map<ChartMetric, List<HistorySegment>>
    fun clear()
    companion object {
        const val DEFAULT_CAPACITY = 600
        const val GAP_BREAK_MS = 10_000L   // > 10s 无成功样本 ⇒ 断点（严格大于）
        const val EQUAL_BREAK_COUNT = 2    // uptime 连续相等 ≥2 次 ⇒ 断点
    }
}

// HistoryChart.kt
@Composable
fun HistoryChart(
    series: List<HistorySegment>,
    metric: ChartMetric,
    modifier: Modifier = Modifier,
    thresholdHighC: Double? = null,   // M3 阈值虚线接入点
    thresholdLowC: Double? = null,
)
```

## 3. 集成步骤

### 3.1 ViewModel（`TelemetryViewModel.kt`，需改动的现有文件）

1. 持有实例：`private val historyBuffer = HistoryBuffer()`（内存级，不落盘，随 ViewModel 销毁清空）。
2. 在轮询结果处理处按 **§6.6 三路分流** 调用：
   - 仅当 `myEpoch == epoch && isActive` 且解析结果为 **`ParseResult.Valid` 或 `ParseResult.Stale`** 时：
     ```kotlin
     historyBuffer.append(HistorySample.from(sample), SystemClock.elapsedRealtime())
     ```
   - `ParseResult.InvalidProtocol` 与网络失败（`FetchOutcome.NetworkFailure` / HTTP 非 200）
     **不调用 append**（协议异常 ≠ 断线，不入缓冲）。
3. 每次成功 append 后刷新曲线状态到 `UiState`（建议新增字段，如
   `history: Map<ChartMetric, List<HistorySegment>> = historyBuffer.snapshotAll()`），
   使曲线随轮询滚动刷新。

### 3.2 Screen（`TelemetryScreen.kt`，需改动的现有文件）

- 嵌入位置：主页**数值区之下、七天双象限曲线（`SevenDayChart`）之上**；
- 切换控件：一行 `FilterChip`/`SegmentedButton`（温度 / 湿度 / 气压），选中态存入
  `remember { mutableStateOf(ChartMetric.TEMPERATURE) }`（持久化到设置页的
  `曲线选项` 可后续接入 `SharedPreferences`）；
- 调用（阈值参数**按指标传参**：仅温度图传阈值，湿度/气压图不传——图内亦有指标保护双保险）：
  ```kotlin
  HistoryChart(
      series = uiState.history[metric] ?: emptyList(),
      metric = metric,
      modifier = Modifier.fillMaxWidth().padding(horizontal = 8.dp),
      thresholdHighC = if (metric == ChartMetric.TEMPERATURE) highThreshold else null,
      thresholdLowC = if (metric == ChartMetric.TEMPERATURE) lowThreshold else null,
  )
  ```

### 3.3 阈值虚线接 M3（`ThresholdEngine`）

- M3 的 `ThresholdStore` / 阈值状态机输出当前生效的高/低温阈值（℃）；
- 直接作为 `thresholdHighC` / `thresholdLowC` 传入；为 `null` 时不绘制虚线；
- **阈值仅温度图生效**：`HistoryChart` 内部对非 `TEMPERATURE` 指标无条件忽略阈值参数
  （不绘制虚线、也不纳入纵轴自适应范围），调用方按 §3.2 按指标传参形成双保险；
- 虚线为黄色（`#FFD54F`）dash 折线，且阈值纳入纵轴自适应范围计算（不会被裁出视野）；
- 阈值仅在合法校验（`high/low ∈ [-40,85]`、`high-low ≥ 1.0℃`）通过后传入，M2 不做二次校验。

## 4. 断点行为速查

| 场景 | 判定 | 表现 |
|---|---|---|
| 设备重启 | `uptime_ms < 上一点` | 断点，新段按手机单调时钟（monotonicMs）排在旧段右侧，不与旧段重叠 |
| 重复采样抖动 | `uptime_ms == 上一点` 单次 | 样本不入缓冲、不断线 |
| 重复采样异常 | 连续 ≥2 次相等 | 断点，该样本为新段起点 |
| 长期断线恢复 | 距上次成功样本 > 10 000 ms（单调时钟） | 断点；≤ 10 s 恢复保持连续 |
| 字段无效 | `thValid=false` / `pressureValid=false` / 数值 null | 该指标独立断开不连线，另一组不受影响 |
| 陈旧样本 | age > 5000 ms 或年龄字段缺失 | 可入曲线，点带 `stale`，图中黄色圆点强调 |

## 5. 已知限制

1. **M2 不含七天日汇总曲线**——该能力已由 M0 的 `SevenDayChart` + `DailyAggregator` /
   `SharedPrefsDailyStore` 实现，二者独立共存，勿重复实现；
2. 缓冲仅内存，App 退出/进程被杀即清空，不落盘（方案 §6.3 明确不持久化）；
3. `HistoryBuffer` 非线程安全：约定仅在主线程 / ViewModel 主协程读写；
4. `HistoryChart` 单次只绘制一个指标，同屏多曲线（方案允许"可切换或同屏"）未做，切换由外层控件完成；
5. 横轴为**手机单调时钟**（`ChartPoint.monotonicMs`，来自 `SystemClock.elapsedRealtime()`，
   禁止 wall clock）：全体点共用统一横轴刻度，断点段之间不连线，但横轴位置代表真实采样
   先后（重启后的新段排在旧段右侧，不重叠）；刻度标签为相对最早采样点的秒数；
6. 空数据时显示"暂无数据"占位，不画网格。

## 6. 待协调事项

- `TelemetryViewModel.kt` / `TelemetryScreen.kt` / `UiState` 的嵌入改动未由 M2 执行
  （纪律禁止修改现有文件），需与主工程负责人确认合入时机；
- `UiState.history` 字段命名与刷新频率（每轮 append 后 snapshot 一次）请主工程确认；
- 曲线开关（显示温度/湿度/两者、点数 600）的持久化键位需与设置页负责人对齐
  （方案 §4.2 曲线选项）。
