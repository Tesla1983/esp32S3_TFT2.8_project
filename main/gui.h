/**
 * @file gui.h
 * @brief LVGL 9.5 陀螺仪姿态仪主界面
 *
 * 职责：
 *   - 初始化 LVGL port（lvgl_port_init + lvgl_port_add_disp），接管 lcd.c
 *     已建好的 panel_io / panel（与 lcd_test_* 互斥：LVGL 会覆盖 panel IO 的
 *     on_color_trans_done 回调）。
 *   - 构建并维护单一主页面：状态栏 + 姿态表盘 + 角度行 + AHT20/BMP280 数据卡
 *     + 陀螺仪行。
 *   - 对外提供线程安全的更新接口（内部自行 lvgl_port_lock/unlock），调用方
 *     （sensor_display_task 等）不需要了解 LVGL。
 *
 * 设计约定（详见 AGENT/gui_plan.md）：
 *   - 屏幕 240x320 竖屏、RGB565；绘制缓冲 = LCD_H_RES * LCD_DRAW_BUFF_LINES，
 *     必须与 lcd.c 的 SPI max_transfer_sz 保持一致。
 *   - 界面文本只用 ASCII + Montserrat 字体（工程未安装中文字库）。
 *   - 浮点格式化统一走 libc snprintf 写入栈上缓冲（LVGL 的
 *     LV_USE_BUILTIN_SPRINTF 不支持 %f）。
 */
#ifndef GUI_H
#define GUI_H

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 姿态数据：角度(deg)、角速度(dps)、加速度(g)。 */
typedef struct {
    float roll_deg;
    float pitch_deg;
    float yaw_deg;   /* 6 轴积分，无磁力计会缓慢漂移 */
    float accel_x_g;
    float accel_y_g;
    float accel_z_g;
    bool valid;      /* false = 本帧未取到有效数据，界面显示 -- */
} gui_attitude_t;

/** 角速度数据（dps），用于陀螺仪行。 */
typedef struct {
    float gyro_x_dps;
    float gyro_y_dps;
    float gyro_z_dps;
    bool valid;
} gui_gyro_t;

/** 环境数据：AHT20 + BMP280。 */
typedef struct {
    float temperature_c;
    float humidity_pct;
    float pressure_kpa;
    bool temperature_valid;
    bool pressure_valid;
} gui_env_t;

/* ══════════ 【P1-4】传感器健康位 ══════════
   解决 R6 / §3.5-3 的原始诉求：「传感器侧的静默降级虽然避免了崩溃，
   但降级状态没有上报到任何可观测的地方（除引导页一次性文字），
   主界面只能靠卡片数值不更新间接判断。」

   语义：位为 1 = 该子系统**当前处于降级/故障**；全部为 0 = 正常。
   ⚠️ 关键设计取舍：**健康位为 0 时界面不渲染任何附加元素**
      （标记标签的文本置空 ⇒ 宽度为 0），因此正常路径的布局与
      接入前**逐像素一致**，不存在"为了加观测而改了已验收界面"的风险。
      §3.5-3 原计划叫 `gui_set_sensor_health()`（独立接口），这里改为
      随 `gui_status_t` 一起传递 —— 少一条接口，且同一次刷新内的各字段
      天然一致（不会出现"RSSI 是这一秒的、健康位是上一秒的"）。 */
#define GUI_HEALTH_IMU_DOWN (1u << 0)    /**< IMU 读取失败/FIFO 停摆（姿态心跳停滞） */
#define GUI_HEALTH_IMU_OVERRUN (1u << 1) /**< 本秒内 FIFO 发生溢出（批读跟不上） */
#define GUI_HEALTH_BMP280_DOWN (1u << 2) /**< BMP280 不存在/无应答 */
#define GUI_HEALTH_AHT20_DOWN (1u << 3)  /**< AHT20 不存在/无应答 */
#define GUI_HEALTH_ENV_STALL (1u << 4)   /**< 环境量心跳停滞（AHT20 或 BMP280 任一不出数） */
#define GUI_HEALTH_HEAP_FRAG (1u << 5)   /**< 【阶段 4.2】内部堆碎片化（连续块跌破阈值） */

