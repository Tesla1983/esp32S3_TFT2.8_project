/**
 * @file button_ctl.h
 * @brief 外接按键模块（GPIO4）的封装：初始化 + 事件订阅 + 事件转发。
 *
 * 设计目标（为什么要有这个组件）：
 *   1. **把按键从 main.c 里摘出来**：原实现 ~45 行堆在 app_main 末尾，
 *      与"建任务、起 GUI、跑引导页"混在一起，看代码时噪音大。
 *   2. **回调注入，不让本模块认识 GUI**：下一步要做"按键跳转第三页面"，
 *      若在回调里直接 include gui.h，就形成"按键模块 → GUI 模块"的
 *      反向依赖：将来 GUI 换代、或想把这套按键逻辑复用到别的项目，
 *      都会被拖住。所以这里只导出**语义化事件**，由调用方决定怎么响应。
 *   3. **把"回调运行在谁的线程里"这件事写明**：iot_button 有自己的内部
 *      任务，回调从中发起 —— 这是本项目最容易被忽略的并发前提，
 *      详见下方 §线程模型。
 *
 * ── §线程模型（使用前必读）─────────────────────────────────────────────
 * 本模块的事件回调（button_ctl_cb_t）在 **iot_button 组件的内部任务**
 * 上下文里被调用，**不是**你的 app_main / 主循环 / LVGL 任务。
 *
 * 因此回调里**禁止**做以下事情：
 *   · 耗时操作（阻塞 iot_button 内部任务 ⇒ 按键响应变迟钝、去抖失准）；
 *   · 任何阻塞调用（vTaskDelay / 等信号量 / I2C 读传感器）；
 *   · **直接调用 LVGL API** —— 本项目 LVGL 走 esp_lvgl_port，必须持
 *     LVGL 锁才能调；在别人的任务里裸调会踩线程安全问题（画面撕裂、
 *     断言、偶发死机，且极难复现）。
 *
 * 正确姿势：回调里**只做转发** —— 置一个 volatile 标志、或往队列里
 * 投一条事件，真正的动作（切页面、改 UI、写 NVS）放到主循环或
 * 专门的 LVGL 任务里做。本模块为此提供了 button_ctl_poll_event()，
 * 见下方说明。
 *
 * ── §事件投递语义（边沿 vs 状态，写完代码前必读）────────────────────────
 * 事件按性质分两类，**投递方式不同**，这不是实现细节，是 API 契约：
 *
 *   ① **边沿事件** —— 单击 / 双击 / 按下 / 抬起 / 按压结束 /
 *      长按开始 / 长按抬起。
 *      每次发生投一条队列消息：**保序、不合并、不丢**（队列深度 16）。
 *
 *   ② **状态事件** —— 长按保持（BUTTON_CTL_EVT_LONG_HOLD）。
 *      驱动侧按住期间**每 20 ms 重复触发一次（50 Hz）**，它是
 *      "此刻仍处于长按"这个**状态的刷新**，不是"又按了一下"。
 *      因此它**不进入队列**：驱动侧只累加计数，`button_ctl_poll_event()`
 *      在队列为空时把它**合并成一条**返回 ⇒ 投递频率最高 = 你的 poll 频率。
 *
 *   ⚠️ 由此推出两条使用约束：
 *     · **不可以**用 LONG_HOLD 的条数统计"长按了几下"或"保持了多少个周期"
 *       —— 条数取决于你 poll 得多快，不是事实量。判断"是否仍在长按"，
 *       看有没有返回这条事件即可。
 *     · 主循环**不要**写 `while (button_ctl_poll_event(...))` 的无界循环：
 *       长按期间每次调用都可能返回一条合并后的 LONG_HOLD。要么只取一条，
 *       要么用带次数的有界循环。
 *
 *   📌 为什么这么设计（实测踩过的坑，别再改回去）：
 *     把 50 Hz 的状态按"一条消息"塞进深度 16 的有界队列，而消费方
 *     （主循环 period = 50 ms，每拍一条 = 20 Hz）跟不上 ⇒ 净积压 30 条/s
 *     ⇒ 长按约 0.5 s 后队列必满。**更坏的是**：队列被过期的 HOLD 占满后，
 *     松手瞬间驱动的 `长按抬起 / 抬起 / 按压结束` 三条边沿事件会被
 *     `xQueueSend(...,0)` 全部丢掉 —— 一个没人要的状态事件，把真正
 *     有信息量的收尾事件挤掉了。详细推导见 button_ctl.c 的 s_hold_pulses。
 *
 * ── 关于长/短按阈值 ───────────────────────────────────────────────────
 * 默认值 BUTTON_CTL_LONG_PRESS_MS / BUTTON_CTL_SHORT_PRESS_MS 是**在
 * 实物开发板上实测调准的，不要随手改**。若某个调用方确有不同手感需求，
 * 用 button_ctl_cfg_t 覆盖，不要动默认值。
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "button_types.h" /* button_handle_t */
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ══════════════════════════════════════════════════════════════════════════
   默认配置
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 长按判定阈值（毫秒）。
 *
 * ⚠️ **1000 ms 是实物开发板实测调准的值，不要改。**
 * 传给 iot_button 的 button_config_t 时**必须显式填**：该结构体里
 * `long_press_time == 0` 表示"用驱动默认值 BUTTON_LONG_PRESS_TIME_MS"，
 * 不是"立即触发"也不是"沿用上次"。所以 0 是个有意义的值，不能省。
 */
