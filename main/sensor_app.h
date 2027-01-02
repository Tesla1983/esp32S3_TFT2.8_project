/* sensor_app.h —— 传感器 / GUI **主循环链**的对外接口（2026-09-25 P4-1 从
 * main.c 抽出）。
 *
 * 对外只有**一个**入口：`sensor_app_start()`。main.c 的 app_main 调它建任务，
 * 拿回句柄用于 `diag_task_register()` 与 `twdt_subscribe_business_tasks()`。
 *
 * 本头文件同时承载**只被本链消费**的编译期开关（"开关跟实现走" —— 与
 * `WIFI_RECONNECT_DRILL` 定义在 `wifi.h` 是同一套约定）。为什么必须这样：
 * 实现侧（sensor_app.c）与触发侧（将来做演练的人）必须共用同一份真相，
 * 两处各写一个默认值迟早会分叉。开关本体与 rationale 注释**原样**从 main.c
 * 搬来，一个字都没改（见 `.workbuddy/p4ref/verify_pure_move.py`）。
 */
#pragma once

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* ── IMU 取数路径：FIFO + INT1 vs 主循环直读 ─────────────────────────────────
   1 = FIFO 批采（默认）：见 components/imu_source/include/imu_source.h。
       主循环 SPI 占用归零；SPI 事务从 20 次/s 小事务降到 2 次/s 大事务。
       若 FIFO 启动失败，**自动回退**到 0 的直读路径（不影响功能）。
   0 = 主循环直读：改动前的原始行为，保留作为回退与对照基准。 */
#define APP_IMU_FIFO_SOURCE 1

/* ── 「零偏 - 温度」温漂补偿开关 ─────────────────────────────────────────────
   1 = 启用（默认）：开机时自动做一轮温漂标定（利用冷启动的自然升温扫描），
       系数存 NVS；运行中用当前芯片温度修正零偏，压制 yaw 的慢漂。
       机理、算法与全部判据见 components/gyro_tempcal/include/gyro_tempcal.h。
   0 = 回退开关：完全不碰温漂路径，行为与引入本模块之前**逐字节一致**
       （只保留驱动里那次开机固定零偏校准）。
   注：本模块不新增任务、不新增 SPI 事务（温度搭 read_all() 的便车），
       标定期间设备需保持静止；不静止只是采不到点，不会污染已有模型。 */
#define APP_GYRO_TEMPCAL 1

/* 温漂状态行的串口打印周期（拍数，20 拍 = 1s）。仅在采集会话进行中打印，
   便于现场肉眼确认"点有没有在攒、温度有没有在爬"。拟合完成后自动静默。 */
#define GYROCAL_STATUS_EVERY_TICKS 20u

/* ── P0-1 TWDT 饥饿注入演练（默认 0 = 不编译进固件）──────────────────────
   目的：闭环 `docs/firmware-architecture.md` 里**唯一未验证的安全断言** ——
        "TWDT 超时 → panic → 复位"。此前只有长稳性 soak（零误报），
        "能被触发"始终是逻辑推断（task_wdt_isr → task_wdt_timeout_handling → abort）。

   ⚠️ 与 main.c 的 APP_PANIC_DRILL 的区别（别混）：
     · APP_PANIC_DRILL  = 空指针写 ⇒ 验证"panic → 复位"这条**通用**链路，
                          原本是为 OCD-aware halt 调试准备的；
     · APP_TWDT_STARVE_DRILL = 停止喂狗 ⇒ 验证"**TWDT** → panic"这条**特定**链路。
       二者互补，不能相互替代。

   做法：`sensor_display_task` 在引导完成后停止喂狗并让出 CPU。
        TWDT 语义是"**全部**订阅任务都喂过才喂硬件"（`esp_task_wdt_reset_user()`
        = `if (all_reset) feed();`）⇒ 本任务停喂 ⇒ 5s 后必然超时。

   🔴 **必须用 `vTaskDelay` 让出 CPU**：忙等会让 IWDT(800ms) 抢先，
      复位原因会变成 5(ESP_RST_INT_WDT) 而不是 6(ESP_RST_TASK_WDT)，结论就废了。
      （此条已在早期实测中踩过，见 `.workbuddy/memory/2026-09-20.md`。）

   🔴 **门闩必须存在**：注入后设备会复位，若下次启动又注入 ⇒ 无限重启循环。
      用 `RTC_NOINIT_ATTR` 变量跨**软复位**保持（esp_restart 是软复位，RTC 内存不清），
      再配合 magic 校验（RTC_NOINIT 不参与 C 运行时初始化，不能假定为 0）。

   模式（与 wifi 演练开关同一套约定）：
     · 1 = 一次性门闩（`RTC_NOINIT` + magic），跨软复位只注入一次；
     · 2 = **可重复演示模式**：不用 RTC 门闩，改用"**复位原因自限**" ——
           若上次复位就是本演练造成的 TWDT 崩溃（reason=6）则跳过，否则注入。
           ⇒ 每次外部复位（烧录 / EN / 软复位）都能重演一次，且不会无限重启。
           用途：人工目视验收"崩溃红灯"。⚠️ 用模式 1 做演示时，若 RTC 门闩
           仍有残留（`RTC_NOINIT` 跨 USB 复位存活），演示会**静默不触发**，
           故人工演示一律用模式 2。
   🔴 **验收后必须把本开关改回 0 并重新烧录**，最终固件里不得存在本演练。 */
