# LVGL 9.5 陀螺仪姿态仪 GUI —— 设计与实施规划

> 状态：v1（arc+气泡）已实现；**v2 真 ADI 表盘已实现并烧录验证（2026-09-18）**，结构与角度约定见 2.3。后续优化见第 6 节。
> **第十轮（2026-09-18）**：新增**开机引导页**（圆角百分比进度条；IMU 初始化/校准 ∥ WiFi 连接 + 阿里 NTP 授时，
> 完成后淡入主界面）；状态栏右上角改为 `IMU nHz HH:MM`（阿里 NTP 北京时间 24 小时制，未同步显示 `--:--`），
> 原开机时长 `MM:SS` 移入气压卡内右侧（详见 2.5 / 3.4 / 8.3）。
> 相关开关（`main/main.c`）：`APP_RUN_IMU_GUI 1`、`APP_LCD_SELF_TEST 0`、`APP_RUN_LVGL_BENCHMARK 0`、`APP_BOOT_SCREEN 1`。

## 1. 目标与边界

| 项 | 决定 |
| --- | --- |
| 屏幕 | ILI9341 2.8" 240x320 竖屏，RGB565，SPI2 @40MHz（`main/lcd.h`） |
| LVGL | 9.5.0（`lvgl/lvgl`），port 用 `espressif/esp_lvgl_port` 2.9.0 |
| 显示接管方 | `gui_init()`（内部 `lvgl_port_init` + `lvgl_port_add_disp`），唯一接管者 |
| 互斥关系 | `lcd_test_*`（自检）与 LVGL 不能共存：两者都会覆盖 panel IO 的 `on_color_trans_done`。自检只能在 `gui_init()` 之前跑 |
| 界面语言 | 仅 ASCII（Montserrat 14/20/24/26，无中文字库；中文文案见第 6 节） |
| 触摸/按键 | 无（本板无触摸），界面只读展示 |

## 2. 页面结构（双屏：引导页 → 主页面，均无滚动）