#define BUTTON_CTL_LONG_PRESS_MS 1000

/**
 * @brief 短按判定阈值（毫秒）。
 *
 * ⚠️ **300 ms 是实物开发板实测调准的值，不要改。**
 * 与 long_press_time 同理，0 会被 iot_button 解读为"用默认值"，
 * 必须显式填 300。
 */
#define BUTTON_CTL_SHORT_PRESS_MS 300

/**
 * @brief 默认 GPIO（外接按键模块 KEY 接在 GPIO4；非板载器件）。
 *
 * 说明：ESP32-S3 的 GPIO4 是普通 IO，无 strapping / 无特殊限制。
 * 本项目另一处 GPIO 中断是 GPIO46（LSM6DS3 INT1），两者不冲突。
 *
 * ⚠️ 注意 GPIO 中断服务（gpio_install_isr_service）是**全局单例**，
 *    iot_button 的 gpio 驱动启用中断时会注册自己的 handler。
 *    main.c 里 FIFO 那段已用 ESP_ERR_INVALID_STATE 容忍"已被安装"，
 *    顺序上两边都安全（详见 main.c 对应注释），本模块不改变该前提。
 */
#define BUTTON_CTL_DEFAULT_GPIO 4

/* ══════════════════════════════════════════════════════════════════════════
   数据结构
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 语义化按键事件。
 *
 * 刻意**不复用 iot_button 的 button_event_t**，理由：
 *   · 让上层代码不依赖 iot_button 的头文件（换驱动时只改本模块一处）；
 *   · iot_button 的事件枚举会随版本增删，直接透传等于把版本耦合泄漏出去。
 * 映射关系见 button_ctl.c 的 map_event()。
 */
typedef enum {
    BUTTON_CTL_EVT_NONE = 0,   /**< 无事件（poll 未取到时的返回值，不来自硬件） */
    BUTTON_CTL_EVT_CLICK,      /**< 单击 */
    BUTTON_CTL_EVT_DOUBLE_CLICK, /**< 双击 */
    BUTTON_CTL_EVT_PRESS_DOWN, /**< 按下（去抖后） */
    BUTTON_CTL_EVT_PRESS_UP,   /**< 抬起 */
    BUTTON_CTL_EVT_PRESS_END,  /**< 一次按压流程结束 */
    BUTTON_CTL_EVT_LONG_START, /**< 长按开始（达到 long_press_time，**只在起始触发一次**） */
    /** 长按保持（**状态事件**：驱动侧每 20 ms 刷新一次，本模块合并投递，
        最高频率 = poll 频率。不可用于计数，见文件头 §事件投递语义） */
    BUTTON_CTL_EVT_LONG_HOLD,
    BUTTON_CTL_EVT_LONG_UP,    /**< 长按后抬起 */
} button_ctl_event_t;

/**
 * @brief 事件回调。
 *
 * ⚠️ 运行在 iot_button 内部任务上下文 —— 只做转发，禁止耗时/阻塞/LVGL
 *    直调，理由见文件头 §线程模型。
 *
 * @param evt       语义化事件（不会是 BUTTON_CTL_EVT_NONE）
 * @param user_data 初始化时透传的指针，可为 NULL
 */
typedef void (*button_ctl_cb_t)(button_ctl_event_t evt, void *user_data);