#define APP_TWDT_STARVE_DRILL                                                  \
  0 /* 0=关；1=一次性门闩（RTC_NOINIT）；2=可重复目视演示（复位原因自限） */
#define APP_TWDT_STARVE_DELAY_MS                                               \
  20000 /* 引导页 + 主界面正常跑够 20s 再注入，便于抓完整启动日志 */

/* ── 【P1-4】传感器健康位演练（默认 0 = 不编译进固件）──────────────────
   目的：验证"健康位 → 界面标记 + 串口日志"这条链路真的会动。
   为什么需要：正常板子上三个器件都在 ⇒ `sensor_health` 恒为 0 ⇒
       标记路径**永远不会被执行**（这正是"正常布局零改动"的实现代价）。
       不做一次注入，就无法区分"链路正确但没触发"和"链路根本没接上"。

   取值：
     0 = 关
     1 = 强制置 BMP280 缺失位（0x04）—— 代表「器件缺失类」，永久降级
     2 = 强制置 IMU 停摆位（0x01）  —— 代表「停滞类」，可自愈

   ⚠️ 只影响**界面显示与日志**，不触碰任何传感器的真实数据路径
      （不动 I2C/SPI、不改读数、不影响心跳喂狗）。 */
#define APP_HEALTH_DRILL 0

/* ══════════════════════ 对外接口 ══════════════════════ */

/**
 * @brief 创建传感器 / GUI 主循环任务（core1 = APP_CPU_NUM，prio 3，
 *        栈 SENSOR_TASK_STACK_SIZE = 8192）。
 *
 * 为什么把"创建动作"收进本模块，而不是让 app_main 直接调
 * xTaskCreatePinnedToCore：任务体 `sensor_display_task` 是 static 的，
 * 创建动作留在本文件内才能让它**继续保持 static**；跨文件就必须去掉 static，
 * 白白扩大符号可见性（本项目连 `env_publish` 这类 9 行函数都保持 static）。
 *
 * @param[out] out_handle 任务句柄（供 app_main 登记栈水位 / 订阅 TWDT）。
 *                        与原实现传 `&hdl_sensor` 的用法相同，**必须非 NULL**。
 * @return pdPASS = 创建成功；其它（栈不足时为
 *         errCOULD_NOT_ALLOCATE_REQUIRED_MEMORY）= 失败，调用方按原逻辑
 *         计入 "n 个任务已启动" 结论行与收尾 WS2812 灯判据。
 */
BaseType_t sensor_app_start(TaskHandle_t *out_handle);

/* ── M8-1 增量1：主循环实际执行耗时（只读诊断快照；极值自开机累计）────────
 * 口径：work = 单拍从唤醒到收尾的真实执行耗时（含业务与 I2C/SPI 等待），
 * 与 gap（拍间隔）分口径，不要混用。overruns = 执行 >50ms 的拍数。 */
typedef struct {
  uint32_t cycles;
  uint32_t work_max_plain_us;
  uint32_t work_max_report_us;
  uint32_t work_over_50ms; /* 执行>50ms 拍数（1Hz 汇聚拍必然命中，非严格漏周期） */
} sensor_rt_stats_t;

void sensor_rt_get_stats(sensor_rt_stats_t *out);

/* ── HTTP 只读遥测：独立环境快照（2027-01-02 审计）────────────────────────
   不复用 gui_env_t：GUI 结构只带「温度有效 + 气压存在」语义，且 BMP280 首次
   读数前会以 pressure=0 调用 env_publish()，无法区分「无传感器」与「尚无读数」。
   本快照由 AHT20 / BMP280 各自成功读取时独立更新，未采到值时有效位为 false，
   绝不以 0.0 伪装有效数据。ts/age 一律用 esp_timer_get_time() 的单调毫秒，
   NTP 未就绪或校时跳变不影响新鲜度判断。 */
typedef struct {
    float temperature_c;           /**< AHT20 温度（th_valid=false 时无意义） */
    float humidity_pct;            /**< AHT20 相对湿度（th_valid=false 时无意义） */
    float pressure_kpa;            /**< BMP280 气压（pressure_valid=false 时无意义） */
    bool th_valid;                 /**< AHT20 温湿度是否至少成功读取过一次 */
    bool pressure_valid;           /**< BMP280 是否至少成功读取过一次（≠传感器存在） */
    uint32_t th_seq;               /**< AHT20 成功更新序号（每次 +1） */
    uint32_t pressure_seq;         /**< BMP280 成功更新序号（每次 +1） */
    int64_t th_updated_ms;         /**< 最近一次 AHT20 成功更新的单调毫秒 */
    int64_t pressure_updated_ms;   /**< 最近一次 BMP280 成功更新的单调毫秒 */
} sensor_env_snapshot_t;

/** 临界区内一次拷贝出环境遥测快照（纯只读，不碰 I2C/LVGL/Wi-Fi，任意任务可调）。 */
void sensor_app_get_env_snapshot(sensor_env_snapshot_t *out);
