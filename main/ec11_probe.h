#pragma once

/*
 * EC11 常驻输入服务 —— 数据采集与发布层（2026-11-13 起无条件参与构建）
 *
 * 职责（本树唯一的 EC11 驱动持有者）：
 *   · 创建并持有 ec11_handle_t，10 ms 单任务调用 ec11_poll() / get_count()；
 *     遵循 ec11.h 的并发约定：poll/start/stop/clear 全部串行在同一任务。
 *   · 聚合出「旋转方向 / 计数值 / 按键状态 / 当前测试状态」快照，供 GUI 读取；
 *   · 把 SW 的语义事件投进队列，交给 sensor_display_task 做切屏（不在
 *     poll 任务里直接碰 LVGL，避免锁竞争与回调上下文问题）。
 *   · 发布「待消费旋转步数」与「SW 电平」，由 ec11_indev 的 LVGL read_cb
 *     取走；消费者不限于 ③ 测试屏，任何页面/菜单都能用。
 *
 * 🔴 线程边界（见 ec11_indev.c）：read_cb 运行在 LVGL 任务且**已持 LVGL 锁**，
 *    因此 take_steps / sw_level 只能做一次短临界区的整数取值，
 *    绝不能在里面调驱动、取 LVGL 锁、分配内存或阻塞。
 *
 * 接线（2026-11-12 用户实测确认）：KEY(SW)=GPIO6  S1(A)=GPIO5  S2(B)=GPIO15  VCC=3.3V  GND=GND
 * 即 A=GPIO5 / B=GPIO15 / SW=GPIO6（用户中途把 S1/S2 两相反接 GPIO 对调，逻辑 S1=A/S2=B 不变）。
 * 详见 docs/ec11-屏幕测试与按键入口.md。
 */

#include <stdbool.h>
#include <stdint.h>

#include "ec11.h" /* ec11_event_t */

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    EC11_DIR_IDLE = 0,  /**< 600 ms 内无计数变化 */
    EC11_DIR_CW = 1,    /**< 计数值增加（顺时针，实物相反时置 invert_direction） */
    EC11_DIR_CCW = -1,  /**< 计数值减少（逆时针） */
} ec11_dir_t;

typedef enum {
    EC11_TEST_NO_DRIVER = 0, /**< ec11_create 失败或任务未起来 */
    EC11_TEST_WAIT,          /**< 三项检查都还没做 */
    EC11_TEST_RUNNING,       /**< 已完成 1~2 项 */
    EC11_TEST_PASS,          /**< 正转 / 反转 / 按键三项全通过 */
} ec11_test_state_t;

/** 输入路由：决定 SW 的「语义事件」由谁消费。
 *  LEGACY = 现有行为（sensor_display_task 消费队列做切屏/复位，LVGL 不接管按键）；
 *  LVGL   = 菜单页独占：read_cb 把 SW 电平映射成 LV_KEY_ENTER，
 *           sensor_display_task 跳过切屏，避免一次按键触发两个动作。
 *  默认 LEGACY ⇒ 对已验证的交互零可见变化。 */
typedef enum {
    EC11_ROUTE_LEGACY = 0,
    EC11_ROUTE_LVGL = 1,
} ec11_route_t;

/** 线程安全的只读快照（ec11_probe_get_snapshot 一次性拷出）。 */
typedef struct {
    int count;                 /**< PCNT 当前计数值，范围 -1000..+1000（越限硬件清零） */
    int delta;                 /**< 最近一次非零计数变化量 */
    ec11_dir_t dir;            /**< 当前方向 */
    bool pressed;              /**< SW 消抖后的按住状态 */
    ec11_event_t last_event;   /**< 最近一次 SW 语义事件 */
    uint32_t event_seq;        /**< 事件序号（自增，便于 UI 判断是否有新事件） */
    bool event_fresh;          /**< last_event 是否仍在 1.5 s 展示窗口内 */
    bool cw_ok;                /**< 已实测到正转 */
    bool ccw_ok;               /**< 已实测到反转 */
    bool sw_ok;                /**< 已实测到 SW 动作 */
    ec11_test_state_t state;   /**< 当前测试总状态 */
    bool driver_ready;         /**< 驱动与采集任务是否就绪 */
    uint8_t raw_g5;            /**< GPIO5  实时电平 0/1（诊断：接线核对用） */
    uint8_t raw_g6;            /**< GPIO6  实时电平 0/1 */
    uint8_t raw_g15;           /**< GPIO15 实时电平 0/1 */
} ec11_snapshot_t;

