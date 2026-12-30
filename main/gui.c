#include "gui.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_timer.h" /* 【第四梯队 · R5-3】LVGL 锁等待计时 */
#include "ec11_indev.h" /* 常驻旋钮输入服务：无条件 include，GUI 侧出口 */
#include "gui_boot_ui.h"
#include "gui_draw.h"
#include "gui_theme.h"
#include "gui_widgets.h"
#if APP_EC11_TEST
#include "gui_ec11.h" /* ③ EC11 测试屏：仅测试固件编译 */
#endif
#include "gui_lora.h" /* ④ LoRa 信息屏：无条件 include，OFF 时为空 stub */
#include "lcd.h"
#include "lvgl.h"
#include "time_sync.h"

/* 引导页中文日志字体（18 号思源黑体子集 + FontAwesome 的 LV_SYMBOL_OK 对勾
   字形）：由 tools/make_boot_font.py 生成 → main/fonts/lv_font_boot_cjk_18.c，
   已加进 main/CMakeLists.txt 的 SRCS。工程只启用了 Montserrat（既没有汉字也
   没有 U+2705 ✅ emoji 字形），引导页的中文行和行尾 ✅ 都必须用这个字体。
   【UI 重构 v1.6】② 页的中文日期行也用它。 */
LV_FONT_DECLARE(lv_font_boot_cjk_18);

/* 【UI 重构 v1.6】② 页卡标题 + 读数单位的 26 号思源黑体**专用小字库**。
   用户反馈"卡标题太小…至少要和卡片内的数字字体统一一样大" ⇒ 标题与单位都
   放大到与 26 号七段数字视觉等大（数字墨迹高 27px，本字体墨迹 24px + 行高 32px）。
   🔴 **只含 5 个字形**（温度湿度℃%），用 make_boot_font.py 的 `--only-chars` 生成：
        --size 26 --only-chars "温度湿度℃%" --out main/fonts/lv_font_boot_cjk_26.c
      为什么必须专用：若沿用 18 号那套（含 1195 常用汉字 + 源码扫描 486 字），
      26 号产物 = **2662 KB**，与现有 18 号(1445 KB) 合计 4.1 MB **超 4MB app 分区**；
      而只带这 5 个字形时产物仅 **98 KB**（差 27 倍）。
      ⚠️ 这个字库**不服务引导页**，扩大字符集时不要顺手把 REQUIRED_CHARS 并进来。
   实测（解析产物 adv_w，非估算）：汉字/℃ = 26.00px、% = 23.75px、line_height = 32。 */
LV_FONT_DECLARE(lv_font_boot_cjk_26);

/* 【UI 重构】② 页桌面时钟用的液晶七段数码管字体（DSEG7 Classic Bold，
   SIL OFL 1.1）。由 lv_font_conv 从 DSEG7Classic-Bold.ttf 生成：
     **69 号 = 时间 HH:MM**（实测 digits 56.31px + 冒号 13.81px ⇒ "HH:MM" = 237px/整数布局）
    26 号 = 温湿度读数（"28.5" = 72.50px；不省小数时 4 字形 = 84.75px）
   🔴 生成命令 / 三个必需参数 / 换字号要同步改哪些地方 ⇒ `tools/字体构造手册.md` §8。

   【v1.8 · 64 → 69 号】用户要求"测试一下改为 69 号"。
     69 号是本屏（240px 宽）能容纳的**最大整数字号**：
       整数布局 HH:MM = 4×56 + 13 = 237px，余 3px（单边 1.5px）
       70 号 = 4×57 + 14 = 242px ⇒ 超宽 2.6px ❌ 会被裁
     🔴 换字号不是只改这一行：字库文件、本声明名、CMakeLists 路径、
        下面 5 个度量常量、line_height 推导出的对象高，必须同步改
        （完整清单见 `tools/字体构造手册.md` §8.3）。 */
LV_FONT_DECLARE(lv_font_dseg7_69);
LV_FONT_DECLARE(lv_font_dseg7_26);

static const char *TAG = "GUI";

/* ── 版面常量（竖屏 240x320，单位 px） ── */
/* 🔴 表盘的几何常量（DIAL_SIZE / DIAL_INSET / DIAL_PX / DIAL_RADIUS /
   DIAL_MASK_RADIUS / DIAL_PX_PER_DEG / DIAL_ROLL_SIGN / DIAL_TICK_* /
   DIAL_LADDER_* / DIAL_POINTER_* / DIAL_WING_*）已随自绘引擎搬到 gui_draw.h
   （2026-09-24 P2-1）—— 本文件通过 #include "gui_draw.h" 使用，不要在本地
   另立一份（改一处漏一处会导致外框与画布错位）。 */
/* ③ 页表盘纵向位置：(320 - 228) / 2 = 46 ⇒ 上下各余 46px，屏幕正中。
   ② 页已不放表盘，但其外框仍在 gui_create_dial() 里以 root 为父创建 ——
   首次切到 ③ 才迁走，故 ② 页的兜底位置沿用 DIAL_TOP（仅异常路径可达）。 */
#define ATTITUDE_DIAL_TOP 46 /* ③ 页表盘距屏幕顶部（铺满 + 垂直居中） */
#define DIAL_TOP 26          /* ② 页兜底位置（正常路径下 ② 页不持有表盘） */

/* ── 【UI 重构】② 页桌面时钟版面（240x320）──
   从上到下：中文日期行 → 七段 HH:MM 大字 → 卡标题行 → 温湿度双卡。
   全部只读、无触摸交互。
   【v1.6】用户反馈"卡标题太小…要求放大后放卡片外围" ⇒ 标题从卡内移到**卡片
   上方**、字号 18→26（与七段数字视觉等大，数字墨迹高 27px / 26 号中文墨迹 24px）。
   一行标题同时服务左右两卡（各自水平位置与所属卡左内边距对齐）。 */
#define CLOCK_DATE_Y 44      /* 中文日期行距屏幕顶部 */
#define CLOCK_TIME_Y 92      /* 七段 HH:MM 距屏幕顶部（64 号字基线区） */
#define CLOCK_CARD_Y 232     /* 温湿度双卡距屏幕顶部（卡高 52，底边 284） */
#define CLOCK_CARD_H 52      /* 卡片高 */
#define CLOCK_CARD_W 110     /* 卡片宽（左右各 6/124 起，中间留 8px） */
/* 【v1.6】标题行距屏幕顶部：卡顶边 232 − 标题行高 32 − 间距 2 = 198。
   验证：标题墨迹（box_h=24，居中于行高 32）占 y∈[202,226]，卡内读数顶边 254
   ⇒ 无重叠；上方七段时间大字底边 168 ⇒ 余 30px 空隙。 */
#define CLOCK_TITLE_Y 198
#define CLOCK_TITLE_H 32     /* 26 号中文 line_height */

/* ── 【v1.7】卡内垂直落位：读数居中 + 单位底边对齐读数 ──
   用户反馈（逐字）："卡片的高度和里面的读数不适配，留白太多了，符号的大小够大了，
   但是底部没有和读数对齐"。

   【v1.6 的问题，量化】卡高 52、边框 1px，读数原本 set_pos(x=8, y=22)：
       读数墨迹    卡内 y ∈ [22, 49)
       上方留白    22 − 1  = 21px
       下方留白    51 − 49 =  2px     ⇒ 上 21 : 下 2，严重偏心
   读数贴到了卡底，上方却空出 21px —— 标题移出卡外后卡内只剩读数，偏心更刺眼。

   【v1.7 改法①：读数垂直居中】
       卡内可用 1..51（50px），读数墨迹高 27px ⇒ 上下各留 11.5px，取整到 12：
       set_pos y = CLOCK_READ_Y = 12 ⇒ 墨迹 [12, 39)，上留 11 / 下留 12（1px 差）。

   【v1.7 改法②：单位底边与读数墨迹底边同线】
       26 号中文 line_height=32 / base_line=8；字形墨迹底边 = 对象底边 − 8 + ofs_y。
       要让墨迹底边 = 39（= 读数墨迹底边）：
         ℃ (ofs_y = −1，box_h 21) ⇒ 对象底边 = 39 + 8 − (−1) = 48 ⇒ BOTTOM_RIGHT y = 48 − 52 = **−4**
         %  (ofs_y =  0，box_h 20) ⇒ 对象底边 = 39 + 8 − 0    = 47 ⇒ BOTTOM_RIGHT y = 47 − 52 = **−5**
       ⚠️ 两字形的 ofs_y 不同，故 y 偏移**必须分别取 −4 / −5**；沿用同一个数字
          会让其中一个低 1px（这正是 v1.6 用同一个 −8 时 ℃/% 底边差 1px 的原因）。 */
#define CLOCK_READ_Y 12      /* 读数（26 号七段）set_pos y —— 卡内垂直居中 */
#define CLOCK_UNIT_DY_DEG -4 /* "℃" BOTTOM_RIGHT y 偏移（底边对齐读数） */
#define CLOCK_UNIT_DY_PCT -5 /* "%"  BOTTOM_RIGHT y 偏移（与 ℃ 差 1，因 ofs_y 不同） */

/* ── 【v1.7】卡内水平：读数起点 + 单位右边距（用最坏串反推） ──
   这是本版唯一"被迫"的取值：读数与单位**同为 26 号**时，最宽串把卡内 108px
   吃满，只能二选一（缩单位 / 移读数）。用户已明确"符号的大小够大了"⇒ **不缩单位**，
   改把读数起点左移。扫描全部 6 种读数串 × 两单位宽得到的可行域：
     READ_X **必须 ≤ 2**（UNIT_R = 4）才能让最宽串 "28.5" 不撞 ℃：
         "28.5" = 3×21.19 + 8.94 = 72.50px ⇒ 右界 2 + 72.50 = 74.50
         ℃ 左界 = 110 − 1 − 4 − 26.00 = 79.00 ⇒ 余 **+4.50px** ✅
     对照 READ_X = 8（v1.6 值）：右界 80.50 > 77.00 ⇒ **重叠 −3.50px** ❌
     取值表（UNIT_R = 4 固定）：READ_X = 0→余 6.50 / 1→余 5.50 / **2→余 4.50** / 3→余 3.50
   选 READ_X = 2 而非 0：数值余量 4.50px 已足够，同时给读数留 1px 左内边距，
   避免字形紧贴 1px 边框（READ_X=0 时读数会压在边框上）。
   ⚠️ 代价：读数左内边距由 8px 收到 **1px**，贴卡边、观感比 v1.6 紧。
      若日后觉得太贴边，**首选改法是换一套窄体七段字库**（把 21.19px/字符压到
      ~18px），而不是缩单位 —— 缩单位会推翻用户已确认的"符号大小够了"。 */
#define CLOCK_READ_X 2
#define CLOCK_UNIT_R 4

/* 🔴 ② 页七段时间为什么需要"墨迹居中"而不是 LVGL 自带的 advance 居中：
 *
 *   DSEG7 的 '1' 只有右侧 b/c 两段，在槽内是**右对齐**的
 *   （lv_font_dseg7_69.c 的 glyph_dsc 里 '1' 是 box_w=10 / ofs_x=40，
 *    槽宽 adv_w=901/16=56.31px ⇒ 墨迹离槽左边缘 40px。
 *    【v1.8 64→69 号】两个值都随字号变：原 64 号是 box_w=9 / ofs_x=37 / 槽宽 52.25px）。
 *
 *   LVGL 的对齐链（lv_label.c calculate_x_coordinate → lv_text_get_line_width
 *   → lv_text_get_width → lv_font_get_glyph_width_internal）**只看 adv_w**，
 *   完全不管 ofs_x。于是：
 *     · 首位是 '1'（10~19 点）⇒ 墨迹比几何中心右偏 ~18px（64 号时 16.4px）；
 *     · 首位是 '0'/'2'..'9'  ⇒ 只偏 0.6px（正常）。
 *   ⇒ 不止是"整体偏右"，还会在 09→10 点、19→20 点整串**横向跳变 ~18px**。
 *
 *   修法：保留 LVGL 的 advance 居中（布局骨架不动），再按**当前文本的真实
 *   墨迹外框**补一个平移量（见 clock_time_ink_offset）。同时用
 *   lv_obj_set_style_translate_x 施加平移，这样文本内容变化时不会触发
 *   relayout，只需重设一个样式属性，代价极低。 */
#define CLOCK_INK_FIX 1      /* 0 = 退回纯 LVGL advance 居中（便于 A/B 对比） */


/* 🔴 倾角色阈值 TILT_* 与 ADI 表盘几何常量已搬到 gui_draw.h；
   全部配色（C_* / DIAL_CASE_BG / BOOT_LOG_*）已搬到 gui_theme.h
   （2026-09-24 P2-1）。本文件通过包含这两个头文件使用它们。 */

/* ── 屏幕 / 引导页句柄 ──
   双屏结构：引导页（s_scr_boot，2026-09-24 P3-1 起自持于 gui_boot_ui.c）
   → s_scr_main（姿态仪主界面，本文件）。
   引导期间主页面只是“不是活动屏幕”，LVGL 不会渲染它
   （invalidate_area_core() 对非活动/非前一层屏幕直接返回），
   所以引导页的进度条动画与主页面数据更新互不干扰。 */