/**
 * @brief 初始化配置（可选用，不需要自定义时传 NULL 走默认）。
 *
 * 用法：只覆盖关心的字段，其余置 0 表示"用默认"。
 *   ⚠️ 注意 time 字段的 0 在这里是"用本模块默认值"（1000/300），
 *      而**不是**"用 iot_button 默认值" —— 本模块会在填 button_config_t
 *      之前把 0 替换成自己的默认常量。这样语义比 iot_button 更直观。
 */
typedef struct {
    int gpio_num;             /**< 0 = 用 BUTTON_CTL_DEFAULT_GPIO */
    uint16_t long_press_ms;   /**< 0 = 用 BUTTON_CTL_LONG_PRESS_MS (1000) */
    uint16_t short_press_ms;  /**< 0 = 用 BUTTON_CTL_SHORT_PRESS_MS (300) */
    bool active_level;        /**< 按下时的电平：1 = 高电平有效（外接 KEY 模块为 1） */
    /** 是否启用省电模式（light sleep 唤醒源）。
        本项目不睡眠，保持 false；置 true 会要求 GPIO 是合法唤醒源。 */
    bool enable_power_save;
} button_ctl_cfg_t;

/* ══════════════════════════════════════════════════════════════════════════
   对外 API
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 初始化按键：建 GPIO 设备 + 订阅全部事件 + 注册转发回调。
 *
 * 幂等：重复调用直接返回 ESP_OK（不会重复建设备、不会重复注册回调）。
 *
 * ⚠️ **失败时不会杀死调用者任务。** 本函数只返回错误码，由调用方决定
 *    如何处理（记日志 / 上引导页 / 继续跑）。原实现里在失败分支写
 *    `vTaskDelete(NULL)` 是错的 —— 那是"删除自己"，会静默跳过调用点
 *    之后的所有代码，详见 .c 文件里的说明。
 *
 * @param cfg       配置；传 NULL = 全部用默认（GPIO4 / 1000 / 300 / 高有效）
 * @param cb        事件回调；传 NULL 表示只初始化不订阅（几乎无用，但允许）
 * @param user_data 透传给 cb
 *
 * @return
 *   - ESP_OK                 成功（或已初始化过）
 *   - ESP_ERR_INVALID_ARG    参数非法
 *   - ESP_ERR_NO_MEM         驱动内部内存分配失败
 *   - ESP_ERR_INVALID_STATE  GPIO / 中断配置失败
 *   - 其它                   iot_button 透传的错误码
 */
esp_err_t button_ctl_init(const button_ctl_cfg_t *cfg, button_ctl_cb_t cb,
                          void *user_data);

/**
 * @brief 取一条待处理事件（**非阻塞**，供主循环调用）。
 *
 * 用途：不想在回调里做事时的推荐路径 ——
 *   · 回调（iot_button 任务）只往内部队列投递事件，该操作非阻塞；
 *   · 主循环每拍 button_ctl_poll_event(&evt)，在本任务里安全地
 *     做耗时/UI 操作。
 *
 * 这解决了 §线程模型 里"回调不能调 LVGL"的约束：
 * 将来做"按键跳转第三页面"，就在主循环里 switch(evt) 调 gui 的接口。
 *
 * 取事件的顺序：**先边沿、后状态** ——
 *   队列非空 ⇒ 返回队首边沿事件（保序）；
 *   队列为空 ⇒ 若"长按保持"有未取走的状态刷新，合并成一条返回。
 * 因此本函数**不是**"空队列才 false"：长按期间它会持续返回 LONG_HOLD。
 * 想一次处理完积压，请用**有界**循环（不要 `while(...)` 无界循环）。
 *
 * @param out_evt 输出事件；无事件时置 BUTTON_CTL_EVT_NONE（不写则忽略）
 * @return true = 取到一条事件；false = 队列空且无待取的状态刷新
 */
bool button_ctl_poll_event(button_ctl_event_t *out_evt);

/**
 * @brief 取底层 iot_button 句柄（高级用途：动态改阈值等）。
 *
 * @return 句柄；未初始化时返回 NULL。
 */
button_handle_t button_ctl_get_handle(void);

/**
 * @brief 事件名（日志用，便于统一文案）。
 *
 * @return 静态字符串，常量生命周期，可直接存指针。
 */
const char *button_ctl_event_name(button_ctl_event_t evt);

#ifdef __cplusplus
}
#endif