/** EC11 事件队列与大步丢弃可观测统计（2027-01-02 审计；只读快照）。
 *  event_drop_count>0 表示「事件已产生但消费端未及时取走」，可与
 *  「按键未触发」区分；step_drop_large_* 统计 |delta|>PROBE_MAX_STEP_DELTA(32)
 *  的毛刺/越限丢弃（2027-01-02 真人快旋实测后由 8 放宽至 32）。 */
typedef struct {
    uint32_t publish_count;          /**< 成功入队的 SW 语义事件数 */
    uint32_t drop_count;             /**< 队列满被丢弃的事件数 */
    uint32_t queue_depth;            /**< 当前队列深度（诊断近似值） */
    uint32_t queue_max_depth;        /**< 历史最大队列深度（上限 PROBE_EVT_QUEUE_LEN） */
    int64_t last_event_us;           /**< 最近一次成功发布的 esp_timer 时刻（0=从未） */
    uint32_t step_drop_large_count;  /**< |delta|>PROBE_MAX_STEP_DELTA 被丢弃的拍数 */
    uint32_t step_drop_large_abs_max;/**< 被丢弃的最大 |delta| */
} ec11_event_stats_t;

/** 由 main.c 在 app_main 里调用一次；失败降级不 abort。 */
void ec11_probe_start(void);

/** 拷出事件队列/大步丢弃统计（临界区一次结构体赋值；不在 ISR 中调用）。 */
void ec11_probe_get_event_stats(ec11_event_stats_t *out);

/** 拷出当前快照（临界区内一次结构体赋值；供普通任务调用，本项目固定由
 *  sensor_display_task 使用；不要在 ISR 里调用）。 */
void ec11_probe_get_snapshot(ec11_snapshot_t *out);

/** 取出一条待处理的 SW 语义事件；无事件返回 false（非阻塞）。 */
bool ec11_probe_poll_event(ec11_event_t *out_evt);

/** 请求复位：计数清零 + 三项检查清零。实际动作在 poll 任务里兑现。 */
void ec11_probe_reset(void);

/** SW 事件的 ASCII 短名，供屏幕与串口共用。 */
const char *ec11_probe_event_name(ec11_event_t evt);

/* ── 常驻输入服务：给 LVGL encoder indev 的只读/消费接口 ──────────────────
   全部可在 LVGL read_cb 上下文（持 LVGL 锁、非 ISR）调用；内部只做一次
   portENTER_CRITICAL 的整数取值，不调驱动、不取 LVGL 锁、不分配、不阻塞。 */

/** 取走并清零「自上次调用以来累计的旋转步数」（consume-on-read）。
 *  🔴 采样 10 ms、LVGL read_cb 约 33 ms 一次 ⇒ 必须累加后一次取走，
 *     否则两次读取之间的旋转会丢步。返回值已饱和到 int16_t 范围。 */
int16_t ec11_probe_take_steps(void);

/** 消费式取 SW 按键状态（true = 本帧应回报 PRESSED）。
 *  🔴 带粘性锁存：poll 10 ms 能看到、LVGL read_cb ~33 ms 才来一次，
 *     纯读消抖电平会漏掉 30~60 ms 的短按。已松开但锁存未取时补一帧
 *     PRESSED，下一帧回到 RELEASED，LVGL 由此产生 CLICKED。 */
bool ec11_probe_take_sw_press(void);

/** 驱动与采集任务是否就绪（未就绪时 read_cb 应回报全 0）。 */
bool ec11_probe_is_ready(void);

/** 设置/读取输入路由；任意任务可调（内部临界区保护）。 */
void ec11_probe_set_route(ec11_route_t route);
ec11_route_t ec11_probe_get_route(void);

#ifdef __cplusplus
}
#endif