static lv_obj_t *s_scr_main;
/* 【P0-2】姿态仪全屏页（②↔③ 由按键单击切换，见 gui_page_show）。
   【UI 重构】③ 页现在**只有表盘**并铺满屏幕：标题、R/P/Y 三行大字已移除。
   健康位短码保留 —— 但它初值为空串（健康时零宽度、不可见），只有故障时
   才浮现，因此不占用 ③ 页版面（见 gui_update_status）。
   注意：ADI 表盘（s_dial_case，含画布与俯仰梯数字）是**同一个对象**，
   切页时用 lv_obj_set_parent() 在两张屏之间整体迁移 —— 不复制、不新增
   第二块画布缓冲，因此不引入任何新的 PSRAM 占用。 */
static lv_obj_t *s_scr_attitude;
#if APP_EC11_TEST
/* ③ EC11 测试屏：由 gui_ec11_create() 建好后把屏幕对象交给本文件统一调度。
   只在 APP_EC11_TEST=1 时存在；默认构建下 s_scr_ec11 恒为 NULL。 */
static lv_obj_t *s_scr_ec11;
#endif
/* ④ LoRa 信息屏：无条件声明，OFF 构建下 gui_lora_screen() 恒返回 NULL，
   gui_page_show() 会据此拒绝切入，不会切到空屏。 */
static lv_obj_t *s_scr_lora;
static gui_page_t s_page = GUI_PAGE_MAIN; /* 当前页面（引导页期间恒为 MAIN） */


/* ── UI 句柄 ── */
static lv_display_t *s_disp;
static lv_obj_t *s_dial_case;   /* ADI 外框（圆角方框 + 边框） */
static lv_obj_t *s_dial_canvas; /* ADI 自绘画布（天地/刻度/符号/指针） */
/* 画布缓冲已随自绘引擎搬到 gui_draw.c（2026-09-24 P2-1）：用 gui_draw_buffer() / gui_draw_ready() 访问。 */
static lv_obj_t *s_ladder_lbl[DIAL_LADDER_LABEL_N]; /* 俯仰梯数字（文本固定） */
static int32_t s_ladder_deg[DIAL_LADDER_LABEL_N];   /* 每个标签对应的俯仰角 */
/* 状态栏 WiFi 由**图标**表示：句柄 / 缓冲 / 位图表 / 绘制函数全部收在
   "状态栏 WiFi 图标"模块里（紧邻 gui_create_statusbar），此处不再有文本句柄。 */
static lv_obj_t *s_lbl_clock;   /* 状态栏右侧：NTP 授时状态（"NTP OK"/"NTP WAIT"） */
/* 【UI 重构 v2】温湿度卡：读数与单位**拆成两个 label**。
   🔴 LVGL 的 lv_label 只有**对象级**字体（样式挂对象上），`lv_label_set_recolor`
   只能行内换色、**不能换字体**（见 lv_label.c:273）⇒ "七段读数 + 中文单位
   ℃/%" 无法在一个 label 内实现，必须两个对象。
   · s_lbl_temp/s_lbl_hum —— 26 号 DSEG7，只放数字（"--.-" / "28.5" / "100"）
   · s_lbl_temp_unit/s_lbl_hum_unit —— **26 号**思源黑体（v1.6 由 18 号放大），
     固定文本 "℃" / "%"，创建后**永不改写**（故不参与任何节流缓存）。
   【v1.6】新增 s_lbl_temp_title/s_lbl_hum_title：**卡片外围**（卡上方一行）的
   26 号中文标题"温度"/"湿度"，固定文本、永不改写。 */
static lv_obj_t *s_lbl_temp;
static lv_obj_t *s_lbl_hum;
static lv_obj_t *s_lbl_temp_unit;
static lv_obj_t *s_lbl_hum_unit;
static lv_obj_t *s_lbl_temp_title;
static lv_obj_t *s_lbl_hum_title;
/* 【UI 重构】② 页桌面时钟：中文日期行 + 七段 HH:MM 大字。
   两者都是 ② 页专属；③ 页不放。 */
static lv_obj_t *s_lbl_date;    /* 中文日期："2026年-09月-24日 星期四" */
static lv_obj_t *s_lbl_time_big;/* 七段 HH:MM（64 号 DSEG7） */
/* 【P1-4】传感器健康位标记：
   · s_lbl_health      —— 状态栏正中，内容只有一个 "!"；健康时为**空串**
                          （空标签宽度 0 ⇒ 正常布局逐像素不变）
   · s_lbl_health_big  —— 姿态仪全屏页③左上角，内容为故障短码（如 "!BMP280"），
                          健康时同样为**空串** ⇒ ③ 页只看得到表盘 */
static lv_obj_t *s_lbl_health;
static lv_obj_t *s_lbl_health_big;
/* 【UI 重构 v2】③ 页表盘下方的 IMU 采样率（14 号 Montserrat）。
   文本形如 "IMU 20Hz"；表盘底边 y=274（= ATTITUDE_DIAL_TOP 46 + DIAL_SIZE 228），
   标签居中放在 y≈288，与表盘留 ~8px 间距。
   【v2.1】颜色由 C_DIM 改为 C_SENSOR_GREEN（用户要求"下面的 IMU 20Hz 也统一为亮绿色"）。 */
static lv_obj_t *s_lbl_imu_rate;
/* 【v2.1】③ 页**右上角**的 IMU 状态文本（14 号 Montserrat）。
   正常 = "IMU OK" + 亮绿；IMU 故障 = "IMU OFF" + 红。
   位置 ALIGN_TOP_RIGHT (-6, 8)，与左上角的健康短码（s_lbl_health_big）对称。
   版面核查：文本 y∈[8, 24]，表盘顶边 y=46 ⇒ 不重叠；x 右端 234 也是表盘右边缘，
   但 y 方向已错开，故视觉上落在表盘上方的留白带里。 */
static lv_obj_t *s_lbl_imu_state;

/* ── 更新节流缓存：数值未变就不碰 LVGL（省渲染时间、避免闪烁） ── */
static int32_t s_cache_dial_roll20 = INT32_MIN; /* 表盘：roll 量化到 0.5° */
static int32_t s_cache_dial_pitch20 = INT32_MIN;
static int32_t s_cache_dial_valid = -1; /* -1 未绘 / 0 数据无效 / 1 有效 */
static int32_t s_cache_wifi_lvl = -1; /* 状态栏 WiFi 图标等级 0..3（-1 = 未刷新过）。
   🔴 节流键是**等级**不是原始 RSSI：文本时代用 RSSI ⇒ 每 1 dB 抖动都重绘一次；
      图标化后只有跨阈值才需要重画（刷屏次数大幅收敛）。 */
static bool s_cache_wifi;
static int32_t s_cache_temp10 = INT32_MIN;
static int32_t s_cache_hum10 = INT32_MIN;
static int32_t s_cache_rate = -1;   /* 状态栏 NTP 授时标志：0 = 未授时 / 1 = 已授时
                                       （原名承载 IMU 采样率；采样率显示已移 ③ 页） */
static int32_t s_cache_imu_rate = INT32_MIN; /* ③ 页 IMU 采样率节流键（Hz）。
                                                与 s_cache_rate 不是一回事：后者已是
                                                NTP 标志，不能复用。 */
/* 【v2.1】③ 页右上角 IMU 状态文本节流键：-1 = 未刷新过 / 0 = IMU OFF / 1 = IMU OK。
   判据 = `sensor_health & GUI_HEALTH_IMU_DOWN`（IMU 读取失败 / FIFO 停摆）。
   ⚠️ 刻意**不**把 `GUI_HEALTH_IMU_OVERRUN` 算作失败：溢出是"本秒内曾有丢弃"，
      采样仍在跑（OVERRUN 是瞬时可恢复事件），把它显示成 "IMU OFF" 会误报离线。
      溢出已有独立通道（左上角短码 "!OVF"）。 */
static int32_t s_cache_imu_state = -1;
static int32_t s_cache_hhmm = -1;   /* ② 页时钟：hour*60+minute，-1 = 未同步 */
static int32_t s_cache_sec = -1;    /* ② 页时钟：秒（0..59），-1 = 未刷新过。
                                       与 s_cache_hhmm 共同构成"时间通道"的
                                       节流键：分变化 ⇒ 改文本，秒变化 ⇒ 只切
                                       冒号明暗。见 gui_update_status。 */
static int32_t s_cache_ymd = -1;    /* ② 页日期：(year*10000+month*100+day)*10+weekday，-1 = 未同步 */
static int32_t s_cache_health = -1; /* 【P1-4】健康位：-1 = 未刷新过 */