```
┌──────────────────────────────────┐  y=0  状态栏(22px, #151B22)
│ WIFI -58 dBm       IMU 20Hz 21:52 │       左: RSSI(绿=已连)
│                                   │       右: "IMU"+实测采样率(1s窗口)+NTP 北京时间 HH:MM(未同步 → --:--)
├──────────────────────────────────┤
│            ╭──────────╮          │  y=26 姿态表盘(ADI) 156x156 居中
│         ╭──┤  ╲    ╱  ├──╮       │       ├ 天地球: 150x150 lv_canvas 自绘(上蓝下棕)
│         │  │   ╲  ╱   │  │       │       │  地平线: roll 倾斜 / pitch 平移(1px/°)
│         │  │ ───┼W─── │  │       │       ├ 刻度环: 整圈 360°, 30°主/10°次 + 顶部▼索引
│         ╰──┤   ╱  ╲   ├──╯       │       ├ 俯仰梯: ±10..±60 (数字 ±10/±20/±30)
│            ╰──────────╯          │       └ 机翼符号(固定水平/倾角变色) + 滚转指针(跟天地转)
├──────────────────────────────────┤  y=192 角度行（montserrat_20）
│  R +12.4      P -03.2   Y +087.4 │       roll / pitch / (yaw=6轴积分, 会漂移)
├──────────────────────────────────┤  y=212 环境卡（AHT20）110x52 两张
│  TEMP          HUM               │
│  24.6C         55.2%             │
├──────────────────────────────────┤  y=268 气压卡（BMP280）228x26
│  P 101.3 kPa              03:12  │       左: 气压  右: 开机时长 MM:SS（亮绿，同字体；第十轮搬入）
├──────────────────────────────────┤  y=296 陀螺仪行（montserrat_14）
│  G X +1.2 Y -0.4 Z +0.1 dps      │
└──────────────────────────────────┘  y=320

引导页（第十轮，开机到初始化完成期间显示，240x320 同底色）：
    y=84   ATTITUDE SENSOR          (montserrat_20, C_TEXT, 居中)
    y=110  ESP32-S3 / SENSOR INIT   (montserrat_14, C_DIM,  居中)
    y=150  ╭──────────────────────────────────────────╮  180x14 圆角胶囊进度条
           │██████████████████████████                │  track=C_PANEL+1px 边框, 指示器=C_ACCENT
           ╰──────────────────────────────────────────╯  radius=LV_RADIUS_CIRCLE
    y=174  62%                      (montserrat_26, C_TEXT, 居中)
    y=236  SYNCING TIME             (montserrat_14, C_DIM,  居中, 阶段文案)

天地球：上半为天空(蓝 `#2E7BD6`)、下半为地面(棕 `#8B5A2B`)，中间是白色地平线；
**v2 起地平线随姿态变化**（roll 倾斜、pitch 上下平移），而机翼符号 (W) 固定水平、不随姿态变化。
```

### 2.1 widget 树与代码位置（`main/gui.c`）

| 区域 | 创建函数 | 关键 API |
| --- | --- | --- |
| 状态栏 | `gui_create_statusbar()` | `gui_add_panel` + `lv_obj_align`；左 RSSI、右 `IMU nHz HH:MM` |
| 表盘外框 | `gui_create_dial()` | `lv_obj_create` + 自绘圆角/边框（尺寸位置与 v1 完全一致） |
| 天地/刻度/符号 | `gui_create_dial()` → `gui_adi_render()` | `lv_canvas_create` + `lv_canvas_set_buffer`（150x150 RGB565，PSRAM 45KB）+ 自写光栅 `gui_dspan` / `gui_dline` / `gui_dmask_row` |
| 俯仰梯数字 | `gui_create_dial()` | 6×`gui_add_label`（文本固定，位置由 `gui_dial_place_labels()` 每帧更新） |
| 表盘刷新 | `gui_update_attitude()` | 0.5° 量化 + `lv_obj_invalidate(s_dial_canvas)`（单脏矩形） |
| 角度行/卡片/陀螺行 | `gui_create_cards()` | `gui_add_label` + `lv_obj_set_pos` |
| 气压卡 | `gui_create_cards()` | `gui_add_panel` + 两个标签：左 `P %s kPa`（`LV_ALIGN_LEFT_MID,6,0`）、右开机时长（`LV_ALIGN_RIGHT_MID,-6,0`） |
| 引导页 | `gui_create_boot_ui()` | 标题/副标题 + `lv_bar_create`（180x14，`LV_RADIUS_CIRCLE` 胶囊）+ 百分比/阶段文案；`lv_screen_load()` 立即显示 |
| 整页组装 | `gui_create_main_ui()` | `lv_obj_create(NULL)` 建独立屏幕 `s_scr_main`（引导期间只创建、不加载 ⇒ 零渲染开销） |
| 引导页进度/切页 | `gui_boot_progress()` / `gui_boot_finish()` / `gui_boot_active()` | 变化节流 + `lvgl_port_lock(100)`；切页前 `gui_invalidate_caches()` + `lv_screen_load_anim(FADE_IN, 250ms)` |
| 节流键重置 | `gui_invalidate_caches()` | 清空全部 `s_cache_*`（含 `dial`/`hhmm`），保证切页后首帧整屏重画 |

统一风格：所有容器都走 `gui_add_panel()`（先 `lv_obj_remove_style_all` 再自绘背景/边框/圆角），避免 LVGL 默认主题在 240px 宽上留下多余内边距。

### 2.2 视觉映射规则（v2 ADI）

- **滚转 roll**：整个天地球绕视轴旋转 `φ = DIAL_ROLL_SIGN * roll`（`DIAL_ROLL_SIGN = -1`）；
  右倾(roll>0) → 地平线右端抬高、天空在左上；滚转指针跟天地一起转、顶部▼固定，两者夹角即坡度；角度行 `R` 同步。
- **俯仰 pitch**：地平线整体平移 `off_y = pitch * DIAL_PX_PER_DEG`（1px/°），**pitch>0（抬头）→ 地平线下移**；
  俯仰梯 ±10..±60 同步平移 —— 当 “±30” 梯线压在机翼符号上时就是 pitch=±30。
- **倾角大小**：`tilt = sqrt(roll² + pitch²)` → 机翼符号/滚转指针颜色 `<12°` 绿、`<28°` 黄、否则红；数据无效时灰（`C_DIM`）。
- **机翼符号**：固定水平、居中、不随姿态变化（标准 ADI 机翼造型；想换纯 W 造型见 `gui_adi_render()` 内的注释示例）。
- **刷新节流**：表盘按 0.5° 量化（`dial_roll20/dial_pitch20/dial_valid`），角度细抖不重绘；
  重绘时只 `lv_obj_invalidate(s_dial_canvas)` 一张脏矩形（≈45KB 刷屏量），俯仰梯数字用 `lv_obj_set_pos` 跟随。

### 2.3 ADI 表盘实现（v2）与角度约定

- **缓冲**：`gui_dial_alloc()` → `heap_caps_malloc(150*150*2 = 45000, MALLOC_CAP_SPIRAM)`；失败退化内部堆并
  `ESP_LOGW`，再失败只留外框（表盘停用，其它面板不受影响）。实机日志：`I (1101) GUI: ADI 画布 150x150 RGB565 = 45000 B`。
- **几何**：画布坐标 (0,0) 在左上，中心 `cx = cy = 74.5`；球面“上”方向 `up = (sinφ, -cosφ)`、
  “右”方向 `right = (cosφ, sinφ)`。天地按逐行 `s(x) = (x-cx)·sinφ − (y-cy-off_y)·cosφ` 的符号切两段
  （每行最多 2 个 span，整帧 ~24k 像素的内存写，CPU 侧亚毫秒级）；圆角遮罩 `gui_dmask_row()` 给出每行可用
  x 范围，角上像素补外框底色，避免残留上一帧。刻度环 0° 自定在 12 点钟（`dx=sin a, dy=-cos a`）。
- **方向自查（`DIAL_ROLL_SIGN = -1` 的由来）**：本项目 `main.c` 用 `roll = atan2(ay, az)`、
  `pitch = atan2(-ax, √(ay²+az²))` ⇒ **右倾 roll>0、抬头 pitch>0**。右倾 90° → `up = (-1,0)` ⇒ 天在左、地在右（正确）；
  抬头 +30° → 地平线位于中心下方 30px，且 “+30” 梯线正好压在机翼符号上（正确）。
  实机目视若左右相反，**只改 `DIAL_ROLL_SIGN` 一个符号**（俯仰同理改 `off_y` 的符号）。
- **⚠ 角度约定更正（v1 文档写错）**：LVGL 的角度 **0° = 3 点钟方向、顺时针为正**（`lv_arc` / `lv_scale` /
  `lv_arc_set_bg_angles` 同一套）。所以 v1 里“`bg_angles(45,315)` 的缺口朝上”是错的，该缺口实际在 **3 点钟**；
  v2 已不用 `lv_arc`，改为 canvas 自绘整圈刻度环。
- **离线验证工具**：`%TEMP%\adi_check.c`（gcc 编译后以 ASCII 打印天地/地平线/俯仰梯/指针），改方向或比例前先跑它，
  可避免反复烧录。

### 2.4 文字配色表（v2，2026-09-18 定案）

| 元素 | 颜色 | 值 | 说明 |
|---|---|---|---|
| 状态栏 `WIFI n dBm` | `C_OK` / `C_DIM` | #2ECC71 / #7D8590 | 已连=绿、未连=灰（`gui_update_status()` 运行时覆盖） |
| 状态栏 `IMU nHz HH:MM` | `C_DIM` | #7D8590 | 参考信息，弱化；`HH:MM` = 阿里 NTP 北京时间（未同步时显示 `--:--`） |
| 卡片标题 `TEMP` / `HUM` | `C_SENSOR_GREEN` | **#00FF00** | 亮绿（用户指定），与数值同色 |
| 卡片数值 `31.7C` / `65.9%` / `P 98.4 kPa` | `C_SENSOR_GREEN` | **#00FF00** | 亮绿（用户指定）；气压整行（含 `P`/`kPa`）同色；不随数值大小/阈值变色 |
| 气压卡右侧开机时长 `03:12` | `C_SENSOR_GREEN` | **#00FF00** | 与气压同一张卡、同色同字体（第十轮从状态栏搬入；`MM:SS`，分钟不回绕） |
| 角度行 `R` / `P` / `Y` | `C_TEXT` | #E6EDF3 | 近白；三列同色同格式（第八轮统一，`Y` 不再单独弱化） |
| 角度行 `Y` 占位/格式 | `C_TEXT` | #E6EDF3 | 初始文本 `Y +000.0`、`gui_fmt_tenths(..., true)` 与 R/P 一致；曾因“yaw 会漂移”用 `C_DIM`，已按要求统一 |
| 陀螺三轴行 | `C_DIM` | #7D8590 | |
| 俯仰梯数字 | `C_TEXT` | #E6EDF3 | 用 `gui_add_label()` 建的普通标签（位置随帧 `lv_obj_set_pos`） |
| 表盘天/地/地平线/刻度/机翼 | `C_SKY`/`C_GND`/`C_HORIZON`/`C_TICK`/`C_LADDER` | — | 全在 `gui_adi_render()` 里自绘，与 LVGL 标签配色无关 |
| 机翼符号 / 滚转指针 | 随 `tilt` 变色 | 绿→黄→红 | 阈值 12°/28°，数据无效 → `C_DIM` |

**实现要点**：`gui_add_label(parent, text, font, color)` 的 `color` 参数**必须**用于
`lv_obj_set_style_text_color()`。该方法曾把颜色写死为 `LABEL_COLOR_GREEN (#00FF00)`，调用方传的颜色被静默忽略，
导致卡片/角度/陀螺/梯线数字全部变成刺眼纯绿（未使用的**形参**编译器不报警，见 `agents.md` 核心规则 10）。
亮绿 `#00FF00` 现已按用户口味以具名宏 `C_SENSOR_GREEN` 保留，**只作用于温度 / 湿度 / 气压三张卡片**（5 个标签：
`TEMP`、温度值、`HUM`、湿度值、气压整行）；其余标签仍走 `C_TEXT` / `C_DIM` / `C_OK`，改配色只改各自调用点。
**角度行三列（`R` / `P` / `Y`）颜色与数值格式完全统一**（`C_TEXT` + `+000.0`，第八轮），不要再把 `Y` 单独改成灰色。

### 2.5 开机引导页（第十轮）

**结构**：`gui_init()` 内先建引导页并 `lv_screen_load()`，再建主页面 `s_scr_main`（**只创建不加载**）。
LVGL 只渲染活动屏幕：`invalidate_area_core()`（`lv_obj_pos.c`）对非活动/非顶层屏幕直接返回，
所以引导期间主页面的 20Hz 数据写入（标签文本/表盘脏矩形）**不产生任何渲染开销**；
`gui_update_attitude()` 另外用 `dial_dirty = !s_boot_active && …` 跳过 150×150 画布的软件光栅。

**进度模型（两半各占 50%）**——两个耗时环节并行推进，`boot_report(part, pct, msg)` 上报各自那半边的 0..100：

| 环节 | 上报点（`main/main.c`） | 进度 |
| --- | --- | --- |
| IMU 半边（`sensor_display_task`） | I2C 总线 init 前后 → BMP280 → **AHT20（复位 + 状态确认 + 首采，第十一轮）** → LSM6DS3 → 预热+零偏校准（每 5 个样本一次） | 10 → 20 → 30 → 40 → 55 →(95) → 100 |
| WiFi+授时半边（`wifi_task`） | `wifi_init` → 连接中（100ms 轮询，40→70 匀速爬）→ 拿到 IP → SNTP 同步 | 10 → 40..70 → 85 → 100 |

AHT20 那一档（30% → 40%）从“一条软复位(~20ms，文案一帧都画不出来)”变成完整三步（见 §3.5），
实测停留 **约 120ms**（`1253ms BMP280 找到` → `1373ms AHT20 就绪` → `1413ms LSM6DS3 就绪`）⇒ `AHT20 INIT` 文案可见。

文案（全 ASCII）：`I2C BUS INIT` / `BMP280 INIT` / `AHT20 INIT` / `IMU INIT` / `IMU CALIBRATING` / `IMU READY`
（或 `IMU MISSING`）、`WIFI INIT` / `WIFI CONNECTING` / `SYNCING TIME` / `TIME SYNCED`（或 `TIME SYNC FAILED` / `WIFI TIMEOUT`）、`READY`。

**app_main 兼任看门狗**（不新增任务，每 100ms 一拍）：
1. **动画下限 floor**：每拍 +3%（≈3.2s 从 0 走到 97%）——IMU 端 0.7s 就能报满 50%，没有下限会看到进度条突然跳一半；
2. **完成判定**：`s_boot_done[IMU] && s_boot_done[WIFI] && 已显示 ≥ APP_BOOT_MIN_MS(2000ms)`；
3. **兜底超时**：`APP_BOOT_MAX_MS = 16000ms`（WiFi 连接 10s + NTP 5s + 余量）→ 打印 W 级日志后照样进主界面，
   此时未授到时右上角显示 `--:--`；
4. 完成后 `gui_boot_progress(100, "READY")` → 停 250ms → `gui_boot_finish()` 淡入主界面 → `vTaskDelete(NULL)`。

**切页**：`gui_boot_finish()` 在 `lvgl_port_lock(1000)` 内先 `gui_invalidate_caches()`（清全部节流键，
含 `s_cache_dial_*` / `s_cache_hhmm`，保证首帧按当前真实值整屏重画），再
`lv_screen_load_anim(s_scr_main, LV_SCREEN_LOAD_ANIM_FADE_IN, 250, 0, false)` + `lv_obj_invalidate(s_scr_main)`；
`auto_del = false`（引导页对象留在内存，几 KB，不做延时删除）。

**回退开关**：`APP_BOOT_SCREEN 0` → `boot_report()` 编译成空操作、app_main 走 `#else` 分支直接调
`gui_boot_finish()`（约 250ms 淡入，无引导逻辑）。实机验证过该路径（日志无 `引导完成*`，只有一次 `引导页结束`）。

## 3. 数据源

| 数据 | 来源 | 速率 | 接口 |
| --- | --- | --- | --- |
| 姿态（roll/pitch/yaw） | LSM6DS3（SPI2，CS=GPIO7，与屏幕共总线） | 20Hz | `lsm6ds3_read_all()` 一次事务读 14B → 互补滤波 |
| 角速度 | 同上 | 20Hz | 同一帧里的 gyro raw × 8.75 mdps/LSB |
| 温度/湿度 | AHT20（I2C0，SDA=9/SCL=3 @100kHz，地址 0x38） | **0.2Hz（5s）** | `aht20_start_measurement()` + `aht20_poll_measurement()` 异步状态机（触发后约 100ms 由主循环每拍轮询，不阻塞） |
| 气压 | BMP280（同一 I2C 总线，地址 0x77） | **0.2Hz（5s）** | `bmp280_force_measurement()`（FORCED 单次）→ `bmp280_is_measuring()` 轮询 → `bmp280_read_float()` → Pa/1000 = kPa |
| RSSI / 联网状态 | WiFi STA | 1Hz | `wifi_get_rssi()` / `wifi_is_connected()` |
| 北京时间 | 阿里 NTP（`esp_netif_sntp` / lwIP SNTP，`main/time_sync.c`） | 开机一次 + 每 1h 自动重同步 | `time_sync_get_hhmm(&h, &m)`；未同步返回 false → 状态栏显示 `--:--` |

**第九轮（2026-09-18）采样率与低功耗阶段 1**：环境量从 1Hz 降到 **5s（0.2Hz）** —— 温湿度/气压的时间常数是分钟级，
1Hz 没有信息量，只会让 AHT20 长期处于 ~10% 的测量占空比并带来轻微自热（AHT20 命令集只有
`0xBA` 软复位 / `0xBE` 初始化校准 / `0xAC` 触发测量 / 读状态，**没有休眠或低功耗模式**，
“省电”只能靠少触发 + 不占用 CPU 干等）。AHT20 改为“触发/轮询”两段式非阻塞；BMP280 改 FORCED 单次转换，
不再 250ms 连续自转。1s 的日志/状态栏只用缓存值，不访问 I2C（日志频率不变）。

### 3.1 LSM6DS3 采样（v1：轮询）

- `lsm6ds3_init_and_check()`：先做 Mode0/Mode3 的 WHO_AM_I 诊断读取，再 `lsm6ds3_init(LCD_HOST, GPIO7)` +
  `lsm6ds3_configure()`（±2g / ±245dps @104Hz）。任一步失败 → `s_lsm6ds3 = NULL`，界面显示 `--`，其余功能继续。
- **⚠ 第十轮实测：上电初期 WHO_AM_I 偶发读到 `0x40`**（`ret=0` 但数据错）：两组样本分别 2/7 与 2/6 失败，
  **关掉引导页（`APP_BOOT_SCREEN 0`）同样复现 ⇒ 与本轮改动无关**，属模块 + 杜邦线首帧采样不稳
  （失败时 Mode0/Mode3/正式读三者常同时为 `0x40`）。
  `lsm6ds3_configure()` **内部还会再读一次 WHO_AM_I** ⇒ “读取 + 配置”必须放进**同一个重试循环**，
  只重试“读”没用（实测 configure 仍报 `ESP_ERR_NOT_FOUND`）。现为 `LSM6DS3_WHO_RETRY = 3`、每次隔 50ms：
  实测 8/8 次启动全部就绪（其中 6 次靠第 1 次重试恢复）。
- 灵敏度常量与默认量程绑定：加速度 `0.061 mg/LSB`、陀螺 `8.75 mdps/LSB`（改量程必须同步改这两个常量，
  或改用 `lsm6ds3_read_accel()` / `lsm6ds3_read_gyro()`）。
- 姿态解算（`sensor_display_task` 内，dt = 0.05s）：
  - `roll_acc = atan2(ay, az)`，`pitch_acc = atan2(-ax, sqrt(ay²+az²))`
  - 互补滤波 α=0.98：`roll = 0.98*(roll + gx*dt) + 0.02*roll_acc`（pitch 同理）
  - `yaw += gz*dt`（**无磁力计，会缓慢漂移，仅作参考**）

### 3.2 为什么不直接用硬件 FIFO（v1 结论）

驱动已支持 FIFO（`lsm6ds3_fifo_start()` + `lsm6ds3_fifo_read_frames()` + GPIO46 INT1 水位中断，
代码在 `main.c` 的 `lsm6ds3_fifo()` 里，目前整段注释保留）：FIFO 能把采样时序交给传感器硬件、
在共享 SPI 总线上减少事务次数，但代价是解帧/溢出恢复/与 LCD flush 争总线的复杂度。
v1 先确保 GUI 与显示链路稳定，FIFO 作为 v2 的可选升级（见第 6 节）。

### 3.3 AHT20 异步读取 + BMP280 FORCED（第九轮）

- **AHT20 两段式**（都在 `main/main.c`）：`aht20_start_measurement()` 只发 `0xAC 0x33 0x00` 并记下
  `s_aht20_trig_tick`；之后主循环每拍调 `aht20_poll_measurement()`：
  1. 距触发不足 `AHT20_MEASURE_MIN_TICKS`（80ms）→ 直接返回 `ESP_ERR_NOT_FINISHED`，本拍不碰 I2C；
  2. 读 1 字节状态，`bit3`（完成）为 0 或 `bit7`（busy）为 1 → 下一拍再试；
  3. 完成才读 7 字节（状态 + 6 字节）解码温度/湿度；
  4. 超过 `AHT20_MEASURE_TIMEOUT_TICKS`（200ms）→ 放弃并只报一次 W 级日志（避免死等）。
  调用方对 `ESP_ERR_NOT_FINISHED` **静默跳过**：那是“还没好”不是错误，打日志会每拍刷屏。
- **AHT20 没有低功耗模式**：命令集只有 `0xBA`（软复位）/ `0xBE`（初始化校准）/ `0xAC`（触发测量）/ 读状态。
  所以“低功耗”= 降低触发频率（1Hz → 5s，测量占空比 ~10% → ~2%）+ 不用 CPU 干等 100ms。
- **BMP280 FORCED**：`params.mode = BMP280_MODE_FORCED`（`params.standby = BMP280_STANDBY_1000` 只在改回
  NORMAL 时才起作用）。读取流程：`bmp280_force_measurement()` → 等 20ms → `bmp280_is_measuring()` 每 10ms
  轮询（最多 3 次兜底）→ `bmp280_read_float()`。`bmp280_read_float()` 不检查 mode：FORCED 转换完芯片自动回
  SLEEP 并保留数据寄存器，休眠态读仍然有效；×4 过采样时转换约 21ms。
- **触发与读数分离**：5s 边界只做“触发 AHT20 + 读气压 + 刷卡片”，AHT20 的结果在约 100ms 后由轮询读到并
  立即刷卡片；`env_temp_valid` 记录是否成功读到过值（首帧失败时卡片显示 `--` 而不是 0.0）。

### 3.4 阿里 NTP 授时（第十轮，`main/time_sync.c` / `time_sync.h`）

- **用的组件**：ESP-IDF 内置 `esp_netif_sntp`（对 lwIP SNTP 的封装）+ `esp_netif`（已在
  `main/CMakeLists.txt` 的 `PRIV_REQUIRES` 里），**不引入额外依赖**。lwIP 的 `sntp.c` 在
  `components/lwip/CMakeLists.txt` 里是无条件编译的（`apps/sntp/sntp.c`、`lwip/src/apps/sntp/sntp.c`），
  SNTP 菜单也没有“总开关”，只有 `CONFIG_LWIP_SNTP_MAX_SERVERS` 这类参数。
- **服务器**：`ntp.aliyun.com`（主）+ `ntp1.aliyun.com` + `cn.pool.ntp.org`（备），用
  `ESP_NETIF_SNTP_DEFAULT_CONFIG_MULTIPLE(3, ESP_SNTP_SERVER_LIST(...))`（宏内部 `num_of_servers = 3`，
  数组长度就是 `CONFIG_LWIP_SNTP_MAX_SERVERS`）。
- **Kconfig（必须同步改 `sdkconfig` 与 `sdkconfig.defaults`，两处一致）**：
  - `CONFIG_LWIP_SNTP_MAX_SERVERS=3`（默认 1；写 3 个服务器就必须抬到 3，否则数组越界编译报错）；
  - **删掉 `CONFIG_LWIP_SNTP_STARTUP_DELAY=y` 与 `CONFIG_LWIP_SNTP_MAXIMUM_STARTUP_DELAY=5000`**：
    前者是 RFC 4330 的“启动随机延迟”（首包要随机等 0~5s，会让引导页取时忽快忽慢），
    后者 `depends on LWIP_SNTP_STARTUP_DELAY`，关掉前者后该符号不再存在（`sdkconfig` 里必须删行，
    不是注释）。
- **时区**：`setenv("TZ", "CST-8", 1)` + `tzset()`（中国无夏令时，固定 UTC+8）。SNTP 只把 UTC 写进
  系统时钟，`localtime_r()` 再按 `TZ` 换算。
  **`time_sync_apply_tz()` 在 `app_main()` 最前面就会调一次**：数字复位（`rst:0x15 USB_UART_CHIP_RESET`）
  不清 RTC/系统时间，上电后 `time()` 可能立刻就是“上次同步过的时间”，若 TZ 没提前装上，开机最初几十毫秒
  的时间会按 UTC 显示（实测差 8 小时：`13:52` vs `21:52`）。
- **调用点（`wifi_task`，不放在 50ms 节拍里）**：拿到 IP 后 `time_sync_start()` → `time_sync_wait(5000)`
  （阻塞等待，内部封顶 10s）。失败只影响状态栏时间（`--:--`），不影响其它功能；**每 10s 补一次**最多 12 次
  （路由器比板子晚起来的情况），另有 lwIP 自身按 `CONFIG_LWIP_SNTP_UPDATE_DELAY=3600000`（1h）的自动重同步。
- **同步回调**：`esp_sntp_config_t.sync_cb = time_sync_notify_cb`（宏里的默认值是 NULL，初始化后再赋值），
  只置 `s_synced` + 打一条 `TIME: 时间同步成功: 2026-09-18 21:42:35 (CST-8)`（含 1h 重同步）。
- **有效性判定**：`time_sync_valid()` = 回调置位 **或** `time(NULL) >= 2025-01-01 UTC`（未同步时 RTC 在
  1970 年附近）。界面侧只用 `time_sync_get_hhmm(&h,&m)` 的返回值决定显示时间还是 `--:--`。
- **实测**（第十轮 `out_boot.txt`）：
  - **冷启动**（RTC 里没有有效时间）：`IP 192.168.1.4` → 20ms 后 `SNTP 已启动` → 100ms 后
    `时间同步成功: 2026-09-18 21:52:35 (CST-8)`，之后每秒日志 `time: 21:52` 与 PC 一致。
  - **软复位**（数字复位不清 RTC/系统时间）：`time_sync_valid()` 一开始就为真 ⇒ `time_sync_wait()` **立即返回
    ESP_OK**（引导页不白等 5s，`引导完成` 仍是 ~2.3s），界面显示的是 RTC 里上次同步的时间；
    真正的网络同步在后台完成 —— 实测某次第一个请求丢了，lwIP 15s 后自动重试才成
    （`I (17913) TIME: 时间同步成功: 2026-09-18 21:59:33 (CST-8)`），期间界面时间一直在跳秒、无可见异常。
    这也是“补授时”只在 `!time_sync_valid()` 时才发的原因（RTC 有效时不必抢带宽）。

### 3.5 AHT20 引导阶段完整初始化（第十一轮）

**背景**：第十轮及以前，引导页的 AHT20 环节只有一句 `aht20_write_raw({0xBA},1)` + `vTaskDelay(20ms)`，
返回值被丢弃 ⇒ ① 不知道芯片在不在；② 不知道校准完成没有；③ 首次测量要等主循环 5s 边界触发，
**进主界面后温湿度空到约 7.8s**（实测第十轮 `out_boot.txt`：2813/3843/4813/5813/6813ms 五条日志都是 `T: 0.0C, H: 0.0%`，
且 `grep AHT20` 在整份日志里 0 命中 —— 芯片在场与否完全不可知）。

**现在三步走**（`main/main.c` 的 `sensor_display_task` AHT20 段，30% `AHT20 INIT` 文案期间完成）：

| 步骤 | 代码 | 说明 |
| --- | --- | --- |
| ① 软复位 | `aht20_write_raw({0xBA},1)` → **检查返回值** → `vTaskDelay(20ms)` | 失败打 W（`AHT20 软复位失败: …`），不再吞错 |
| ② 状态确认 | `aht20_wait_ready(&status)`：读 `0x71`，每轮 3 次 ×10ms，两轮之间补发 `0xBE 0x08 0x00` 再等 20ms | 判据 `bit3(CAL)=1 且 bit7(busy)=0`；就绪 ⇒ `s_aht20_present = true`；未就绪 ⇒ W 日志带 status 字节，卡片显示 `--` |
| ③ 首采一次 | `aht20_first_read(&t,&h)`：触发 `0xAC 0x33 0x00` → 每 10ms 轮询，上限同 `AHT20_MEASURE_TIMEOUT_TICKS`(200ms) | 成功 ⇒ `boot_env_ok=true` + 立即 `env_publish()`（**切页第一帧就有数**）；失败 ⇒ W 日志，交给主循环 5s 重试 |

- **引导阶段调 `env_publish()` 是安全的**：`gui_init()`（`app_main` 内、任务创建之前）已建好主页面全部对象，
  `gui_update_env()` 有 NULL 检查 + LVGL 锁；且 `gui_invalidate_caches()` **不清**环境量缓存键 ⇒
  引导期写入的温湿度在切页后原样显示。
- **主循环变量改用首采结果初始化**：`temperature = boot_env_temp`、`humidity = boot_env_hum`、
  `env_temp_valid = boot_env_ok`。
- **主循环 5s 触发分支**：`s_aht20_present == false`（开机就没应答）时触发失败降为 `ESP_LOGD`，
  避免坏硬件每 5s 刷一条 W；`true` 时保持 W 级。
- **实测（第十一轮 `out_boot.txt`）**：`1253ms BMP280 找到` → **`1373ms AHT20 就绪 (status=0x18): 首次读数 31.1C / 68.3%`**
  → `1413ms LSM6DS3 就绪` → `3553ms 引导完成: 2350 ms`；20 条 1Hz 日志 **T/H 非 0 = 20/20**（第十轮仅 5/20）；
  0 条 E 级、无重启。引导时长 2290ms → 2350ms（**+60ms**）。
- **气压仍是老路径**：BMP280 首值仍由主循环 5s 边界给出（实测 `7873ms P: 98.6 kPa`），进主界面后约 4.3s
  显示 `P ---.- kPa`；要一起消掉需把 `bmp280_force_measurement()`（+20ms 轮询）也搬到引导阶段（本轮未做）。

## 4. 任务 / 缓冲 / 刷新策略

### 4.1 任务与优先级（当前 `main.c`）

| 任务 | 栈 | 优先级 | 核 | 职责 |
| --- | --- | --- | --- | --- |
| `wifi_task` | 4096 | 4 | PRO | 连接（100ms 轮询同时上报引导进度）+ 阿里 NTP 授时 + 保活/补授时（事件驱动重连在 `wifi.c`） |
| LVGL port task | 7168（`ESP_LVGL_PORT_INIT_CONFIG()`） | 4 | 不绑定 | `lv_timer_handler` + flush |
| `sensor_display_task` | 8192 | 3 | APP | I2C 传感器 + IMU 采样 + 姿态解算 + `gui_update_*` |
| `usb_serial_jtag_task` | 4096 | 2 | APP | 串口回显 |
| `app_main`（系统主任务） | — | 1 | PRO | 建完任务后**不再退出**：兼任引导页看门狗（100ms 一拍：floor + 完成判定 + 16s 兜底），`gui_boot_finish()` 后 `vTaskDelete(NULL)`（第十轮）。`APP_BOOT_SCREEN 0` 时直接 `vTaskDelete(NULL)` |

> 第十轮**没有新增任务**：引导进度由已有任务上报，看门狗借用 `app_main`（它原来创建完任务就 `vTaskDelete(NULL)`）。

### 4.2 绘制缓冲

- `buffer_size = LCD_H_RES * LCD_DRAW_BUFF_LINES = 240 × 40 = 9600 px`（RGB565 = 19.2KB），`double_buffer = true`
  → 共 38.4KB，`buff_dma = true`。
- **必须与 `lcd.c` 的 SPI `max_transfer_sz` 一致**（同一分块大小），改一处就要改另一处，否则出现撕裂/花屏。
- `swap_bytes = true` 配合 ILI9341 的 RGB565 字节序；`rotation` 直接取 `lcd.h` 的 `LCD_SWAP_XY/MIRROR_X/MIRROR_Y`。

### 4.3 刷新策略（关键：把刷新量压到最小）

1. **变化节流（gui.c 内）**：每个字段缓存上一次的 0.1 精度定点值（`s_cache_*`），值没变就直接 `return`，
   连 `lvgl_port_lock` 都不取。20Hz 姿态数据中大部分帧因此零成本。
2. **局部失效**：只调 `lv_label_set_text*` / `lv_obj_set_pos`，表盘则 `gui_adi_render()` + 单张
   `lv_obj_invalidate(s_dial_canvas)`，不删建对象、
   不用 `lv_obj_invalidate(root)`，让 LVGL 只重绘脏矩形。
3. **频率分层**：姿态/角速度 20Hz；状态栏/串口日志 1Hz；**温湿压 0.2Hz（5s，第九轮）**。
   状态栏时间节流键用“分钟”（`s_cache_hhmm = hour*60+min`，`-1` = 未同步）；
   气压卡里的开机时长节流键必须含“秒”（`s_cache_uptime_s`），否则 MM:SS 的秒在整一分钟内不会刷新。
4. **锁**：所有 LVGL 访问都在 `lvgl_port_lock(timeout)` 内，超时（100ms）则丢弃本帧并 `ESP_LOGW`，
   绝不阻塞传感器任务去等锁；`gui_init()` 内组页面用 1000ms 超时。
5. **互斥**：`sensor_display_task` 不直接调用任何 LVGL API，只经 `gui_*`，避免锁层级问题。
6. **共享 SPI 总线**：IMU 读取会把 LCD flush 挤后（反之亦然），SPI 驱动内部按设备排队，因此
   不需要额外互斥；但 FIFO 大批量读取会明显拉长 flush 间隔（v2 需限制 burst）。
7. **引导页期间零渲染（第十轮）**：主页面不是活动屏幕 ⇒ `invalidate_area_core()` 直接返回
   （`managed_components/lvgl__lvgl/src/core/lv_obj_pos.c`），标签文本更新不进渲染队列；
   表盘另外用 `dial_dirty = !s_boot_active && …` 跳过 150×150 画布的软件光栅。
   切页时 `gui_invalidate_caches()` 清掉全部节流键 ⇒ 主页面第一帧按当前真实值整屏重画一次。

## 5. 与既有代码的边界

| 关注点 | 约定 |
| --- | --- |
| 显示所有权 | `lcd_init()`（lcd.c）只建总线/panel；LVGL 由 `gui_init()` 接管。`lcd_test_*` 只能在之前调用 |
| 开关 | `APP_RUN_IMU_GUI`（GUI 主线）、`APP_LCD_SELF_TEST`、`APP_RUN_LVGL_BENCHMARK`、`APP_BOOT_SCREEN`（引导页，第十轮）。前两者与 GUI 互斥 |
| benchmark 代码 | `#if APP_RUN_LVGL_BENCHMARK` 整段保留（含 `lv_demo_benchmark_end_cb`），需要跑性能基线时把开关置 1、GUI 置 0 |
| 文件组织 | GUI 全部在 `main/gui.c` / `main/gui.h`；`main.c` 只负责初始化顺序、传感器读取与姿态解算 |
| CMake | `main/CMakeLists.txt` 的 `SRCS` 已含 `gui.c`；组件用 `lvgl` + `esp_lvgl_port`（`PRIV_REQUIRES` 已具备） |
| 字体 | 只用 `lv_font_montserrat_14/20`（sdkconfig 里已开 14/20/24/26） |
| 浮点打印 | LVGL 的 `LV_USE_BUILTIN_SPRINTF` 不支持 `%f`；`gui.c` 一律用 `snprintf` + 定点整数（`gui_fmt_tenths`） |

## 6. 后续优化路线（按优先级）

1. **v2 ADI 收尾验证**：目视确认滚转/俯仰方向（若左右相反改 `DIAL_ROLL_SIGN`）、机翼符号颜色阈值、
   配色/梯线/刻度观感、无撕裂。表盘整盘重绘 = 45KB/帧，若帧率偏低有两条退路：画布缩到内接 φ132，
   或把姿态刷新降到 12~15Hz（**sdkconfig 性能项本轮未动，按用户要求推迟**）。
2. **FIFO + INT1（v2）**：把采样搬到 `lsm6ds3_fifo()`（GPIO46 高电平中断 + `vTaskNotifyGiveFromISR`），
   任务里 `lsm6ds3_fifo_read_frames()` 每次限 10 帧，做溢出恢复；`gui_update_*` 只喂最新一帧。
3. **姿态算法**：互补滤波 → Madgwick/Mahony（同样只用 accel+gyro），或加静态零偏校准
   （上电静止 1s 求 gyro 平均零偏）。
4. **中文界面**：用 `lv_font_conv` 生成子集字库（只需界面用到的几十个字）→ `LV_FONT_CUSTOM_DECLARE`
   或 `LV_FONT_MONTSERRAT` 之外的 `lv_font_source_han_sans_*`；注意字库体积与 PSRAM 预算。
5. ~~**AHT20 异步化**~~ **已完成（第九轮）**：`aht20_start_measurement()` / `aht20_poll_measurement()` 状态位轮询 +
   5s 采样率（详见 §3.3）。下一步低功耗：**Wi-Fi PS + DFS**——`sdkconfig.defaults` 开 `CONFIG_PM_ENABLE`、
   `app_main` 调 `esp_pm_configure(light_sleep_enable=false)`、`wifi.c` 调 `esp_wifi_set_ps(WIFI_PS_MIN_MODEM)`；
   **不做 light sleep**（会断 USB-Serial-JTAG，PC 端报设备断开且可能不重枚举）。
   更低优先级：IMU ODR 降频、CPU 160MHz、背光 PWM（需硬件改动，`LCD_PIN_BL=-1`，背光 40~80mA 是整机最大头）。
6. **显示性能**：`LV_DRAW_SW_ASM`/`LV_USE_DRAW_SW_COMPLEX_GRADIENTS` 已关；如需更高帧率可
   尝试 `LV_USE_PPA`（**S3 不支持 PPA**，已在 sdkconfig 确认是死配置）或开 `direct_mode`。
7. **多页面**：目前两屏（引导页 → 主页面，第十轮）。若再加页面，用 `lv_tileview`/`lv_tabview`（sdkconfig 已启用）+
   `lvgl_port_lock` 内切页，并把每页的更新函数拆开，避免隐藏页仍在刷数据（隐藏页本来就零渲染，但标签写操作仍有成本）。

## 7. 已知限制（务必知情）

- **yaw 会漂移**：只有 6 轴数据，任何长时间积分都会偏；不要把它当罗盘用。
- **无触摸输入**：本板无触摸屏控制器，界面只读（接编码器/按键需另加驱动）。
- **无中文字库**：界面文案必须是 ASCII（第 6.4 条是改造方案）。
- **环境量 5s 一采（第九轮）**：温湿度/气压最多滞后 5s（AHT20 触发后约 100ms 出值，气压当拍出值）；
  屏上是“最近一次成功采样”的缓存值，AHT20 读失败时保留旧值（首次失败显示 `--`）。
  **首次出值时刻（第十一轮更新）**：温湿度 ⇒ 引导阶段首采就拿到（实用化约 1.4s）；气压 ⇒ 主循环第一个 5s 边界
  （实测约 7.9s，即进主界面后约 4.3s 显示 `P ---.- kPa`，要消掉需把气压首读也搬进引导阶段）。
- **BMP280 FORCED 的取舍**：不读不转换 ⇒ 更省电，但温漂补偿不如连续模式（实测 31.1C / 98.5kPa 与 NORMAL 无可见差异）。
  若要回到连续模式：`params.mode = BMP280_MODE_NORMAL` + `BMP280_STANDBY_1000`（此时 standby 才起作用），
  读取处去掉 `bmp280_force_measurement()` 即可。
- **共享 SPI 总线**：IMU 读取与 LCD flush 串行化；未来若提高 IMU 到 FIFO 高频读取，需要控制 burst 大小。
- **BMP280 缺失时**：气压卡显示上一帧数值（首次则 `--.- kPa`），不影响其它区域。
- **开机引导页最长 16s（第十轮）**：WiFi 连不上 / 无外网时（连接 10s 超时 + 授时 5s 超时）会兜底进主界面，
  此时状态栏时间是 `--:--`；之后若连上，`wifi_task` 每 10s 补一次授时（最多 12 次）把时间补上。
- **时间来源与精度**：SNTP（`smooth_sync = false`，一次跳变对齐）误差通常在几十毫秒级，界面只显示到分钟。
  **无 RTC 电池**：完全断电后时间丢失（显示 `--:--`）；软复位不清 RTC/系统时间，会沿用上次同步过的时间。
- **`APP_BOOT_SCREEN 0` 回退**：仍会创建引导页对象，只是立刻淡入主页面（约 250ms）；要彻底去掉引导页需删
  `gui_create_boot_ui()` 的调用与 `gui_boot_*` 相关代码。
- **LSM6DS3 首帧偶发 `0x40`**（见 §3.1）：已用 3 次重试覆盖；若换成 0xFF（完全读不到）说明是接线/供电问题，
  重试也救不回来，界面会以“无 IMU”降级（角度/表盘显示 `--`）。

## 8. 本次改动清单（2026-09-18）

| 文件 | 变更 |
| --- | --- |
| `main/gui.h` | 新增：GUI 类型（`gui_attitude_t` / `gui_gyro_t` / `gui_env_t` / `gui_status_t`）与更新接口 |
| `main/gui.c` | 新增：LVGL port 初始化 + 表盘/角度行/卡片/状态栏 + 4 个线程安全更新函数（含变化节流） |
| `main/main.c` | 开关改 `APP_LCD_SELF_TEST 0`、`APP_RUN_LVGL_BENCHMARK 0`、新增 `APP_RUN_IMU_GUI 1`；新增 `lsm6ds3_init_and_check()`；`sensor_display_task` 改为 50ms 节拍（IMU 20Hz + 姿态解算 + 每秒环境量）；`app_main` 调 `gui_init()` |
| `main/CMakeLists.txt` | `SRCS` 增加 `gui.c` |
| `AGENT/gui_plan.md` | 新增：本规划文档 |

### 8.1 v2 改动清单（2026-09-18，真 ADI 表盘）

| 文件 | 变更 |
| --- | --- |
| `main/gui.c` | 表盘重写为 ADI：新增 `gui_dial_alloc` / `gui_dput` / `gui_dspan` / `gui_dmask_row` / `gui_dline` / `gui_adi_render` / `gui_dial_place_labels`；删掉 `lv_arc` 外圈 + 两条 `lv_line` 准线 + 倾角气泡；`gui_create_dial()` 改为 外框 + `lv_canvas` + 6 个梯线数字；`gui_update_attitude()` 表盘分支改 0.5° 量化 + 单脏矩形；新增 `DIAL_*` / `C_SKY` / `C_GND` / `C_HORIZON` / `C_TICK` / `C_LADDER` 常量（534 → 833 行） |
| `main/gui.h` | **未改**（接口不变） |
| `sdkconfig` / `sdkconfig.defaults` | **未改**（本轮不碰性能项） |
| `main/main.c` | **未改** |

### 8.2 第九轮改动清单（2026-09-18，采样间隔 + 低功耗阶段 1）

| 文件 | 变更 |
| --- | --- |
| `main/main.c` | ① AHT20 异步化：删 `aht20_read_temperature_humidity()`（内部 `vTaskDelay(100ms)`），新增 `aht20_start_measurement()` / `aht20_poll_measurement()` + `AHT20_MEASURE_MIN_TICKS`(80ms) / `AHT20_MEASURE_TIMEOUT_TICKS`(200ms) + `s_aht20_measuring` / `s_aht20_trig_tick`；② 新增 `env_publish()`（统一填 `gui_env_t`）与 `env_temp_valid` 缓存有效性；③ BMP280 改 `params.mode = BMP280_MODE_FORCED` + `params.standby = BMP280_STANDBY_1000`，读取改 `bmp280_force_measurement()` + 20ms 等待 + `bmp280_is_measuring()` 轮询（最多 3 次）；④ 主循环拆 `tick % 100`（5s：触发 AHT20 + 读气压 + 刷环境卡）与 `tick % 20`（1s：采样率统计 + 状态栏 + 日志，全用缓存值），每拍再顺带轮询 AHT20 |
| `main/gui.c` / `main/gui.h` | **未改**（`gui_update_env()` 的调用频率由 1Hz 改 5s，接口不变） |
| `sdkconfig` / `sdkconfig.defaults` | **未改**（Wi-Fi PS / DFS / CPU 降频属阶段 2~3，待用户确认） |
| `AGENT/gui_plan.md` / `AGENT/agents.md` / `AGENT/progress.md` | 同步采样率、异步化与 FORCED 结论 |

### 8.3 第十轮改动清单（2026-09-18，开机引导页 + NTP 时间 + 开机时长搬家）

| 文件 | 变更 |
| --- | --- |
| `main/time_sync.c` / `.h`（**新增**） | `time_sync_apply_tz()` / `time_sync_start()` / `time_sync_wait()` / `time_sync_valid()` / `time_sync_get_hhmm()`；`esp_netif_sntp` 挂 3 个服务器（阿里优先）+ `sync_cb` 标记同步；`TAG = "TIME"` |
| `main/gui.c` | ① 双屏：新增 `s_scr_boot` / `s_scr_main` / `s_bar_boot` / `s_lbl_boot_pct` / `s_lbl_boot_msg` / `s_boot_active`，`gui_create_ui()` 拆成 `gui_create_boot_ui()` + `gui_create_main_ui()`；② 新增 `gui_boot_progress()` / `gui_boot_finish()` / `gui_boot_active()` / `gui_invalidate_caches()`；③ `gui_update_attitude()` 的 `dial_dirty` 加 `!s_boot_active`；④ 状态栏右标签改 `IMU %dHz HH:MM`（新 `s_cache_hhmm` 节流键，未同步 `--:--`）；⑤ 气压卡内新增 `s_lbl_uptime`（`LV_ALIGN_RIGHT_MID,-6,0`，`C_SENSOR_GREEN`） |
| `main/gui.h` | `gui_status_t` 加 `time_valid` / `hour` / `minute`；新增 3 个 `gui_boot_*` 接口声明 |
| `main/main.c` | ① 新增 `APP_BOOT_SCREEN` / `APP_BOOT_MIN_MS` / `APP_BOOT_MAX_MS` + `boot_part_t` + `boot_report()` / `boot_overall_pct()`；② `wifi_task`：100ms 轮询连接（进度 40→70）+ NTP 授时（85→100）+ 每 10s 补授时（≤12 次）；③ `sensor_display_task`：8 处进度上报（10/20/30/40/55/校准/100）；④ 1s 块填 `time_valid/hour/minute`，串口日志加 `time: HH:MM`；⑤ `app_main`：开头 `time_sync_apply_tz()`，任务创建后兼任引导看门狗；⑥ **额外修复**：`lsm6ds3_init_and_check()` 加 `LSM6DS3_WHO_RETRY(=3)` 重试（“读 WHO_AM_I + configure”同一循环） |
| `main/CMakeLists.txt` | `SRCS` 增加 `time_sync.c` |
| `sdkconfig` + `sdkconfig.defaults` | `CONFIG_LWIP_SNTP_MAX_SERVERS=3`；删 `CONFIG_LWIP_SNTP_STARTUP_DELAY`（及依赖它的 `CONFIG_LWIP_SNTP_MAXIMUM_STARTUP_DELAY`） |
| `AGENT/out_boot.txt`（实机证据，22s ×2 次） | 冷启动：`SNTP 已启动`(2.81s) → `时间同步成功: 2026-09-18 21:52:35 (CST-8)`(2.90s) → `引导完成: 2280 ms（IMU 100% / WiFi+授时 100%）`(3.48s)；软复位：`引导完成: 2290 ms`、后台重试在 17.9s 同步(21:59:33)。两次均 20 条 1Hz 日志、无 E 级、无重启 |
| `AGENT/out_boot_off.txt`（回退证据，8s） | `APP_BOOT_SCREEN 0`：无“引导完成”，仅一次“引导页结束”，主界面 + 授时正常 |

### 8.4 第十一轮改动清单（2026-09-18，AHT20 引导阶段完整初始化）

| 文件 | 变更 |
| --- | --- |
| `main/main.c` | ① 新增 `s_aht20_present` 标志；② 新增 `aht20_wait_ready()`（读 `0x71` 判 `bit3(CAL)=1 / bit7(busy)=0`，不合格时补发 `0xBE 0x08 0x00`）+ `AHT20_READY_RETRY=3`；③ 新增 `aht20_first_read()`（引导阶段阻塞首采，上限 200ms）；④ AHT20 初始化段改为“**复位(检查返回值) + 状态确认 + 首采 + 日志**”，首采结果经 `boot_env_temp` / `boot_env_hum` / `boot_env_ok` 传给主循环变量，并立即 `env_publish()` 一次；⑤ 主循环 5s 触发失败日志按 `s_aht20_present` 分流（false → `ESP_LOGD`，避免坏硬件刷屏） |
| `main/gui.c` / `main/gui.h` / `main/CMakeLists.txt` / `sdkconfig` / `sdkconfig.defaults` | **未改**（纯 `main.c` 改动，接口与配置不变） |
| `AGENT/gui_plan.md` | 新增 §3.5；更新 §2.5 进度表（AHT20 档停留 ≈120ms）与 §7（首次出值时刻） |
| `AGENT/out_boot.txt`（实机证据，22s） | `AHT20 就绪 (status=0x18): 首次读数 31.1C / 68.3%`(1373ms) → `引导完成: 2350 ms`(3553ms)；20 条 1Hz 日志 **T/H 非 0 = 20/20**；`P 98.6 kPa` 首次出现在 7873ms；0 条 E 级、无重启；bin `0x135060`（比第十轮 +0x3E0） |