/** 状态栏数据。 */
typedef struct {
    int rssi_dbm;         /* WiFi RSSI，WiFi 未连接时忽略 */
    bool wifi_connected;
    uint32_t uptime_s;
    int imu_rate_hz;      /* 实测 IMU 采样率 */
    bool time_valid;      /* NTP 时间是否已同步（false → 时间/日期显示占位符） */
    uint8_t hour;         /* 北京时间 0..23（CST-8） */
    uint8_t minute;       /* 0..59 */
    /* 【冒号秒闪】② 页时钟的秒（0..59）。time_valid=false 时无意义。
       用途只有一个：让 gui_update_status() 能分辨"这一拍跨过了秒边界"，
       从而按奇偶秒切换冒号可见性（见 gui_update_status 的 s_cache_sec）。
       ⚠️ 本字段**只服务于视觉**，不参与任何时间判据 —— 真正的授时有效性
          仍由 hour/minute 所在的 time_sync 链路决定（time_valid）。 */
    uint8_t second;       /* 0..59 */
    uint16_t year;        /* 公历年（如 2026），time_valid=false 时无效 */
    uint8_t month;        /* 1..12 */
    uint8_t day;          /* 1..31 */
    uint8_t weekday;      /* 0..6，0 = 星期日 */
    uint8_t sensor_health;/* 【P1-4】传感器健康位（GUI_HEALTH_*）；0 = 全部正常 */
} gui_status_t;

/* ══════════ 【第四梯队 · R5-3】LVGL 锁竞争统计 ══════════
   R5 第 3 条（"锁竞争路径未做延迟上界分析"）此前判为**无观测手段可量化**，
   故"先补判据再决定动不动" —— 本接口就是那个判据。

   语义：
     · `max_us`   = **自上次调用以来**的最大取锁等待（读走即清零，供 1 Hz 判读）
     · `worst_us` = **本次开机以来**的最大取锁等待（永不清零 ⇒ 回答"有没有上界"）
     · `count` / `timeouts` = 累计取锁次数 / 取锁超时次数（只增）
   四个出参都是只读快照，任一可传 NULL。 */
void gui_lock_stats(uint32_t *max_us, uint32_t *worst_us, uint32_t *count,
                    uint32_t *timeouts);

/**
 * @brief 初始化 LVGL port 与主界面（必须在 lcd_init() 之后、且不再调用 lcd_test_*）
 * @return ESP_OK 成功；ESP_ERR_INVALID_STATE = LCD 未初始化；其他为失败
 */
esp_err_t gui_init(void);

/** @brief 更新姿态表盘/角度行（建议 20Hz 调用，内部做变化节流） */
void gui_update_attitude(const gui_attitude_t *attitude);

/** @brief 更新陀螺仪行（建议与 attitude 同频调用） */
void gui_update_gyro(const gui_gyro_t *gyro);

/** @brief 更新环境数据卡（建议 1Hz 调用） */
void gui_update_env(const gui_env_t *env);

/** @brief 更新状态栏与底部信息（建议 1Hz 调用） */
void gui_update_status(const gui_status_t *status);

/**
 * @brief 更新初始化引导页进度（可在任意任务里调用，内部自带节流与 LVGL 锁）
 * @param percent 0..100（>100 按 100 处理）
 * @param status  阶段文案（NULL = 只推进度不改文案），中文、建议 ≤ 10 个全角字符
 *                （18 号中文居中显示；字数再长会贴到屏幕两侧）
 *
 * 🔴 契约：进度条**单调不减** —— 比当前显示值更小的 percent 只更新阶段文案，
 *    不会让进度回退（进度条语义上永不后退）。因此多任务各自上报是安全的，
 *    但**调用方仍应统一值口径**（见 boot_flow.c 的 boot_push_progress()：
 *    多值源交替写入虽然不再倒退，却会让条走走停停）。
 */
void gui_boot_progress(uint8_t percent, const char *status);

/**
 * @brief 往引导页的初始化日志列表追加一行（可在任意任务里调用）
 * @param text 单行文本，中文、建议 ≤ 11 个全角字符（18 号字一行约 12 个全角）；
 *             NULL = 忽略
 * @param ok   true = 该器件/任务初始化成功（行尾追加绿色 ✅）
 *             false = 失败/不可用（整行用告警红显示）
 *
 * 列表是终端式滚动：新行追加到底部并滚入视野，旧行整体上移但**不被覆盖**
 * （超过上限才丢弃最老一行）。与 gui_boot_progress() 的分工：进度条 + 阶段
 * 文案只反映"正在做什么"，这里留下不会被覆盖的初始化结论。
 * 引导页未启用或已切页时调用无副作用（直接丢弃）。
 *
 * 注：样式 = 浅色卡片（0xF4F6F8）+ 18 号黑色中文 + 行尾绿色对勾；
 *     中文字形来自 main/fonts/lv_font_boot_cjk_18.c（tools/make_boot_font.py
 *     生成，字体里同时含 FontAwesome 的 LV_SYMBOL_OK(0xF00C) 对勾字形，
 *     所以行尾 ✅ 与中文同一个字体，靠 recolor 单独染绿）。
 *     main.c 的 boot_log_line() 会把同一份文案同时打到串口（TAG = "BOOT"）。
 */
