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

/** 状态栏数据。 */
typedef struct {
    int rssi_dbm;         /* WiFi RSSI，WiFi 未连接时忽略 */
    bool wifi_connected;
    uint32_t uptime_s;
    int imu_rate_hz;      /* 实测 IMU 采样率 */
    bool time_valid;      /* NTP 时间是否已同步（false → 右上角显示 --:--） */
    uint8_t hour;         /* 北京时间 0..23（CST-8） */
    uint8_t minute;       /* 0..59 */
} gui_status_t;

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

#ifdef __cplusplus
}
#endif

#endif /* GUI_H */