/** 建“纯色卡片”：清掉 LVGL 默认样式后再自己画背景/边框/圆角。 */
static lv_obj_t *gui_add_panel(lv_obj_t *parent, int32_t x, int32_t y,
                               int32_t w, int32_t h, lv_color_t bg) {
  lv_obj_t *panel = lv_obj_create(parent);
  lv_obj_remove_style_all(panel);
  lv_obj_set_pos(panel, x, y);
  lv_obj_set_size(panel, w, h);
  lv_obj_set_style_bg_color(panel, bg, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(panel, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_radius(panel, 6, LV_PART_MAIN);
  lv_obj_set_style_border_width(panel, 1, LV_PART_MAIN);
  lv_obj_set_style_border_color(panel, C_LINE, LV_PART_MAIN);
  lv_obj_set_style_pad_all(panel, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(panel, false);
  return panel;
}


/* ══════════ ② 页时间：墨迹居中（修 '1' 在首位导致的右偏 + 整点跳变） ══════════
 *
 * 【问题】DSEG7 的 '1' 只有右侧 b/c 两段，在槽内**右对齐**：
 *     槽宽 adv=52px，而 '1' 的墨迹 box_w=9 / ofs_x=37
 *     ⇒ 墨迹离槽左边缘 37px、离右边缘 6px（右留白与其它数字一致）。
 *   其余数字 box_w=40 / ofs_x=6 ⇒ 墨迹左留白恒为 6px。
 *   所以「'1' 在首位」时整串左侧凭空多出 31px 死区（37−6），
 *   而 LVGL 的居中只看 advance（lv_label.c → lv_text_get_width → adv_w 求和），
 *   完全不管 ofs_x ⇒ 视觉上整串被推右 15.4px。
 *
 * 【不止偏，还会跳】'1' 在首位时整串**墨迹变窄 31.7px**（176.9 vs 208.6）。
 *   若只给它补一个**固定**平移量，问题是"宽度变了、平移没跟着变"，
 *   于是 09:59→10:00 与 19:59→20:00 两个整点仍会横向跳 15.6px。
 *   ⇒ 必须让平移量跟着**墨迹宽度**走，不能是常数。
 *
 * 【正解】绕过 LVGL 的 advance 居中，改为按墨迹外框直接算文本起点：
 *     x_start = 屏宽/2 − 墨迹宽/2 − 首字形墨迹左偏移
 *   其中
 *     墨迹宽       = Σadv − 首字形墨迹左偏移 − (末字形槽宽 − 末字形墨迹右偏移)
 *     首字形左偏移 = 6（一般数字）/ 37（'1'）
 *     末字形右偏移 = 6（所有数字一致，已实测）
 *   代入后**每个时刻的中心都精确等于 120.0，且无跳变**（见
 *   .workbuddy/ui_preview/ink_center_compare.py 的验证输出）。
 *
 * 【怎么施加】LVGL 的标签只有整体定位，没有逐字平移。做法：
 *   ① 用 advance 居中算出"LVGL 会放在哪"（= (240−line_w)/2）；
 *   ② 减去"墨迹居中要求的位置"（上面的 x_start）；
 *   ③ 差值用 lv_obj_set_style_translate_x 补上。
 *   translate_x 是绘制期偏移，不触发文本 relayout、不改变对象坐标，
 *   因此对 lv_obj_align / LV_TEXT_ALIGN_CENTER 的结果零副作用。
 *
 * ⚠️ 以下度量全部取自 lv_font_dseg7_69.c 的 glyph_dsc（**实测**，非估算）。
 *    重新生成 69 号字体后必须重跑 .workbuddy/lvgl_center_replica.py 核对。
 *    自检命令：grep -A1 'U+0030\|U+0031' main/fonts/lv_font_dseg7_69.c
 *
 *  【v1.8 · 64 → 69 号实测对照】——6 个常量里只有 2 个变了：
 *      adv_w 实测：数字 836→**901**、冒号/空格 205→**221**、'1' ofs_x 37→**40**
 *      DIGIT_ADV 52→**56**        COLON_ADV 13→13（221/16=13.81 整除仍 13）
 *      ONE_INK_LO 37→**40**       DIGIT_INK_LO 6→6
 *      DIGIT_INK_HI_RSB 6→6（901/16=56，56−(6+44)=6）
 *      ⇒ 整数布局 HH:MM = 4×56+13 = **237px**，余 3px（单边 1.5px）
 *      （预测值 239.09px 略偏宽 2px：等比外推未计入 lv_font_conv 的整除取整）
 */
#define DSEG7_69_DIGIT_INK_LO 6
/* '1'（U+0031）：墨迹左留白（= ofs_x 40，实测 40；取整后与 box_w 无关） */
#define DSEG7_69_ONE_INK_LO 40
/* 所有数字的槽宽与右留白一致（901/16=56；box_w=44/ofs_x=6 ⇒ 56−50=6） */
#define DSEG7_69_DIGIT_ADV 56
#define DSEG7_69_DIGIT_INK_HI_RSB 6
/* 冒号槽宽（adv_w=221，右移 4 位取整后 = 13，与 64 号同值） */
#define DSEG7_69_COLON_ADV 13
/* 屏宽（与 LCD_H_RES 同源；此处不引 lcd.h，避免 gui.c 多一个依赖） */
#define CLOCK_SCREEN_W 240

/** 取某个七段字符的 advance（与固件字体表一致，硬编码保证零运行时开销）。
 *  非七段字符（如未同步占位符里的 '-'）走 fallback：返回 0 表示"不参与"。
 *
 *  🔴 ' '（空格）必须与 ':' 返回**同一个值**：冒号秒闪就是靠两者互换实现的
 *     （见 gui_update_status 的长注释）。69 号字库里两者的 .adv_w 实测都是 221/16=13.81px。
 *     若这里给空格返回 0，clock_time_ink_shift 会走"含非七段字符 ⇒ 不修正"的
 *     早退分支，冒号隐藏那一拍的居中修正会**整体失效** ⇒ 整串左右跳 15px。
 *     自检：main/fonts/lv_font_dseg7_69.c 里 ' ' 与 ':' 的 .adv_w 必须相等。 */
static int32_t dseg7_69_adv(char c) {
  if (c >= '0' && c <= '9') {
    return DSEG7_69_DIGIT_ADV;
  }
  if (c == ':' || c == ' ') {
    return DSEG7_69_COLON_ADV;
  }
  return 0;
}

/** 取某个七段字符的**墨迹左留白**（墨迹左边缘距其槽左边缘）。
 *  空格无墨迹（box_w=0），返回 0；它不会成为首字符（"HH:MM" 首位必是数字
 *  或占位符 '-'），所以这个返回值实际不会被 clock_time_ink_shift 用到。 */
static int32_t dseg7_69_ink_lo(char c) {
  if (c == ' ') {
    return 0;
  }
  return (c == '1') ? DSEG7_69_ONE_INK_LO : DSEG7_69_DIGIT_INK_LO;
}

/** 计算时间串的墨迹居中平移量（加到 LVGL advance 居中的结果上）。
 *
 *  返回 0 表示"无需修正"（含非数字串，如 "--:--"）。
 *  非数字串不修正：'-' 在 DSEG7 里是居中横线（ofs_x=11/box_w=30/槽宽 52），
 *  近似对称，且未授时时本来就不该关心亚像素对齐。 */
static int32_t clock_time_ink_shift(const char *text) {
  if (text == NULL || text[0] == '\0') {
    return 0;
  }
  /* 只处理 "HH:MM" 这一种形状；其它（占位符）直接放行 */
  int32_t adv_sum = 0;
  int32_t n = 0;
  for (const char *p = text; *p != '\0'; ++p) {
    const int32_t a = dseg7_69_adv(*p);
    if (a == 0) {
      return 0; /* 含非七段字符 ⇒ 不是时间串，不修正 */
    }
    adv_sum += a;
    ++n;
  }
  if (n < 2) {
    return 0;
  }

  const char first = text[0];

  /* 墨迹宽 = Σadv − 首字墨迹左留白 − 末字右留白 */
  const int32_t first_lo = dseg7_69_ink_lo(first);
  const int32_t ink_w = adv_sum - first_lo - DSEG7_69_DIGIT_INK_HI_RSB;

  /* 墨迹居中要求文本起点（advance 意义下）落在这里 */
  const int32_t want = CLOCK_SCREEN_W / 2 - ink_w / 2 - first_lo;
  /* LVGL advance 居中实际会给的位置 */
  const int32_t got = (CLOCK_SCREEN_W - adv_sum) / 2;
  /* 差值 = 需要补的平移 */
  return want - got;
}

/** 把墨迹平移量施加到标签上（见上方长注释的"怎么施加"）。
 *
 *  【2026-12-30 闪烁修复】LVGL 9.6 的 lv_obj_set_style_translate_x() 走
 *  lv_obj_set_local_style_prop()，**没有等值判断**：调用即无条件 invalidate
 *  （旧区域 + 新区域）。旧实现每秒调用一次，即使平移量根本没变也会让
 *  240x84 的时钟标签多失效一次。这里缓存上次施加的平移量，值相同就跳过。 */
static int32_t s_clock_shift;
static bool s_clock_shift_ok;

static void clock_time_apply_ink_fix(lv_obj_t *label, const char *text) {
#if CLOCK_INK_FIX
  if (label == NULL) {
    return;
  }
  const int32_t shift = clock_time_ink_shift(text);
  if (s_clock_shift_ok && shift == s_clock_shift) {
    return; /* 平移量未变：不调 set_style（否则无条件失效重绘） */
  }
  s_clock_shift = shift;
  s_clock_shift_ok = true;
  lv_obj_set_style_translate_x(label, shift, LV_PART_MAIN);
#else
  LV_UNUSED(label);
  LV_UNUSED(text);
#endif
}

/** 写时钟文本的差分封装（2026-12-30 闪烁修复）。
 *  lv_label_set_text() 在 LVGL 9.6 里同样不做内容比较：调用即 invalidate。
 *  每秒换冒号相位时文本确实会变，但未授时占位 / 重复刷新时文本相同，
 *  这里统一拦掉"内容一致"的写，避免无意义的整块 240x84 重绘。 */
static char s_clock_txt[8];
static bool s_clock_txt_ok;

static void clock_time_write(lv_obj_t *label, const char *text) {
  if (label == NULL || text == NULL) {
    return;
  }
  if (s_clock_txt_ok && strcmp(s_clock_txt, text) == 0) {
    return;
  }
  snprintf(s_clock_txt, sizeof(s_clock_txt), "%s", text);
  s_clock_txt_ok = true;
  lv_label_set_text(label, text);
}

/* ══════════ 状态栏 WiFi 图标（16x14 自绘，取代原 "WIFI -62 dBm" 文本） ══════════
 *
 * tier 语义：0=空 1=圆点 2=内弧 3=中弧 4=外弧
 * 显示规则：tier <= level+1 用"有效色"，其余用暗色 ⇒ 扇面轮廓恒在，"几格信号"一眼可读。
 *   level 3 强（≥ -55 dBm）全亮 / 2 中（≥ -67）点+内+中 / 1 弱（≥ -80）点+内
 *   level 0 极弱（< -80）只亮点 / 未连接 = 全暗 + C_ALERT 红色斜杠
 *
 * 🔴 为什么用**位图表**而不是运行时画弧：
 *   · 形状由宿主机脚本 `.workbuddy/wifi_icon_gen.py` 确定性生成（几何参数见该文件），
 *     固件只用下面两张表逐像素上色 ⇒ **审查图 = 上屏效果**，不存在两次光栅化差异；
 *   · 固件侧不需要任何弧线光栅器（无浮点、无 sqrtf），代价仅 448 B 只读数据 + 448 B 缓冲；
 *   · 🔴 改形状必须**改脚本再重新生成这两张表**，不要手改 —— 手改会与预览脱钩。
 */
#define WIFI_ICON_W 16
#define WIFI_ICON_H 14
#define WIFI_ICON_X 6   /* 与旧文本同为左对齐 x=6 */
#define WIFI_ICON_Y 4   /* 22px 条带内垂直居中：(22-14)/2 = 4 */

static const uint8_t s_wifi_tier[WIFI_ICON_H][WIFI_ICON_W] = {
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,4,4,4,4,4,4,4,0,0,0,0,0},
    {0,0,4,4,0,0,0,0,0,0,0,4,4,0,0,0},
    {0,4,0,0,0,0,0,0,0,0,0,0,0,4,0,0},
    {4,0,0,0,0,3,3,3,3,3,0,0,0,0,4,0},
    {0,0,0,3,3,0,0,0,0,0,3,3,0,0,0,0},
    {0,0,3,0,0,0,0,0,0,0,0,0,3,0,0,0},
    {0,0,0,0,0,2,2,2,2,2,0,0,0,0,0,0},
    {0,0,0,0,2,2,0,0,0,2,2,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,1,1,1,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,1,1,1,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,1,1,1,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
};

/* 未连接时的红色斜杠掩膜（左上 → 右下）。 */
static const uint8_t s_wifi_slash[WIFI_ICON_H][WIFI_ICON_W] = {
    {1,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,1,1,0,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,1,1,0,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,1,1,0,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,1,1,0,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,1,1,0,0,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,1,1,1,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,1,0,0,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,1,1,0,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,1,1,0,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,1,1,0,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,1,1,0,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,0},
    {0,0,0,0,0,0,0,0,0,0,0,0,0,0,1,1},
};

static lv_obj_t *s_wifi_icon;                        /* 图标画布对象 */
static uint16_t s_wifi_buf[WIFI_ICON_W * WIFI_ICON_H]; /* 448 B，内部 DRAM（非 PSRAM） */

/** RSSI -> 等级（0..3）。阈值与常见 Wi-Fi 分级一致，覆盖 ESP32 实测范围。 */
static int wifi_icon_level(int rssi_dbm) {
  if (rssi_dbm >= -55) {
    return 3;
  }
  if (rssi_dbm >= -67) {
    return 2;
  }
  if (rssi_dbm >= -80) {
    return 1;
  }
  return 0;
}

/** 重画图标缓冲（16x14 RGB565）并让 LVGL 刷新该区域。
 *  只在"等级或连接态变化"时调用 —— 见 s_cache_wifi_lvl 的注释。 */
static void wifi_icon_draw(int level, bool connected) {
  const uint16_t c_bg = lv_color_to_u16(C_PANEL);
  const uint16_t c_on = lv_color_to_u16(connected ? C_OK : C_DIM);
  const uint16_t c_off = lv_color_to_u16(C_DIM);
  const uint16_t c_slash = lv_color_to_u16(C_ALERT);
  for (int y = 0; y < WIFI_ICON_H; y++) {
    for (int x = 0; x < WIFI_ICON_W; x++) {
      const uint8_t t = s_wifi_tier[y][x];
      uint16_t c = (t == 0) ? c_bg : ((t <= level + 1) ? c_on : c_off);
      if (!connected && s_wifi_slash[y][x] != 0u) {
        c = c_slash;
      }
      s_wifi_buf[(size_t)y * WIFI_ICON_W + (size_t)x] = c;
    }
  }
  if (s_wifi_icon != NULL) {
    lv_obj_invalidate(s_wifi_icon);
  }
}

/** 顶部状态栏：左 = WiFi 信号图标，右 = NTP 授时状态（"NTP OK" 已授时 / "NTP WAIT" 未授时）。
    IMU 实测采样率已按用户要求移到 ③ 页表盘下方（见 gui_create_attitude_ui），
    不再占用状态栏。 */
static void gui_create_statusbar(lv_obj_t *root) {
  lv_obj_t *bar = gui_add_panel(root, 0, 0, LCD_H_RES, 22, C_PANEL);
  lv_obj_set_style_radius(bar, 0, LV_PART_MAIN);
  lv_obj_set_style_border_width(bar, 0, LV_PART_MAIN);

  /* WiFi 信号图标（16x14 自绘）：初值按"未连接"绘制 —— 与旧文本初值 "WIFI --"
     语义一致，开机未连上时显示全灰 + 红斜杠，不会先闪一帧满格。 */
  s_wifi_icon = lv_canvas_create(bar);
  lv_obj_remove_style_all(s_wifi_icon);
  lv_obj_set_size(s_wifi_icon, WIFI_ICON_W, WIFI_ICON_H);
  lv_obj_set_pos(s_wifi_icon, WIFI_ICON_X, WIFI_ICON_Y);
  /* 【第四梯队】用非弃用接口 lv_obj_set_scrollable()。
     v1.15 加这个图标时本文件其余 10 处还在用历史写法
     `lv_obj_remove_flag(..., LV_OBJ_FLAG_SCROLLABLE)`（编译期弃用告警，
     非错误）；v1.17 已把那 10 处 + gui_boot_ui.c 的 2 处一并换成
     per-flag setter ⇒ 全工程弃用告警清零（等价性依据见 lvgl 9.6.0
     src/core/lv_obj.c：弃用包装函数内部就是调这些 setter）。 */
  lv_obj_set_scrollable(s_wifi_icon, false);
  lv_canvas_set_buffer(s_wifi_icon, s_wifi_buf, WIFI_ICON_W, WIFI_ICON_H,
                       LV_COLOR_FORMAT_RGB565);
  wifi_icon_draw(0, false);

  /* 初值 "NTP WAIT" + 红：与 gui_update_status 的未授时分支配对，
     开机未授时阶段不会先显示一帧错误的绿色 "NTP OK"。
     宽度实测（14 号 Montserrat）："NTP WAIT" = 71.94px、"NTP OK" = 55.25px，
     右对齐起点分别在 x=162.06 / 178.75，均不与左侧 WIFI（最宽 97.25px）相撞。 */
  s_lbl_clock = gui_add_label(bar, "NTP WAIT", &lv_font_montserrat_14, C_ALERT);
  lv_obj_align(s_lbl_clock, LV_ALIGN_RIGHT_MID, -6, 0);

  /* 【P1-4】健康位提示：状态栏正中。文本初值为空串 ⇒ 健康时是**零宽度**
     不可见标签，正常路径的布局与接入前逐像素一致。 */
  s_lbl_health = gui_add_label(bar, "", &lv_font_montserrat_14, C_ALERT);
  lv_obj_align(s_lbl_health, LV_ALIGN_CENTER, 0, 0);
}

/* ══════════ ADI 表盘自绘内核 → gui_draw.c（2026-09-24 P2-1 抽出） ══════════
 * gui_d16 / gui_dput / gui_dspan / gui_dmask_row / gui_dline 与画布缓冲分配
 * 全部搬到 main/gui_draw.c；本文件只保留 **LVGL 对象层**：
 *   · gui_create_dial()        —— 建外框 + 画布对象 + 俯仰梯数字标签
 *   · gui_dial_place_labels()  —— 标签落位（球面投影，属布局不属像素）
 * 画布缓冲改由 gui_draw_init() 申请、gui_draw_buffer() 取用、gui_draw_ready() 判可用。 */

/** 把俯仰梯数字摆到对应梯线的外侧端点：文字保持水平（不跟着天地转），
 *  位置随球面旋转 + 平移，跑出窗口就隐藏。 */
static void gui_dial_place_labels(float roll_deg, float pitch_deg) {
  if (s_ladder_lbl[0] == NULL) {
    return;
  }
  const float deg2rad = 0.017453292519943295f;
  const float cx = (float)(DIAL_PX - 1) * 0.5f;
  const float cy = (float)(DIAL_PX - 1) * 0.5f;
  const float phi = DIAL_ROLL_SIGN * roll_deg * deg2rad;
  const float sf = sinf(phi); /* 球面“上”方向 = (sf, -cf) */
  const float cf = cosf(phi); /* 球面“右”方向 = (cf,  sf) */
  const float off_y = pitch_deg * DIAL_PX_PER_DEG; /* 与 gui_adi_render 保持一致 */
  /* 【UI 重构】画布 150 → 220（k = 1.4667），下面两处原为硬编码的常量按 k 缩放：
       隐藏半径 66.0f → 108.0f（≈ 45 半径 × 1.4667 的标签可视圈，超过即贴住
                                刻度环/窗口外）
     若不同步，放大后会看到"标签该消失却不消失"。

     【v1.9】外移距离 8.0f → 12.0f。
     【v2.0】12.0f 提为具名常量 `DIAL_LADDER_LBL_DX`（值 26），
             使"标签横向落位"成为可独立调节项 —— 详见该常量处的完整诊断。
             🔴 注意：(HALF + DX) 里 DX 乘的是 cf = cos(roll)
                ⇒ roll → ±90° 时该项趋零，标签会自动贴近梯线端点，
                  这是**球面坐标系的正确行为**（标签转到侧上方时本就该收进来），
                  不是 bug。 */
  const float lbl_out = (float)DIAL_LADDER_HALF + (float)DIAL_LADDER_LBL_DX;
  for (int32_t i = 0; i < DIAL_LADDER_LABEL_N; i++) {
    const float len = (float)s_ladder_deg[i] * DIAL_PX_PER_DEG;
    /* 梯线中心 → 沿球面“右”方向外移到线端，再外移 DIAL_LADDER_LBL_DX */
    const float px = cx + len * sf - lbl_out * cf;
    const float py = cy + off_y - len * cf - lbl_out * sf;
    const float dx = px - cx;
    const float dy = py - cy;
    if (sqrtf(dx * dx + dy * dy) > 108.0f) { /* 贴住刻度环/窗口外就不显示 */
      lv_obj_set_hidden(s_ladder_lbl[i], true);
      continue;
    }
    lv_obj_set_hidden(s_ladder_lbl[i], false);
    /* 标签父对象是外框，画布在外框里内缩了 DIAL_INSET，坐标要补回来 */
    lv_obj_set_pos(s_ladder_lbl[i],
                   (int32_t)lroundf(px + (float)DIAL_INSET) -
                       DIAL_LADDER_LBL_W / 2,
                   (int32_t)lroundf(py + (float)DIAL_INSET) -
                       DIAL_LADDER_LBL_H / 2);
  }
}

/* gui_adi_render() → gui_draw.c（2026-09-24 P2-1 抽出，接口见 gui_draw.h）。 */

static void gui_create_dial(lv_obj_t *root) {
  /* 外框：圆角方框，尺寸/位置与旧版完全一致（156x156，顶部居中） */
  s_dial_case = lv_obj_create(root);
  lv_obj_remove_style_all(s_dial_case);
  lv_obj_set_size(s_dial_case, DIAL_SIZE, DIAL_SIZE);
  lv_obj_align(s_dial_case, LV_ALIGN_TOP_MID, 0, DIAL_TOP);
  /* 底色用 DIAL_CASE_BG（= 边框色），与 gui_adi_render() 的 c_out 同源：
     圆角处理残留的亚像素缝会与边框同色 ⇒ 视觉上并入边框宽度，看不见。
     🔴 两处必须同源，否则圆角外会残留另一种颜色的碎边。 */
  lv_obj_set_style_bg_color(s_dial_case, DIAL_CASE_BG, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s_dial_case, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_style_radius(s_dial_case, DIAL_RADIUS, LV_PART_MAIN);
  lv_obj_set_style_border_width(s_dial_case, DIAL_INSET, LV_PART_MAIN);
  lv_obj_set_style_border_color(s_dial_case, C_LINE, LV_PART_MAIN);
  lv_obj_set_style_pad_all(s_dial_case, 0, LV_PART_MAIN);
  lv_obj_set_scrollable(s_dial_case, false);
  /* 🔴 【UI 重构】表盘只属于 ③ 页：② 页是桌面时钟、没有表盘位置，
     所以创建后**立刻隐藏**。首次切到 ③ 时由 gui_attitude_place_dial()
     迁移到 s_scr_attitude 并解除隐藏；切回 ② 时重新隐藏。
     不加这一句的话，② 页会一直显示这块 228x228 表盘（它会盖住时钟）。 */
  lv_obj_set_hidden(s_dial_case, true);

  if (!gui_draw_init()) {
    return; /* 缓冲没拿到：只留外框，其它面板不受影响 */
  }

  /* 自绘画布：150x150，居中 = 内缩 DIAL_INSET，正好盖住边框内沿 */
  s_dial_canvas = lv_canvas_create(s_dial_case);
  lv_obj_remove_style_all(s_dial_canvas);
  lv_obj_set_size(s_dial_canvas, DIAL_PX, DIAL_PX);
  lv_obj_center(s_dial_canvas);
  lv_obj_set_scrollable(s_dial_canvas, false);
  lv_canvas_set_buffer(s_dial_canvas, gui_draw_buffer(), DIAL_PX, DIAL_PX,
                       LV_COLOR_FORMAT_RGB565);

  /* 俯仰梯数字：文本固定（±10/±20/±30），只有位置随姿态更新 */
  static const int32_t ladder_deg[DIAL_LADDER_LABEL_N] = {-30, -20, -10,
                                                          10,  20,  30};
  static const char *ladder_txt[DIAL_LADDER_LABEL_N] = {"30", "20", "10",
                                                        "10", "20", "30"};
  for (int32_t i = 0; i < DIAL_LADDER_LABEL_N; i++) {
    s_ladder_deg[i] = ladder_deg[i];
    s_ladder_lbl[i] = gui_add_label(s_dial_case, ladder_txt[i],
                                    DIAL_LADDER_LBL_FONT, C_TEXT);
    lv_obj_set_size(s_ladder_lbl[i], DIAL_LADDER_LBL_W, DIAL_LADDER_LBL_H);
    lv_obj_set_style_text_align(s_ladder_lbl[i], LV_TEXT_ALIGN_CENTER,
                                LV_PART_MAIN);
    lv_obj_set_style_pad_all(s_ladder_lbl[i], 0, LV_PART_MAIN);
  }

  /* 开机先画一帧中性画面（数据未就绪 → 机翼符号/指针为灰） */
  gui_adi_render(0.0f, 0.0f, false);
  gui_dial_place_labels(0.0f, 0.0f);
  s_cache_dial_roll20 = 0;
  s_cache_dial_pitch20 = 0;
  s_cache_dial_valid = 0;
  lv_obj_invalidate(s_dial_canvas);
}

/** 【UI 重构】② 页 = 桌面时钟：中文日期行 + 七段 HH:MM 大字 + 温湿度双卡。
 *
 *  版面（240x320，从上到下）：
 *    y=0..21   状态栏（gui_create_statusbar，保留）
 *    y=44      中文日期："2026年-09月-24日 星期四"（18 号 boot_cjk 字体，居中）
 *    y=92      七段时间 HH:MM（64 号 DSEG7，居中等宽，占 221.8px）
 *    y=232     温度卡(6,232,110,52) / 湿度卡(124,232,110,52)
 *
 *  已移除（相对旧版 ② 页）：ADI 表盘、R/P/Y 角度行、气压卡、开机时长、陀螺仪行。
 *  其中表盘已迁移到 ③ 页独占；气压/陀螺/角度按用户要求不再显示（数据仍在
 *  main.c 采集与串口日志里，只是不上这一页）。 */
static void gui_create_cards(lv_obj_t *root) {
  /* 中文日期行：居中，18 号思源黑体（年/月/日/星期/一二三四五六 均已在字库中）。
     文本初值为占位符，授时成功后由 gui_update_status 写入真实日期。 */
  s_lbl_date = gui_add_label(root, "----年--月--日 --", &lv_font_boot_cjk_18,
                             C_DIM);
  lv_obj_set_size(s_lbl_date, LCD_H_RES, 24);
  lv_obj_set_style_text_align(s_lbl_date, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_align(s_lbl_date, LV_ALIGN_TOP_MID, 0, CLOCK_DATE_Y);

  /* 七段时钟 HH:MM：**69 号** DSEG7，整行居中。
     宽度实测（解析 lv_font_dseg7_69.c 的 adv_w 表，非估算）：
       数字 901/16 = 56.31 px（fmt_txt 取整后 56），冒号 221/16 ≈ 13.8 px（取整 13）
       "HH:MM" = 4×56 + 13 = 237 px < 可用 240 px ⇒ 单边余量 1.5 px。
     🔴 余量只剩 3px（v1.7 的 64 号有 19px），**再放大一档即超宽被裁**：
        70 号 = 4×57+14 = 242px。这是本屏上限，不是保守取值。
     用 LV_TEXT_ALIGN_CENTER + 全宽标签实现**几何**居中；
     🔴 再叠加墨迹居中修正（首位是 '1' 时右偏 ~18px，见 clock_time_ink_shift）——
        单靠 LV_TEXT_ALIGN_CENTER 会让 10~19 点整串偏右，且整点跳变。
     对象高 76 → **84**：69 号 line_height = 70（DSEG7 的 line_height 等于字号级），
        原来 76 是按 64 号 line_height 64 留 12px 得来的，字号变大必须同步放大，
        否则 LVGL 会按对象高裁剪字形。84 = 70 + 14，与 64 号同样留 14px 余量。 */
  s_lbl_time_big = gui_add_label(root, "--:--", &lv_font_dseg7_69,
                                 C_SENSOR_GREEN);
  lv_obj_set_size(s_lbl_time_big, LCD_H_RES, 84);
  lv_obj_set_style_text_align(s_lbl_time_big, LV_TEXT_ALIGN_CENTER, LV_PART_MAIN);
  lv_obj_align(s_lbl_time_big, LV_ALIGN_TOP_MID, 0, CLOCK_TIME_Y);
  clock_time_apply_ink_fix(s_lbl_time_big, "--:--");

  /* AHT20：温度卡 + 湿度卡（两卡并排，6px 左边距 + 8px 中缝）。
     【UI 重构 v1.6】按用户反馈重排（逐字："卡标题太小，我要求放大后放卡片外围，
       至少要和卡片内的数字字体统一一样大，读数后面正确显示了符号，但是符号太小了"）：
       · 标题 "温度"/"湿度" —— **移到卡片上方（外围）**，字号 18 → **26**
         （26 号思源黑体，两字各 26.00px ⇒ 52px；墨迹高 24px vs 数字 27px ⇒ 视觉等大）
       · 读数 26 号七段（数字 21.19px / 小数点 8.94px）
       · 单位 "℃"/"%"/ —— 字号 18 → **26**（实测 ℃ = 26.00px、% = 23.75px）
     【UI 重构 v1.7】按用户二次反馈修卡内版面（逐字："卡片的高度和里面的读数不适配，
       留白太多了，符号的大小够大了，但是底部没有和读数对齐"）：
       · 读数 set_pos y: 22 → **CLOCK_READ_Y (12)** —— 卡内垂直居中（上 11 / 下 12）
       · 单位 y 偏移: 统一 −8 → **℃ −4 / % −5** —— 墨迹底边与读数同线（卡内 39）
     卡内可用宽度 = 110 − 2×1(边框) = **108px**。
     🔴 **v1.6 注释里的宽度数据有一处勘误**：小数点 adv_w 实测 143/16 = **8.94px**，
        不是 5.19px（5.19 是小数点**墨迹宽** box_w=5，被误当成 advance）。
        按 8.94 重算最坏串：
          "28.5" = 3×21.19 + 8.94 = **72.50px**（v1.6 声称 68.76px）
          加 ℃ 26.00 = **98.50px**，仍在 108px 内 ✅（但余量 9.50px 而非 13.24px）
          "100"  = 3×21.19      = 63.56px，加 % 23.75 = 87.31px ✅
        ⇒ v1.6 "负数越界问题自然消失"的结论**不成立**：负两位数带小数（"-11.7"）
          实为 93.69px，加 ℃ 共 119.69px **超出卡内 108px**。该问题由 v1.7
          在 gui_fmt_tenths_fit() 里对负两位数省小数解决（"-11.7" → "-12"）。 */
  /* 标题行：卡片外围（上方一行），水平位置与所属卡的左内边距 8 对齐。
     单独创建在 root 上（不是卡的子对象）—— "放卡片外围"的字面要求。 */
  s_lbl_temp_title = gui_add_label(root, "温度", &lv_font_boot_cjk_26,
                                   C_SENSOR_GREEN);
  lv_obj_set_pos(s_lbl_temp_title, 6 + 8, CLOCK_TITLE_Y);
  s_lbl_hum_title = gui_add_label(root, "湿度", &lv_font_boot_cjk_26,
                                  C_SENSOR_GREEN);
  lv_obj_set_pos(s_lbl_hum_title, 124 + 8, CLOCK_TITLE_Y);

  lv_obj_t *card_temp = gui_add_panel(root, 6, CLOCK_CARD_Y, CLOCK_CARD_W,
                                      CLOCK_CARD_H, C_PANEL);
  s_lbl_temp = gui_add_label(card_temp, "--.-", &lv_font_dseg7_26,
                             C_SENSOR_GREEN);
  lv_obj_set_pos(s_lbl_temp, CLOCK_READ_X, CLOCK_READ_Y);
  s_lbl_temp_unit = gui_add_label(card_temp, "℃", &lv_font_boot_cjk_26,
                                  C_SENSOR_GREEN);
  lv_obj_align(s_lbl_temp_unit, LV_ALIGN_BOTTOM_RIGHT, -CLOCK_UNIT_R,
               CLOCK_UNIT_DY_DEG);

  lv_obj_t *card_hum = gui_add_panel(root, 124, CLOCK_CARD_Y, CLOCK_CARD_W,
                                     CLOCK_CARD_H, C_PANEL);
  s_lbl_hum = gui_add_label(card_hum, "--.-", &lv_font_dseg7_26,
                            C_SENSOR_GREEN);
  lv_obj_set_pos(s_lbl_hum, CLOCK_READ_X, CLOCK_READ_Y);
  s_lbl_hum_unit = gui_add_label(card_hum, "%", &lv_font_boot_cjk_26,
                                 C_SENSOR_GREEN);
  lv_obj_align(s_lbl_hum_unit, LV_ALIGN_BOTTOM_RIGHT, -CLOCK_UNIT_R,
               CLOCK_UNIT_DY_PCT);
}


/** 姿态仪主界面：状态栏 + ADI 表盘 + 角度行 + 环境三卡 + 陀螺行
    （必须在 lvgl_port_lock 内调用；引导期间只创建不加载）。 */
static void gui_create_main_ui(void) {
  s_scr_main = lv_obj_create(NULL);
  lv_obj_t *root = s_scr_main;
  lv_obj_set_style_bg_color(root, C_BG, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(root, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_scrollable(root, false);

  gui_create_statusbar(root);
  gui_create_dial(root);
  gui_create_cards(root);
}

/** 【UI 重构】姿态仪全屏页（③）：**只有表盘，别无他物**。
    ADI 表盘对象（s_dial_case）由 gui_attitude_place_dial() 在切页时**迁入/
    迁出**本页，这里只搭一个空屏骨架，不复制任何对象、不新增缓冲。
    表盘 228x228 在 240x320 屏上由 gui_attitude_place_dial() 放到 y=46
    （上下各余 46px，视觉居中——见 ATTITUDE_DIAL_TOP 注释）。

    保留的唯一例外是健康位短码（左上角，红色）：健康时是空串 ⇒ 零宽度、
    不可见；只有故障时才由 gui_update_status() 写入短码"浮现"。这是用户明确
    要求的"故障码故障时才浮现"。必须在 lvgl_port_lock 内调用。 */
static void gui_create_attitude_ui(void) {
  s_scr_attitude = lv_obj_create(NULL);
  lv_obj_set_style_bg_color(s_scr_attitude, C_BG, LV_PART_MAIN);
  lv_obj_set_style_bg_opa(s_scr_attitude, LV_OPA_COVER, LV_PART_MAIN);
  lv_obj_set_scrollable(s_scr_attitude, false);

  /* 【P1-4】健康位详码（左上角，红色，14 号）。
     文本初值为空串 ⇒ 健康时零宽度、不可见（用户要求"故障时才浮现"）。
     表盘放大到 228 后，其左上角圆角在 (6,46) 附近，短码放 y=8 仍在表盘之外，
     不会压在表盘上；最长 "!BMP280"（7 字符）约 50px < 表盘左上留白，
     与表盘圆角也不重叠。 */
  s_lbl_health_big =
      gui_add_label(s_scr_attitude, "", &lv_font_montserrat_14, C_ALERT);
  lv_obj_align(s_lbl_health_big, LV_ALIGN_TOP_LEFT, 6, 8);

  /* 【UI 重构 v2】IMU 采样率：从 ② 页状态栏迁到 ③ 页表盘正下方居中。
     用户要求"把 IMU 采样率放到第三页"。表盘 228x228 @ y=46 ⇒ 底边 y=274；
     14 号字高约 16px，放 y=288 时底边 304 < 320，且与表盘留 14px 间距。
     这一页"只有表盘"的例外现在有三个：故障短码（左上）、采样率（下中）、
     IMU 状态（右上，v2.1 新增）。
     两者在健康/正常时也可见——采样率是**常显**信息，不是故障才浮现。
     【v2.1】颜色 C_DIM → C_SENSOR_GREEN（用户要求"统一为亮绿色"）。 */
  s_lbl_imu_rate = gui_add_label(s_scr_attitude, "IMU --Hz",
                                 &lv_font_montserrat_14, C_SENSOR_GREEN);
  lv_obj_align(s_lbl_imu_rate, LV_ALIGN_TOP_MID, 0, 288);

  /* 【v2.1】③ 页右上角 IMU 状态文本（14 号 Montserrat）。
     正常 = "IMU OK" + 亮绿；失败 = "IMU OFF" + 红。
     初值取 "IMU OFF" + 红：上电瞬间传感器尚未就绪，显示"离线"比谎报"正常"
     更保守（首帧 gui_update_status 会按真实 health 立即纠正）。
     位置与左上角健康短码对称（TOP_RIGHT (-6, 8) vs TOP_LEFT (6, 8)）。
     ⚠️ 与左上短码不冲突：短码最长 "!BMP280" 右端 ≈ x=56，
        本标签左端 ≈ x=209（7 字符最宽情形）⇒ 中间留 150px。 */
  s_lbl_imu_state = gui_add_label(s_scr_attitude, "IMU OFF",
                                  &lv_font_montserrat_14, C_ALERT);
  lv_obj_align(s_lbl_imu_state, LV_ALIGN_TOP_RIGHT, -6, 8);
}

/** @brief 把 ADI 表盘摆到当前页面该在的位置（含对象迁移）。 */
static void gui_attitude_place_dial(void);

/* ══════════ 【第四梯队 · R5-3】LVGL 锁竞争量化判据 ══════════
 *  R5 第 3 条原文：`esp_lvgl_port` 建的 LVGL 任务**核与优先级未显式指定**，
 *  它要与 sensor_display_task（core1, prio 3）争 `lvgl_port_lock`，而
 *  sensor_display_task 每 50 ms 都要拿这把锁刷 GUI —— **锁竞争路径从未做过
 *  延迟上界分析**。当时的结论是"没有可观测手段 ⇒ 先补判据再决定动不动"，
 *  本块就是那个判据。
 *
 *  做法：只在**取锁**前后各读一次 esp_timer（无锁、无堆、两次数十 ns），
 *  记录本次开机以来的最大等待与此前是否取锁超时。三个量都只增不减
 *  （最大等待在每次刷新里被读走后清零，见 gui_lock_stats）。
 *
 *  ⚠️ 为什么不用"平均等待"：平均值会把最要命的尖峰摊平；锁竞争的危害
 *     全部体现在**长尾**上（拖长 sensor_display_task 的单拍 ⇒ 逼近 TWDT）。
 *     所以这里只保留 **max** —— 它直接给出"单拍被锁拖长多少"的上界。
 * ═══════════════════════════════════════════════════════════════════════ */
static volatile uint32_t s_lock_max_us = 0;   /* 自上次取走以来的最大等待 */
static volatile uint32_t s_lock_worst_us = 0; /* 本次开机以来的最大等待 */
static volatile uint32_t s_lock_count = 0;    /* 取锁总次数 */
static volatile uint32_t s_lock_timeout = 0;  /* 取锁超时（返回 false）次数 */

/** @brief 取 LVGL 锁并计入锁竞争统计。语义与 `lvgl_port_lock()` 完全一致。 */
static bool gui_lock(uint32_t timeout_ms) {
  const int64_t t0 = esp_timer_get_time();
  const bool ok = lvgl_port_lock(timeout_ms);
  const uint32_t wait_us = (uint32_t)(esp_timer_get_time() - t0);
  s_lock_count++;
  if (wait_us > s_lock_max_us) {
    s_lock_max_us = wait_us;
  }
  if (wait_us > s_lock_worst_us) {
    s_lock_worst_us = wait_us;
  }
  if (!ok) {
    s_lock_timeout++;
  }
  return ok;
}

void gui_lock_stats(uint32_t *max_us, uint32_t *worst_us, uint32_t *count,
                    uint32_t *timeouts) {
  /* 读走即清零：max_us 的语义是"**本窗口内**的最大等待"，供 1 Hz 判读；
     而 worst_us 是开机以来的极值，永不清零（用于回答"到底有没有上界"）。 */
  const uint32_t m = s_lock_max_us;
  s_lock_max_us = 0;
  if (max_us) {
    *max_us = m;
  }
  if (worst_us) {
    *worst_us = s_lock_worst_us;
  }
  if (count) {
    *count = s_lock_count;
  }
  if (timeouts) {
    *timeouts = s_lock_timeout;
  }
}

esp_err_t gui_init(void) {
  if (lcd_get_panel() == NULL || lcd_get_io() == NULL) {
    ESP_LOGE(TAG, "lcd_init() 尚未完成，无法挂载 LVGL 显示");
    return ESP_ERR_INVALID_STATE;
  }
  if (s_disp != NULL) {
    ESP_LOGW(TAG, "gui_init() 已执行过，忽略本次调用");
    return ESP_OK;
  }

  const lvgl_port_cfg_t port_cfg = ESP_LVGL_PORT_INIT_CONFIG();
  ESP_RETURN_ON_ERROR(lvgl_port_init(&port_cfg), TAG, "lvgl_port_init 失败");

  const lvgl_port_display_cfg_t display_cfg = {
      .io_handle = lcd_get_io(),
      .panel_handle = lcd_get_panel(),
      /* buffer_size 单位是“像素”，必须与 lcd.c 的 SPI max_transfer_sz 同一个分块 */
      .buffer_size = LCD_H_RES * LCD_DRAW_BUFF_LINES,
      .double_buffer = true,
      .hres = LCD_H_RES,
      .vres = LCD_V_RES,
      .monochrome = false,
      .color_format = LV_COLOR_FORMAT_RGB565,
      .rotation =
          {
              .swap_xy = LCD_SWAP_XY,
              .mirror_x = LCD_MIRROR_X,
              .mirror_y = LCD_MIRROR_Y,
          },
      .flags =
          {
              .buff_dma = true,
              .swap_bytes = true,
          },
  };

  s_disp = lvgl_port_add_disp(&display_cfg);
  if (s_disp == NULL) {
    ESP_LOGE(TAG, "lvgl_port_add_disp 失败");
    return ESP_FAIL;
  }

  /* 超时不用 0：LVGL 任务刚启动时可能短暂持锁 */
  if (!gui_lock(1000)) {
    ESP_LOGE(TAG, "等待 LVGL 锁超时，界面未创建");
    return ESP_ERR_TIMEOUT;
  }
  /* 引导页先加载（主页面同时创建好但不显示）；
     main.c 的 APP_BOOT_SCREEN=0 回退路径会立刻调 gui_boot_finish() 切到主页面 */
  gui_boot_ui_create();
  gui_create_main_ui();
  gui_create_attitude_ui(); /* 【P0-2】③ 姿态仪全屏页：只建骨架，不加载 */
#if APP_EC11_TEST
  gui_ec11_create(); /* ③ EC11 测试屏：同样只建骨架、不加载 */
  s_scr_ec11 = gui_ec11_screen();
  if (s_scr_ec11 == NULL) {
    ESP_LOGW(TAG, "EC11 测试屏未创建，GUI_PAGE_EC11 将被忽略");
  }
#endif
  gui_lora_create(); /* ④ LoRa 信息屏：OFF 构建为空操作 */
  s_scr_lora = gui_lora_screen();
  if (s_scr_lora == NULL) {
    ESP_LOGI(TAG, "④ LoRa 信息屏未启用（APP_LORA_TEST=0），GUI_PAGE_LORA 将被忽略");
  }

  /* ── EC11 常驻输入服务：注册 LVGL encoder indev（与 APP_EC11_TEST 无关）──
     🔴 必须在**本锁区内**调用：lv_indev_create / lv_group_create 是 LVGL
        对象操作，只能在持有 LVGL 锁时执行；调用方（这里）已取锁。
     🔴 失败只降级记日志，绝不 return/abort —— 旋钮是可选输入，
        不能让它拖垮已验收的显示初始化。
     🔴 焦点组初始为空 ⇒ LVGL encoder 处理直接 return ⇒ 现有 4 个屏零影响。 */
  {
    const esp_err_t indev_err = ec11_indev_init();
    if (indev_err != ESP_OK) {
      ESP_LOGW(TAG, "旋钮输入设备未注册(%s)：界面照常工作",
               esp_err_to_name(indev_err));
    }
  }
  lvgl_port_unlock();

  ESP_LOGI(TAG, "GUI ready: %dx%d, draw_buf=%d px x2, swap_xy=%d, mirror=(%d,%d)",
           LCD_H_RES, LCD_V_RES, (int)(LCD_H_RES * LCD_DRAW_BUFF_LINES),
           (int)LCD_SWAP_XY, (int)LCD_MIRROR_X, (int)LCD_MIRROR_Y);
  return ESP_OK;
}

/* ── 数值格式化：用 libc snprintf + 定点整数，不依赖 %f（newlib-nano 下不可用） ── */

/** 【UI 重构 v2 / v1.7】② 页温湿度读数专用：0.1 精度定点 → 定宽文本（**饱和省小数**）。
 *
 *  （被它取代的旧版 gui_fmt_tenths() 已随本次改动删除：唯一调用方就是温湿度两处，
 *    改成一个函数后没有其它消费者 —— 留着会触发 -Wunused-function。）
 *
 *  输出规则（按**字形宽度**而非数值大小决定是否省小数）：
 *    · |v10| <  100   ⇒ "%d.%d"  如 285 → "28.5"   （3 字形 + 小数点）
 *    · |v10| ≥ 1000   ⇒ "%d"     如 1000 → "100"   （原规则，湿度满量程）
 *    · v10  ≤ −100    ⇒ "%d"     如 −117 → "-12"   （★ v1.7 新增）
 *
 *  【v1.7 为什么给负数单独加一档】
 *  卡内可用宽 = 110 − 2×1(边框) = **108px**；读数起点 x=8、单位 26 号宽 26.00px
 *  贴右内边距 6 ⇒ 读数可用 = 108 − (26.00 + 6 + 4) = 约 70px。
 *  逐字形解析产物 adv_w 得到最坏串（小数点 adv = 143/16 = 8.94px）：
 *    "28.5" / "80.0" / "-9.9"  宽 = 3×21.19 + 8.94 = **72.50px**
 *    "-11.7"                   宽 = 3×21.19 + 8.94 = **93.69px** ❌
 *  ⇒ "-11.x" 这一档加单位共 119.69px **物理上塞不进 108px**，怎么排都会撞。
 *  而温度传感器量程 −40..80 ℃ 必然覆盖 −10.0 .. −40.0 这一整段，
 *  所以 v1.6 的"只按 |值| ≥ 100 省小数"是不够的 —— 漏掉了负两位数。
 *  修正后最坏串变成 "-12"（3 字形，63.56px），加单位 89.56px ✅ 有 18px 余量。
 *  代价：−10.0 ℃ 以下读数精度由 0.1 降到 1（整数），与"满量程 100%"同等处理。
 *
 *  ⚠️ **v1.6 注释勘误**：小数点 adv_w 实测是 **143/16 = 8.9375px**，
 *     v1.6 注释与预览脚本里写的 **5.19px 是错的**（那是 26 号七段小数点墨迹
 *     宽度 box_w=5，被误当成 advance）。所有"最坏串宽度"结论都已按 8.94 重算：
 *     v1.6 声称 "28.5℃ = 94.76px 在 108px 内 ✅" → 实为 **98.50px**，
 *     虽然仍在卡内，但余量从 13.24px 缩到 9.50px。
 *
 *  ⚠️ **省小数用截断而非四舍五入**（v1.7 保持现状，未改）：
 *     v10 = −9999 ⇒ 输出 "-999" 而非 "-1000"。传感器量程（−400..1000）取不到，
 *     故对 ② 页无影响；若日后复用到别处需注意这一语义。 */
static void gui_fmt_tenths_fit(char *buf, size_t len, int32_t v10) {
  const bool neg = v10 < 0;
  const int32_t a = neg ? -v10 : v10;
  /* 省小数判据：绝对值 ≥ 1000（满量程），**或**负两位数（|值| ≥ 10.0 ℃）。
     两项都指向"会给显示宽度带来压力的档位"，与数值语义无关。 */
  if (a >= 1000 || v10 <= -100) {
    snprintf(buf, len, "%s%d", neg ? "-" : "", (int)(a / 10));
  } else {
    snprintf(buf, len, "%s%d.%d", neg ? "-" : "", (int)(a / 10), (int)(a % 10));
  }
}

/** 角度规整到 [-180, 180)。 */
static float gui_wrap180(float deg) {
  while (deg >= 180.0f) {
    deg -= 360.0f;
  }
  while (deg < -180.0f) {
    deg += 360.0f;
  }
  return deg;
}

/* gui_clampf() → gui_draw.h 的 static inline（全工程单一实现）；
   倾角-颜色映射函数 → gui_draw.c。两者随自绘引擎一并搬走（2026-09-24 P2-1）。 */

void gui_update_attitude(const gui_attitude_t *attitude) {
  if (attitude == NULL || s_dial_case == NULL) {
    return;
  }

  const float roll = gui_wrap180(attitude->roll_deg);
  const float pitch = gui_clampf(attitude->pitch_deg, -90.0f, 90.0f);

  /* ADI 表盘：量化到 0.5°。角度只抖零点几度时没必要重画整个天地
   * （整盘重绘 = 220² × 2 ≈ 97 KB 刷屏，比标签贵得多）。 */
  const int32_t dial_roll20 = (int32_t)lroundf(roll * 2.0f);
  const int32_t dial_pitch20 = (int32_t)lroundf(pitch * 2.0f);
  const int32_t dial_valid = attitude->valid ? 1 : 0;
  /* 引导页期间不重绘表盘：隐藏屏本来就不产生渲染，这里再省掉 220x220 的
     软件光栅；切页时 gui_boot_finish() 清掉 dial 缓存 ⇒ 第一帧必然整盘重画。 */
  const bool dial_dirty =
      !gui_boot_active() && ((dial_roll20 != s_cache_dial_roll20) ||
                         (dial_pitch20 != s_cache_dial_pitch20) ||
                         (dial_valid != s_cache_dial_valid));

  /* 【UI 重构】③ 页只剩表盘：原来还有 R/P/Y 三行大字要刷（主界面角度行 +
     ③ 页大字），现已全部移除 ⇒ 只有 dial_dirty 才需要碰 LVGL。
     20Hz 数据里绝大多数帧的量化值不变，这里直接返回（省掉整盘软件光栅）。 */
  if (!dial_dirty) {
    return;
  }

  if (!gui_lock(100)) {
    ESP_LOGW(TAG, "LVGL 锁超时，丢弃本帧姿态");
    return;
  }

  /* 表盘：重绘天地 + 挪动俯仰梯数字，然后只报一个脏矩形 */
  {
    if (s_dial_canvas != NULL && gui_draw_ready()) {
      gui_adi_render(roll, pitch, attitude->valid);
      gui_dial_place_labels(roll, pitch);
      lv_obj_invalidate(s_dial_canvas);
    }
    s_cache_dial_roll20 = dial_roll20;
    s_cache_dial_pitch20 = dial_pitch20;
    s_cache_dial_valid = dial_valid;
  }

  lvgl_port_unlock();
}

/** 【UI 重构】陀螺仪三轴读数行已从 ② 页移除（用户要求"不保留陀螺信息"）。
 *
 *  接口保留为**空实现**而不是删除，有两个理由：
 *   ① main.c 20Hz 主循环里仍在调用它，删掉就要动主循环（超出本次 UI 范围）；
 *   ② 去掉的只是"上屏"，三轴角速度仍在串口 1 Hz 日志里（main.c 的陀螺行），
 *      数据链路完好 —— 这与"气压不上屏但仍在日志"是同一个处理方式。
 *  空实现不持锁、不碰 LVGL，开销为一次函数调用 + 一次空指针判断（可忽略）。 */
void gui_update_gyro(const gui_gyro_t *gyro) {
  (void)gyro; /* 数据仍由 main.c 采集并写串口，只是不再上屏 */
}

void gui_update_env(const gui_env_t *env) {
  if (env == NULL || s_lbl_temp == NULL) {
    return;
  }

  const int32_t temp10 = env->temperature_valid
                             ? (int32_t)lroundf(env->temperature_c * 10.0f)
                             : INT32_MIN;
  const int32_t hum10 = env->temperature_valid
                            ? (int32_t)lroundf(env->humidity_pct * 10.0f)
                            : INT32_MIN;

  if (temp10 == s_cache_temp10 && hum10 == s_cache_hum10) {
    return;
  }

  if (!gui_lock(100)) {
    ESP_LOGW(TAG, "LVGL 锁超时，丢弃本次环境数据");
    return;
  }

  char val[12];
  /* 【UI 重构 v2/v1.6/v1.7】温度/湿度卡：读数（26 号七段）与单位（**26 号**思源黑体，
     v1.6 由 18 号放大）**分两个 label** —— lv_label 只有对象级字体，行内只能
     换色不能换字体。
       · 读数只放数字/小数点/"-"（七段字符集全含）；未就绪统一 "--.-"。
       · 单位 "℃" / "%" 由 gui_create_cards 建好即固定，这里**永不改写**。
       · 数字用 gui_fmt_tenths_fit() 做饱和省小数：|值| ≥ 100.0 **或** 负两位数
         （≤ −10.0 ℃，v1.7 新增档）时省小数位。
     🔴 **宽度数据勘误**：v1.6 此处曾写 "\"28.5\"=63.56px"，是错的 ——
        63.56px 是 **3 个数字无小数点** 的宽度（"100"/"-12"）；
        含小数点的 4 字形串是 3×21.19 + 8.94 = **72.50px**。
        另 v1.6 把小数点 adv 记成 5.19px（实为 8.94px）。
     ⇒ 修正后的落位账（卡内可用 108px，读数起点 x=8，单位贴右内边距 6）：
         "-12"  63.56 + 26.00 = 89.56px ✅ 余 18.44px
         "100"  63.56 + 23.75 = 87.31px ✅ 余 20.69px
         "28.5" 72.50 + 26.00 = 98.50px ✅ 余  9.50px（紧凑但不重叠）
       见 main/gui.c 顶部 CLOCK_READ_X 注释里的水平落位推演。 */
  if (temp10 != s_cache_temp10) {
    if (temp10 == INT32_MIN) {
      lv_label_set_text(s_lbl_temp, "--.-");
    } else {
      gui_fmt_tenths_fit(val, sizeof(val), temp10);
      lv_label_set_text(s_lbl_temp, val);
    }
    s_cache_temp10 = temp10;
  }
  if (hum10 != s_cache_hum10) {
    if (hum10 == INT32_MIN) {
      lv_label_set_text(s_lbl_hum, "--.-");
    } else {
      gui_fmt_tenths_fit(val, sizeof(val), hum10);
      lv_label_set_text(s_lbl_hum, val);
    }
    s_cache_hum10 = hum10;
  }
  /* 气压（BMP280）按用户要求不再显示：② 页只保留时间 + 温湿度。
     气压数据仍由 main.c 采集并写进串口 1 Hz 日志，只是不再上屏。 */

  lvgl_port_unlock();
}

/**
 * 【P1-4】把健康位压成一个短标记，供姿态仪全屏页③左上角显示。
 *
 * 为什么只显示"优先级最高的一个"而不拼接全部故障：
 *   ① 屏幕余量只有 ~87px（7 字符），拼三个故障名就撑破了；
 *   ② 状态栏那个 "!" 已经承担了"有事发生"的提示职责，
 *      这里只是给人一个"是哪个"的线索；
 *   ③ **完整位图始终在串口 1 Hz 日志里**（main.c 的"传感器健康位"行），
 *      需要精确定位时看日志，不需要在 240x320 上做取舍。
 * 顺序 = 严重程度：IMU 停摆 > FIFO 溢出 > 器件缺失 > 环境量停滞。
 */
static const char *gui_health_token(uint8_t health) {
  if ((health & GUI_HEALTH_IMU_DOWN) != 0u) return "!IMU";
  if ((health & GUI_HEALTH_IMU_OVERRUN) != 0u) return "!OVF";
  if ((health & GUI_HEALTH_BMP280_DOWN) != 0u) return "!BMP280";
  if ((health & GUI_HEALTH_AHT20_DOWN) != 0u) return "!AHT20";
  if ((health & GUI_HEALTH_ENV_STALL) != 0u) return "!ENV";
  /* 【阶段 4.2】堆碎片放在**最后**判：不改变既有健康位的显示优先级
     （屏幕只显示一个短码，先命中的赢）。 */
  if ((health & GUI_HEALTH_HEAP_FRAG) != 0u) return "!HEAP";
  return "";
}

void gui_update_status(const gui_status_t *status) {
  if (status == NULL || s_wifi_icon == NULL) {
    return;
  }

  /* WiFi 图标节流键 = **等级**（0..3），未连接时记为 -1。
     🔴 不再用原始 RSSI：那会导致每 1 dB 抖动都重画一次（文本时代的既有行为）。 */
  const int32_t wifi_lvl =
      status->wifi_connected ? wifi_icon_level(status->rssi_dbm) : -1;
  /* 状态栏右侧的节流键 = NTP 授时标志（0/1）。原先是 IMU 采样率，
     采样率显示移到 ③ 页后，这里改判 time_valid。 */
  const int32_t ntp_ok = status->time_valid ? 1 : 0;
  /* 时间节流键 = hour*60+minute（-1 = 未同步）。
     【冒号秒闪】还要叠加**秒**：s_cache_sec 与 hhmm 一起构成时间通道的节流键。
     只按分钟节流的话，秒级变化到不了下面的绘制代码（初版就是这样漏掉秒闪的）。 */
  const int32_t hhmm = status->time_valid
                           ? ((int32_t)status->hour * 60 + status->minute)
                           : -1;
  const int32_t sec = status->time_valid ? (int32_t)status->second : -1;
  /* 日期节流键：把 年月日+星期 压成一个整数，任一变化都触发刷新。
     未同步（time_valid=false 或 status->year==0）时为 -1。 */
  const int32_t ymd =
      (status->time_valid && status->year != 0u)
          ? (int32_t)(((uint32_t)status->year * 10000u +
                       (uint32_t)status->month * 100u + status->day) *
                          10u +
                      status->weekday)
          : -1;

  if (wifi_lvl == s_cache_wifi_lvl && status->wifi_connected == s_cache_wifi &&
      ntp_ok == s_cache_rate && hhmm == s_cache_hhmm && ymd == s_cache_ymd &&
      sec == s_cache_sec &&
      (int32_t)status->imu_rate_hz == s_cache_imu_rate &&
      /* 【v2.1】③ 页右下 IMU 状态键：必须并入外层早退判据。
         ⚠️ IMU_DOWN 位单独变化时 sensor_health 也会变（子集关系），
            所以理论上这一项被上面那项覆盖；但仍显式列出 —— 一旦将来
            imu_state 改用别的判据（如只看 rate），漏掉这里就会变成
            "字永远刷不出来"的隐蔽 bug（见 gui_invalidate_caches 的警告）。 */
      (((status->sensor_health & GUI_HEALTH_IMU_DOWN) != 0u) ? 0 : 1) ==
          s_cache_imu_state &&
      (int32_t)status->sensor_health == s_cache_health) {
    return;
  }

  if (!gui_lock(100)) {
    ESP_LOGW(TAG, "LVGL 锁超时，丢弃本次状态更新");
    return;
  }

  /* ── 状态栏左侧：WiFi 信号图标 ──
   *  仅在"等级或连接态变化"时重画（节流键 wifi_lvl + wifi_connected）。
   *  未连接：全部暗色 + 红斜杠（level 传 0，实际被 connected=false 覆盖为全暗）。 */
  if (wifi_lvl != s_cache_wifi_lvl || status->wifi_connected != s_cache_wifi) {
    wifi_icon_draw(status->wifi_connected ? wifi_lvl : 0,
                   status->wifi_connected);
    s_cache_wifi_lvl = wifi_lvl;
    s_cache_wifi = status->wifi_connected;
  }
  /* ── 状态栏右侧：NTP 授时状态 ──
   *
   *  🔴 判据是 `status->time_valid`（**系统时间已被 NTP 授时**），
   *     不是 `status->wifi_connected`。两者不等价：WiFi 关联成功 ≠ 时间已同步，
   *     中间还隔着 DHCP / DNS / SNTP 请求往返，通常有 1~3 秒（DNS 慢时更久）。
   *     用户语义是"NTP 有没有连上" ⇒ 对应"时间是否已同步" ⇒ 只有 time_valid 准确。
   *
   *  已授时："NTP OK"（亮绿 C_SENSOR_GREEN）—— 与七段时间大字、温湿度读数同一亮绿；
   *  未授时："NTP WAIT"（红 C_ALERT）。
   *  ⚠️ 节流键 s_cache_rate 的语义已从「IMU 采样率」变为「NTP 已授时标志」，
   *     变量名保留是为了不动 gui_invalidate_caches 的清理列表（改名须同步三处，
   *     收益为零）。判据用的 ntp_ok 在函数开头已算好，与提前返回处同源。 */
  if (ntp_ok != s_cache_rate) {
    lv_label_set_text(s_lbl_clock, status->time_valid ? "NTP OK" : "NTP WAIT");
    lv_obj_set_style_text_color(s_lbl_clock,
                                status->time_valid ? C_SENSOR_GREEN : C_ALERT,
                                LV_PART_MAIN);
    s_cache_rate = ntp_ok;
  }

  /* 共用文本缓冲：③ 页 IMU 采样率 / ② 页中文日期（原 WiFi 文本已改为图标，
     不再占用本缓冲，但后两处仍需要它 ⇒ 声明保留）。 */
  char text[40];

  /* ── ③ 页表盘下方：IMU 采样率 ──
   *
   *  用户要求"把 IMU 采样率放到第三页"⇒ 从 ② 页状态栏迁到这里。
   *  ⚠️ 采样率只由**③ 页的标签**承载（② 页状态栏右侧已改为 NTP 状态），
   *     但本函数对两页都会执行（gui_update_status 与当前显示页无关，所有页面
   *     的对象都在同一 LVGL 活动树里），所以这里只判 s_lbl_imu_rate != NULL。
   *  ⚠️ 节流键复用 s_cache_rate 是**不行的**（它现在是 NTP 标志）⇒ 单开
   *     s_cache_imu_rate。数值由 main.c 的 imu_rate_hz 提供（20Hz 满速 / 退避时更低）。
   *  ⚠️ 未就绪（rate<=0）显示 "IMU --Hz"。颜色**恒为亮绿**（v2.1 用户要求），
   *     不再随就绪状态变灰 —— 未就绪时 "--Hz" 本身已表达"还没数"。
   *     ⚠️ 因此本标签的节流只判**数值**变化，颜色不再参与判据。 */
  const int32_t imu_rate = status->imu_rate_hz;
  if (imu_rate != s_cache_imu_rate && s_lbl_imu_rate != NULL) {
    if (imu_rate > 0) {
      snprintf(text, sizeof(text), "IMU %dHz", (int)imu_rate);
      lv_label_set_text(s_lbl_imu_rate, text);
    } else {
      lv_label_set_text(s_lbl_imu_rate, "IMU --Hz");
    }
    /* 颜色在建屏时已固定为 C_SENSOR_GREEN（v2.1 用户要求）；这里不再每秒重设
       （lv_obj_set_style_text_color 无条件失效，见 gui_lora.c 顶部注释）。 */
    s_cache_imu_rate = imu_rate;
  }

  /* ── ③ 页右上角：IMU 状态文本（v2.1 新增）──
   *
   *  判据 = `sensor_health & GUI_HEALTH_IMU_DOWN`（IMU 读取失败 / FIFO 停摆）。
   *  ⚠️ OVERRUN 不算失败（瞬时可恢复事件，且已有左上角 "!OVF" 独立通道）。
   *  颜色：正常 C_SENSOR_GREEN（亮绿），失败 C_ALERT（红）—— 与用户指定的
   *  "IMU OK 亮绿 / IMU OFF 红"一致，也与 ② 页 NTP 状态同一套语义。
   *  节流：单一整型键 s_cache_imu_state（-1 未刷新 / 0 OFF / 1 OK），
   *        **文本与颜色同源同键** ⇒ 不会出现"字改了色没改"的中间态。 */
  const int32_t imu_ok =
      ((status->sensor_health & GUI_HEALTH_IMU_DOWN) == 0u) ? 1 : 0;
  if (imu_ok != s_cache_imu_state && s_lbl_imu_state != NULL) {
    lv_label_set_text(s_lbl_imu_state, imu_ok ? "IMU OK" : "IMU OFF");
    lv_obj_set_style_text_color(s_lbl_imu_state,
                                imu_ok ? C_SENSOR_GREEN : C_ALERT, LV_PART_MAIN);
    s_cache_imu_state = imu_ok;
  }

  /* ── ② 页桌面时钟：中文日期行 + 七段 HH:MM 大字 ── */
  if (ymd != s_cache_ymd && s_lbl_date != NULL) {
    if (ymd == -1) {
      lv_label_set_text(s_lbl_date, "----年--月--日 --");
    } else {
      /* 星期映射：tm_wday 0..6 = 日/一/二/三/四/五/六 */
      static const char *const wd[7] = {"日", "一", "二", "三",
                                        "四", "五", "六"};
      const uint8_t w = (status->weekday <= 6u) ? status->weekday : 0u;
      snprintf(text, sizeof(text), "%04u年-%02u月-%02u日 星期%s",
               (unsigned)status->year, (unsigned)status->month,
               (unsigned)status->day, wd[w]);
      lv_label_set_text(s_lbl_date, text);
      lv_obj_set_style_text_color(s_lbl_date, C_TEXT, LV_PART_MAIN);
    }
    s_cache_ymd = ymd;
  }
  /* ── ② 页桌面时钟：七段 HH:MM 大字（含冒号秒闪 + 墨迹居中修正） ──
   *
   *  🔴 冒号秒闪：**用空格替换冒号**（DSEG 字体内建的闪烁机制），
   *     而不是给整串换颜色。理由见下方长注释 —— 这是"只有 ':' 闪"的唯一正确实现。
   *
   *  🔴 两条独立的变化通道，别混：
   *    ① 文本通道（分钟变化 / 冒号相位翻转）⇒ 重设**文本**
   *    ② 位置通道（文本变化后）            ⇒ 重算**墨迹平移**
   *  合并成一条的话，每分钟才刷一次的节流会把秒级事件吃掉（初版 bug）。
   *
   *  ── 为什么是"空格替换冒号"而不是"换颜色" ──
   *
   *  v1.3 的实现是整串在亮绿/深绿之间切换（因为 LVGL 9.6 的 lv_label **没有
   *  per-char 样式机制**，无法只给冒号染色）。用户看到的效果是**整个数字一起闪**，
   *  这不符合"只有中间 ':' 每秒闪烁"的需求 ⇒ v1.4 改为正确的做法。
   *
   *  DSEG 字体作者把**冒号 U+003A 与空格 U+0020 设计成等宽**
   *  （TTF 实测：两者 hmtx.advanceWidth 都是 200/1000 upm；
   *    lv_font_conv 产物里两者 .adv_w 都是 **205**），
   *  就是为了让使用者**在这两个字符之间切换来实现冒号闪烁** —— 这是字体内建的
   *  官方用法（见 DSEG 项目文档"冒号闪烁效果"一节）。
   *
   *  好处（相对 v1.3 的整串换色）：
   *    · **只有冒号区域变化**，数字完全不动、不变色 ⇒ 精确命中需求；
   *    · 两者 advance 相等 ⇒ 整串**总宽零变化**、字符位置零位移 ⇒ 不会跳位；
   *    · 不需要拆标签 / 不需要改动版面骨架 ⇒ 零布局风险；
   *    · 文本只在秒边界重设一次（1 Hz），开销与 v1.3 同级。
   *
   *  ⚠️ 前提（改字体时必须守住）：**字库必须包含空格 U+0020**。
   *     v1.3 及更早的 64 号字库只含 `0123456789:.-`（码点 45..58），
   *     **不含空格** ⇒ 直接写空格会拿到字形 id 0（无位图 + adv_w=0），
   *     那整串宽度会变、必然跳位。v1.4 已重新生成字库把空格纳入
   *     （生成命令的 --symbols 里加了空格，见 tools/字体构造手册.md §8.1/§8.2）。
   *     自检：grep 'range_start = 32' main/fonts/lv_font_dseg7_69.c 必须有命中。
   */
  if ((hhmm != s_cache_hhmm || sec != s_cache_sec) &&
      s_lbl_time_big != NULL) {
    const bool hhmm_changed = (hhmm != s_cache_hhmm);

    /* 冒号可见性：偶数秒显示 / 奇数秒隐藏（1 Hz，与钟表秒针同相）。
       未授时时（time_valid=false）**始终显示** —— 闪一个不存在的秒会在视觉上
       暗示"时间在走"，与 "--:--" 的语义冲突。 */
    const bool colon_on = status->time_valid ? ((status->second & 1u) == 0u) : true;

    char time_text[8];
    if (hhmm_changed) {
      if (status->time_valid) {
        snprintf(time_text, sizeof(time_text), "%02u:%02u",
                 (unsigned)status->hour, (unsigned)status->minute);
      } else {
        /* 未授时占位符：冒号位也按 colon_on 处理，保持与真实时间同一套字形规则 */
        snprintf(time_text, sizeof(time_text), "--:--");
      }
    } else {
      /* 只有秒在变：文本的"数字部分"没变，但冒号相位可能翻转。
         重新取当前文本（含上一拍的冒号/空格状态）作为基底。 */
      const char *cur = lv_label_get_text(s_lbl_time_big);
      snprintf(time_text, sizeof(time_text), "%s", (cur != NULL) ? cur : "--:--");
    }

    /* 把冒号位替换成空格（隐藏）或还原成冒号（显示）。
       下标 2 是 "HH:MM" 里冒号的固定位置；"--:--" 同样是下标 2。 */
    if (time_text[2] == ':' || time_text[2] == ' ') {
      time_text[2] = colon_on ? ':' : ' ';
    }

    clock_time_write(s_lbl_time_big, time_text);
    /* 墨迹居中修正：首位是 '1' 时整串右偏 16.4px，按当前文本实时补平移。
       必须用刚写入的 time_text（而非 status->hour 推断），
       这样未同步的 "--:--" 也走同一条路径、不会算错。
       ⚠️ 空格与冒号 adv_w 相同 ⇒ 冒号相位翻转**不会改变** offset，
          但这里仍然每次都重算：代价可忽略，且避免"依赖等宽假设"的隐式耦合
          （万一将来换字体，等宽假设不成立时这里仍是对的）。 */
    clock_time_apply_ink_fix(s_lbl_time_big, time_text);

    if (hhmm_changed) {
      s_cache_hhmm = hhmm;
    }
    /* 🔴 存归一化后的 sec（未授时为 -1），与函数入口早退判据里的 sec 同源；
       原先存 status->second，未授时两值永不相等 ⇒ 外层早退恒不成立，
       每秒都会白取一次 LVGL 锁并走完整条比对链。 */
    s_cache_sec = sec;
  }
  /* 开机时长（原在气压卡内右侧）按用户要求不再显示：
     气压卡整体已从 ② 页移除，时长信息仍在串口日志里。 */

  /* 【P1-4】传感器健康位：只在**变化**时动标签（已在节流键里）。
     健康（0）时两处都置空串 ⇒ 标签宽度 0 ⇒ 布局与接入前完全一致。
     ③ 页的短码（"故障时才浮现"）也走这条路径：健康时是空串 ⇒ 不可见。 */
  if ((int32_t)status->sensor_health != s_cache_health) {
    if (s_lbl_health != NULL) {
      lv_label_set_text(s_lbl_health, status->sensor_health ? "!" : "");
    }
    if (s_lbl_health_big != NULL) {
      lv_label_set_text(s_lbl_health_big, gui_health_token(status->sensor_health));
    }
    s_cache_health = (int32_t)status->sensor_health;
  }

  lvgl_port_unlock();
}

/* ══════════ 初始化引导页（进度上报 / 切页） ══════════ */

/** 清空全部节流缓存：切页后第一帧按当前真实值整屏重画，避免残留引导页内容。
    注意要与 gui_update_* 里用到的节流键**一一对应**：删了变量的键也必须删，
    否则会出现"某个值永远刷不出来"（缓存初值恰好等于真实值）的隐蔽 bug。 */
static void gui_invalidate_caches(void) {
  s_cache_dial_roll20 = INT32_MIN;
  s_cache_dial_pitch20 = INT32_MIN;
  s_cache_dial_valid = -1;
  s_cache_wifi_lvl = -1; /* WiFi 图标等级（原 s_cache_rssi 已随文本移除而改名） */
  s_cache_temp10 = INT32_MIN;
  s_cache_hum10 = INT32_MIN;
  s_cache_rate = -1;
  s_cache_imu_rate = INT32_MIN; /* 【UI 重构 v2】③ 页采样率：切页回来必重刷一次 */
  s_cache_imu_state = -1; /* 【v2.1】③ 页右上角 IMU 状态：同上，必须一起清 */
  s_cache_hhmm = -1;
  s_cache_sec = -1; /* 【冒号秒闪】必须一起清：否则切页回来时冒号明暗可能停在旧相位 */
  s_cache_ymd = -1;
  s_cache_health = -1; /* 【P1-4】清掉健康位节流缓存，进主界面后必刷一次 */
}



void gui_boot_finish(void) {
  if (s_scr_main == NULL || !gui_boot_active()) {
    return; /* 幂等：非 GUI 主线（无主页面）或已切页 */
  }
  if (!gui_lock(1000)) {
    ESP_LOGW(TAG, "LVGL 锁超时，引导页未能切换");
    return;
  }
  gui_invalidate_caches();
  /* 【P0-2】引导结束必然回到主界面：把页面状态与表盘归属一并复位，
     避免"引导期间被切到 ③"这类异常状态残留。 */
  s_page = GUI_PAGE_MAIN;
  gui_attitude_place_dial();
  /* auto_del = false：s_scr_boot 留在内存（几 KB），避免引入延时删除的复杂度 */
  lv_screen_load_anim(s_scr_main, LV_SCREEN_LOAD_ANIM_FADE_IN, 250, 0, false);
  lv_obj_invalidate(s_scr_main); /* 主页面整屏重画一次，确保无残留 */
  gui_boot_ui_set_active(false);
  ESP_LOGI(TAG, "引导页结束：已切入姿态仪主界面");
  lvgl_port_unlock();
}


/* ══════════════════════════════════════════════════════════════════════════
   【P0-2】页面切换：② 主界面 ↔ ③ 姿态仪全屏页
   ══════════════════════════════════════════════════════════════════════════ */

/* 【UI 重构】③ 页只剩表盘：原来的 gui_attitude_big_refresh()（三行 R/P/Y 大
   字刷新）随三行大字一起删除 —— 表盘刷新由 gui_update_attitude() 负责，切页
   时表盘自带当前帧（画布内容不随页面切换丢失），无需额外补帧。 */

static void gui_attitude_place_dial(void) {
  if (s_dial_case == NULL) {
    return;
  }
  if (s_page == GUI_PAGE_ATTITUDE) {
    /* 【UI 重构】迁到 ③：表盘 228x228 铺满，上下各余 (320-228)/2 = 46px，
       视觉居中。用 LV_ALIGN_TOP_MID + ATTITUDE_DIAL_TOP 而非 LV_ALIGN_CENTER：
       与 ② 页同一套对齐基准，切页时表盘只发生平移，不会因对齐方式不同而抖动。 */
    lv_obj_set_parent(s_dial_case, s_scr_attitude);
    lv_obj_align(s_dial_case, LV_ALIGN_TOP_MID, 0, ATTITUDE_DIAL_TOP);
    /* 解除 ② 页期间的隐藏（见下方 else 分支注释）：③ 页必须可见。 */
    lv_obj_set_hidden(s_dial_case, false);
    /* ③ 页只有表盘一个可见子对象 ⇒ 提到最前，保证压在最底层（未来若给 ③ 页
       加别的叠加元素，表盘仍在它们之下，符合"表盘是背景"的直觉）。 */
    lv_obj_move_to_index(s_dial_case, 0);
  } else {
    /* 迁回 ②：② 页是桌面时钟，**表盘不属于这一页**。
       🔴 关键：lv_obj_set_parent() 会把对象**追加为父对象的最后一个子对象**，
       而 LVGL 按子对象索引从 0 起绘制（索引越大越靠上）。若只是迁回而不调整
       顺序，表盘就会盖住整块时钟界面 —— 这正是"页③表盘盖住页②"的根因。
       ② 页的表盘必须退到**最底层**（索引 0），且应位于状态栏之下；
       但仅靠索引 0 仍会盖住同为兄弟的屏幕背景，所以这里进一步把它
       **隐藏**：② 页完全不需要表盘参与渲染（省掉 220x220 画布的每帧合成）。
       gui_create_dial() 创建时它是 root 的第一个子对象（索引 0）且默认可见，
       当时 ② 页还没有时钟元素，所以旧版看不出问题；现在必须显式隐藏。 */
    lv_obj_set_parent(s_dial_case, s_scr_main);
    lv_obj_align(s_dial_case, LV_ALIGN_TOP_MID, 0, DIAL_TOP);
    lv_obj_set_hidden(s_dial_case, true);
  }
}

void gui_page_show(gui_page_t page) {
  if (s_scr_main == NULL || s_scr_attitude == NULL) {
    return; /* 非 GUI 主线（LCD 未起），无页面可切 */
  }
  if (page >= GUI_PAGE_COUNT) {
    return; /* 非法页：含默认构建下请求 EC11 屏的场景 */
  }
#if APP_EC11_TEST
  /* 测试屏创建失败（例如 LVGL 初始化异常）时，拒绝切入空屏 */
  if (page == GUI_PAGE_EC11 && s_scr_ec11 == NULL) {
    ESP_LOGW(TAG, "EC11 测试屏不存在，忽略切页请求");
    return;
  }
#else
  if (page == GUI_PAGE_EC11) {
    return; /* 默认构建没有这张屏 */
  }
#endif
  if (page == GUI_PAGE_LORA && s_scr_lora == NULL) {
    ESP_LOGW(TAG, "④ LoRa 信息屏未启用，忽略切页请求");
    return;
  }
  if (gui_boot_active()) {
    return; /* 引导页期间不允许切页：切走会把初始化进度藏起来 */
  }
  if (page == s_page) {
    return; /* 幂等：重复请求同一页面不应触发整屏重画 */
  }
  if (!gui_lock(100)) {
    ESP_LOGW(TAG, "LVGL 锁超时，切页未生效");
    return;
  }
  s_page = page;
  /* EC11 页不是姿态页 ⇒ 表盘由 else 分支迁回主界面并隐藏，不会出现在测试屏上 */
  gui_attitude_place_dial();
  lv_obj_t *dst = (page == GUI_PAGE_ATTITUDE) ? s_scr_attitude : s_scr_main;
#if APP_EC11_TEST
  if (page == GUI_PAGE_EC11) {
    dst = s_scr_ec11;
  }
#endif
  if (page == GUI_PAGE_LORA) {
    dst = s_scr_lora;
  }
  lv_screen_load(dst);
  lv_obj_invalidate(dst); /* 整屏重画一次，避免迁移后残留 */
#if APP_EC11_TEST
  if (page == GUI_PAGE_EC11) {
    gui_ec11_on_show(); /* 作废节流缓存 ⇒ 进屏首帧必定刷出最新读数 */
  }
#endif
  if (page == GUI_PAGE_LORA) {
    gui_lora_on_show(); /* 同上：进屏首帧必定刷出最新回显 */
  }
  lvgl_port_unlock();

  const char *page_name = "主界面";
  if (page == GUI_PAGE_ATTITUDE) {
    page_name = "姿态仪全屏页";
  }
#if APP_EC11_TEST
  if (page == GUI_PAGE_EC11) {
    page_name = "③ EC11 测试屏";
  }
#endif
  if (page == GUI_PAGE_LORA) {
    page_name = "④ LoRa 信息屏";
  }
  ESP_LOGI(TAG, "切页 → %s", page_name);
}

gui_page_t gui_page_toggle(void) {
#if APP_EC11_TEST
  if (s_page == GUI_PAGE_EC11) {
    gui_page_show(GUI_PAGE_MAIN);
    return s_page;
  }
#endif
  /* ④ 页单击退出回主界面（与 ③ EC11 页一致），不参与 ②↔③ 的往复。 */
  if (s_page == GUI_PAGE_LORA) {
    gui_page_show(GUI_PAGE_MAIN);
    return s_page;
  }
  gui_page_show((s_page == GUI_PAGE_ATTITUDE) ? GUI_PAGE_MAIN
                                              : GUI_PAGE_ATTITUDE);
  return s_page;
}

gui_page_t gui_page_get(void) { return s_page; }