void gui_boot_log(const char *text, bool ok);

/**
 * @brief 结束引导页：清掉全部节流缓存并淡入姿态仪主界面（幂等）
 */
void gui_boot_finish(void);

/** @return true = 当前显示的还是引导页（false = 已在主界面 / 被禁用） */
bool gui_boot_active(void);

/* ── 页面切换（按键翻页用）────────────────────────────────────────────
   引导页不算可交互屏（上电进度，自动切走、不可手动进入）。
   可交互页共 4 个（2026-11-14 新增第 4 页）：
     ② 主界面        —— 状态栏 + 桌面时钟 + 温湿度卡（GUI_PAGE_MAIN）
     ③ 姿态仪全屏页  —— 只放大显示姿态仪本身（GUI_PAGE_ATTITUDE）
     ③ EC11 测试屏   —— 旋转方向 / 计数 / 按键状态 / 测试状态
                          （GUI_PAGE_EC11，仅 APP_EC11_TEST=1 时创建）
     ④ LoRa 信息屏   —— UART1 链路状态 / AT 握手计数 / 原始 HEX+ASCII 回显
                          （GUI_PAGE_LORA，仅 APP_LORA_TEST=1 时创建）

   ②↔③姿态页：默认与 EC11 测试构建都由外接按键模块（GPIO4）单击切换；
   EC11 测试构建额外由 EC11 自带 SW（GPIO6）的短按 / 长按驱动切页，
   事件在 sensor_app.c 主循环里消费。EC11 的 A/B 相为 GPIO5 / GPIO15，
   与 GPIO4 互不冲突，外接按钮始终可用（button_ctl 两种构建都初始化）。
   ④ LoRa 信息屏：GPIO4 **双击**进 / 出（该事件原先只打日志、无动作），
   单击语义保持 ②↔③ 不变 ⇒ 不破坏已验收的翻页手感。

   🔴 2026-11-13 起 EC11 采集层（ec11_probe.c）与 LVGL encoder 输入设备
   （ec11_indev.c）**无条件常驻**，APP_EC11_TEST 只控制「③ 测试屏 +
   SW 切屏入口」；常驻服务用空焦点组 ⇒ 现有 UI 零副作用。
   详见 docs/ec11-常驻输入服务.md、docs/ec11-屏幕测试与按键入口.md。
   引导页显示期间调用这些接口**无副作用**（直接忽略）。 */

/** 页面标识 */
typedef enum {
    GUI_PAGE_MAIN = 0,  /**< ② 主界面（含全部传感器信息） */
    GUI_PAGE_ATTITUDE,  /**< ③ 姿态仪全屏页（仅姿态，无其它传感器元素） */
    GUI_PAGE_EC11,      /**< ③ EC11 测试屏（可交互页第 3 屏，仅测试固件） */
    GUI_PAGE_LORA,      /**< ④ LoRa/MK20 信息屏（第 4 屏，仅 APP_LORA_TEST=1） */
    GUI_PAGE_COUNT,     /**< 页数上界，不用于显示 */
} gui_page_t;

/**
 * @brief 切换到指定页面（线程安全，内部加锁；幂等；引导页期间忽略）
 */
void gui_page_show(gui_page_t page);

/**
 * @brief 在「主界面 ↔ 姿态仪全屏页」之间切换（当前在 EC11 屏时回主界面）
 * @return 切换**之后**所处的页面（引导页期间返回引导页实际将要进入的页面，即 MAIN）
 */
gui_page_t gui_page_toggle(void);

/** @return 当前页面（引导页期间返回 GUI_PAGE_MAIN） */
gui_page_t gui_page_get(void);

#ifdef __cplusplus
}
#endif

#endif /* GUI_H */
