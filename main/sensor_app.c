/* ── sensor_app.c —— 传感器 / GUI **主循环链**（2026-09-25 P4-1 从 main.c 抽出）──
 *
 * 本文件承载的是"从器件就绪一路跑到主循环"的那条链，对外只有一个入口：
 *
 *   sensor_app_start()                    ← main.c 的 app_main 唯一调用点
 *     └ sensor_display_task()             50 ms 节拍主循环（按键/IMU/姿态/GUI）
 *         ├ sensor_display_bringup()      ① 器件就绪（I2C → BMP280 → AHT20 →
 *         │                                  LSM6DS3 → 零偏 → 温漂 → IMU FIFO）
 *         ├ sensor_display_poll_env()     ② 环境量非阻塞轮询（AHT20 / BMP280）
 *         └ sensor_display_report_1hz()   ③ 1 Hz 汇聚（状态栏 / 健康位 / 日志 /
 *                                           diag / 心跳 / R5 并发观测量）
 *   辅助单元：gyro_calib_progress · lsm6ds3_diag_read_who ·
 *             lsm6ds3_init_and_check · lsm6ds3_int1_isr · env_publish ·
 *             twdt_starve_drill_should_fire
 *
 * 🔴 **抽出方式是纯搬移**：下面每个函数体与 `main/main.c` 的基线快照
 *    （`.workbuddy/p4ref/main.c.pre`）**逐字节相同**。等价性证据不是"我读了
 *    一遍"，而是可复跑的两级判据：
 *      · 单元级 —— 归一化后按**连续子序列**断言（顺序敏感）；
 *      · 整文件行集 —— 从 main.c 删除的每一行都必须逐字出现在本文件里，
 *        本文件的每一行也必须来自基线或声明表。
 *    复跑：`python .workbuddy/p4ref/verify_pure_move.py`
 *
 * 🔴 **TAG 必须仍然是 `"MAIN"` / `"BUTTON"`**：串口日志前缀是回归基线的一部分
 *    （判据工具 `tools/soak_check.py` 按 TAG 分层统计），不许因为换了文件就
 *    改名 —— 改名会让全部历史日志与判据失去可比性。
 */
#include "sensor_app.h"

#include "boot_flow.h"
#include "button_ctl.h"
#include "diag.h"
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "errlog.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "gui.h"
#include "gui_draw.h"
#if APP_EC11_TEST
#include "ec11_probe.h" /* EC11 快照 + SW 事件队列（③ 测试屏数据源） */
#include "gui_ec11.h"   /* gui_ec11_update() */
#endif
#include "lora_probe.h" /* ④ LoRa 信息屏数据源；无条件 include，OFF 为空 stub */
#include "gui_lora.h"   /* gui_lora_update() */
#include "gyro_tempcal.h"
#include "heartbeat.h"
#include "i2cdev.h"
#include "imu_source.h"
#include "lcd.h"
#include "lsm6ds3.h"
#include "lsm6ds3_reg.h"
#include "math.h"
#include "ringlog.h"
#include "sensor_drivers.h"
#include "stdint.h"
#include "stdio.h"
#include "stdlib.h"
#include "time_sync.h"
#include "twdt.h"
#include "wifi.h"

/* 与 main.c 同名的两个 TAG：**故意同名**（日志前缀是回归基线，见文件头）。 */
static const char *TAG = "MAIN";
static const char *TAG3 = "BUTTON";

// 屏幕相关引脚/时序/方向配置集中在 lcd.h（LCD_HOST / LCD_PIN_* / LCD_H_RES
// ...） LSM6DS3 与屏幕共用 LCD_HOST(SPI2)，这里只保留其独有引脚。
#define PIN_SCK GPIO_NUM_12
#define PIN_MISO GPIO_NUM_8 // miso = 模块 SAO针脚
#define PIN_MOSI GPIO_NUM_11
#define PIN_LSM6DS3_CS GPIO_NUM_7
#define PIN_LSM6DS3_INT1 GPIO_NUM_46

/* WHO_AM_I 校验重试次数：上电初期 SPI 首帧偶发读到 0x40（见
   lsm6ds3_init_and_check）。 3 次 × 50ms 足以覆盖偶发失败，又不会明显拖慢开机。
 */
#define LSM6DS3_WHO_RETRY 3

/* ── 互补滤波的积分步长上下限（单位 s）──
   下限 1ms：防首拍 dt=0（或时间源异常）导致陀螺积分完全不出力；
   上限 100ms：防长时间滞回（看门狗复位前、GDB 断点停留、被抢占过久）后
              "一拍补几十拍"式积分，那会把姿态一次性甩到离谱值。
   注：CONFIG_FREERTOS_HZ=100 ⇒ 正常 dt 就在 0.05 附近，两个限值都留了大余量。 */
#define IMU_DT_MIN_S 0.001f
#define IMU_DT_MAX_S 0.100f

/* ── M8-1.4：FIFO 最新样本的新鲜度/过期门限 ──
   FIFO 按 50 帧水印突发发布（100/104 Hz 下约每 480~500 ms 一批），主循环 50 ms
   取一次最新样本 ⇒ 两次突发之间 fresh=false 是正常现象，不能按"每拍必须 fresh"
   判定失效（否则姿态更新会掉到 ~2 Hz）。
   因此采用两层判据：
     · 姿态解算用"最新样本 + 零阶保持"，但仅当距上次发布 age ≤ 1500 ms；
       超龄后不再把旧样本当新帧处理（不进姿态解算、不计帧、不再直读兜底）；
     · 业务心跳 HB_SENSOR_ATTITUDE 只在 fresh（有新发布样本）或直读路径时喂，
       FIFO 停发后由 heartbeat_report 按 2 s 预算报告假活。
   阈值 1500 ms 覆盖 1 个水印周期(~500ms) + 1s INT1 超时兜底 + 调度抖动。 */
#define IMU_SAMPLE_STALE_US (1500LL * 1000LL)

/* 【第四梯队 · 去重】原先这里有一份与 `gui_draw.h` 的 `gui_clampf()`
   **逐字相同**的 `imu_clampf()`，而 gui_draw.h 的注释却写"全工程只有这一份
   实现"—— 两份实现是事实，那条注释不准确。本批删掉本文件这份，改用共享实现
   （`gui_draw.h` 的 static inline），于是注释重新成立。
   取舍说明：这让本文件多包含了一个"绘图层"头文件（P4-1 之前这句话写的是
   main.c —— 当时使用点在那儿；随传感器链搬来后，使用点是本文件）。之所以
   仍这么做，是因为
   项目里没有通用的 utils 头，而 `gui_draw.h` 那份是**先提出来准备共用**的
   （原注释："原为 gui.c 里的 static 函数，提为头文件 static inline ⇒ 全工程
   只有这一份实现（gui.c 的 gui_update_attitude 也用它）"）—— 与其新造一个
   模块放 8 行钳位，不如兑现那句注释。
   ⚠️ 仍然**不用** IDF 的 `clampf()`：newlib/工具链没有该符号，直接调只会得到
      隐式声明告警而非报错，运行时才炸。 */

// i2cdev 设备描述符与 AHT20/BMP280 的读写封装已移至 sensor_drivers.c
// （2026-09-24 抽取，行为等价）。main.c 只保留业务编排与日志措辞
// （【P4-1】原话是"本文件"，指的还是当时的 main.c；包层搬走后主语跟着改）。

#define SENSOR_TASK_STACK_SIZE 8192

/**
 * @brief 陀螺仪零偏校准进度回调（由驱动 lsm6ds3_calibrate_gyro 内部按 0..100
 * 回调）。
 *
 * 把驱动的校准进度映射到 IMU 环节的 55%..100%，与其它阶段共用
 * boot_flow_report 的节流（GUI 侧重复百分比不会产生 LVGL 调用）。ctx 是驱动
 * 预留的用户上下文。
 */
static void gyro_calib_progress(uint8_t pct, void *ctx) {
  (void)ctx;
  boot_flow_report(BOOT_PART_IMU, (uint8_t)(55u + ((uint32_t)pct * 45u) / 100u),
              NULL);
}

static lsm6ds3_t *s_lsm6ds3 __attribute__((unused)) = NULL;

/**
 * @brief FIFO 采样源是否**已经真的产出过数据**（运行时判定）。
 *
 * 为什么需要这个运行时标志，而不是直接用编译期的 APP_IMU_FIFO_SOURCE：
 *   APP_IMU_FIFO_SOURCE 只表达"想用 FIFO"，但 FIFO 可能**启动失败**
 *   （GPIO 配置失败 / FIFO 寄存器写入失败 / 任务创建 OOM）。
 *   此时若主循环仍走"从 imu_source 取数据"的路径，就会永远取不到数据
 *   ⇒ 姿态冻结、心跳停摆 ⇒ TWDT 告警 —— 明明传感器是好的。
 *   所以启动失败必须**自动回退**到直读路径，这个标志就是回退的开关。
 *
 * ⚠️ 置位条件为什么是"已发布 ≥1 帧"而非"init 返回 ESP_OK"：
 *   init 成功只证明**寄存器写进去了**，不证明**数据真的在流**。
 *   存在一种静默失效：GPIO46 的 INT1 未实际接出/中断不触发 ⇒ 任务永远
 *   阻塞在 notify 等待上 ⇒ 环形缓冲恒空。此时若标志已为 true，主循环
 *   既不取到数据、也不回退直读，**姿态彻底冻结**且日志一片安静。
 *   改成"首次成功 publish 之后才置位"，就把这个缝隙堵死了：
 *   只要第一帧真的出来了才切路径，否则主循环一直用直读顶着。
 *
 *   代价：冷启动最初 0~500 ms 标注仍为 false，主循环会多走一小段直读
 *   —— 这恰恰是正确的保守行为（有数据总比没有好）。
 *
 * 放在文件作用域（而非 sensor_display_task 内）的理由：
 * 它在 app_main 里被设置（其实是由主循环置位后回读），在
 * sensor_display_task 里被读取；用 volatile 是因为跨任务读写且
 * 不依赖其它同步原语（bool 的读写本身是单指令原子的）。
 *
 * ⚠️⚠️ 置位点的位置本身是个坑（实机踩过，比 SPI 并发更隐蔽）：
 *   早期写法是
 *       if (s_imu_fifo_ready) { 取帧; 成功则 have_frame = true; }
 *       if (have_frame && !s_imu_fifo_ready) { s_imu_fifo_ready = true; }
 *       if (!have_frame) { 直读; have_frame = true; }
 *   置位判据排在直读**之前**，而唯一的置位条件 have_frame 又只能由
 *   "已经进过取帧分支"提供 —— 鸡生蛋，ready 永远为假。
 *   实测现象：**不崩溃、不告警、IMU 稳定 20 Hz**，同时
 *   imu_source_get_status() 显示已发布 150 帧（数据就在环缓里）。
 *   正解：取帧**无条件进行**（纯内存拷贝 + seq 校验，纳秒级、
 *   失败无副作用），取到即置位 —— 让判据与判据的来源合一。
 */
static volatile bool s_imu_fifo_ready = false;

/* M8-1.4：FIFO 样本超龄（陈旧）状态，用于边沿日志（避免每拍刷屏）。仅主循环访问。 */
static bool s_imu_stale_active = false;

/**
 * @brief LSM6DS3 INT1（FIFO 水印到达）的 GPIO ISR。
 *
 * 职责只有一件：把"FIFO 攒够一批了"这件事通知给 imu_source 任务，
 * 由任务去发 SPI 批量读。**ISR 内绝不发 SPI**（会阻塞中断上下文）。
 *
 * 用 vTaskNotifyGiveFromISR 而非队列/信号量：零拷贝、无动态分配、
 * IRAM 安全，且天然具备"合并多次通知"的语义 ——
 * 若中断在任务处理期间又来了几次，任务只需再读一轮即可排空，
 * 不会为每次中断都排一次队（那反而会造成无谓的重复读取）。
 *
 * 标 IRAM_ATTR：FIFO 高速采样期间这个 ISR 会频繁触发（2 次/s 是水印频率，
 * 但若 Flash 操作期间被调用，非 IRAM 代码会阻塞）⇒ 必须放 IRAM。
 */
static void IRAM_ATTR lsm6ds3_int1_isr(void *arg) {
  (void)arg;
#if APP_IMU_FIFO_SOURCE
  int woken = 0;
  imu_source_notify_from_isr(&woken);
  if (woken) {
    portYIELD_FROM_ISR();
  }
#else
  (void)0;
#endif
}

/**
 * @brief 诊断用：用指定 SPI Mode 临时添加设备并读 WHO_AM_I（不影响正式设备）
 * @param mode 0 或 3
 * @return 读到的 WHO_AM_I 原始字节（失败返回 0xFF）
 */
static uint8_t __attribute__((unused)) lsm6ds3_diag_read_who(int mode) {
  spi_device_interface_config_t cfg = {
      .clock_speed_hz = 10 * 1000 * 1000,
      .mode = mode,
      .spics_io_num = PIN_LSM6DS3_CS,
      .queue_size = 1,
  };
  spi_device_handle_t h = NULL;
  if (spi_bus_add_device(LCD_HOST, &cfg, &h) != ESP_OK) {
    return 0xFF;
  }

  uint8_t tx[2] = {0x8F, 0x00};
  uint8_t rx[2] = {0x00, 0x00};
  spi_transaction_t t = {
      .length = 16,
      .tx_buffer = tx,
      .rx_buffer = rx,
  };
  esp_err_t ret = spi_device_transmit(h, &t);

  spi_bus_remove_device(h);

  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "LSM6DS3 SPI diagnostic transmit failed: %s",
             esp_err_to_name(ret));
    return 0xFF;
  }

  return rx[1];
}

// static void lsm6ds3_init_and_check(void) {

//   uint8_t who_m0 = lsm6ds3_diag_read_who(0);
//   uint8_t who_m3 = lsm6ds3_diag_read_who(3);

//   ESP_ERROR_CHECK(lsm6ds3_init(LCD_HOST, PIN_LSM6DS3_CS, &s_lsm6ds3));

//   uint8_t who = 0;
//   esp_err_t ret = lsm6ds3_read_who_am_i(s_lsm6ds3, &who);

//   ESP_LOGI(
//       TAG,
//       "LSM6DS3 诊断: 正式读 ret=%d val=0x%02X | Mode0=0x%02X | Mode3=0x%02X",
//       ret, who, who_m0, who_m3);

//   if (ret != ESP_OK || who != LSM6DS3_WHO_AM_I_VALUE) {
//     ESP_LOGE(TAG, "LSM6DS3 未找到！接线: CS=%d SCK=%d MOSI=%d MISO/SAO=%d ",
//              (int)PIN_LSM6DS3_CS, (int)PIN_SCK, (int)PIN_MOSI,
//              (int)PIN_MISO);
//     ESP_LOGE(
//         TAG,
//         "若上面三个 WHO_AM_I 都是 0xFF：请用逻辑分析仪量 CS/SCLK/MOSI/MISO ——
//         " "CS 读时必须拉低，MISO
//         若恒高=传感器没响应(供电/SAO≠SDO/模块损坏)");
//     return;
//   }
//   ESP_LOGI(TAG, "LSM6DS3 找到 (WHO_AM_I=0x%02X)", who);

//   ESP_LOGI(TAG, "LSM6DS3 SPI 初始化完成，等待 FIFO 任务完成最终配置");
// }

// 屏幕（SPI 总线 + esp_lcd_ili9341 面板）的初始化已迁移到 lcd.c / lcd.h。

/**
 * @brief 初始化 LSM6DS3（与屏幕共用 LCD_HOST）并校验 WHO_AM_I。
 *
 * 先用两种 SPI Mode 做一次诊断读取（模块/接线问题定位用），再走正式初始化；
 * 失败时把 s_lsm6ds3 置 NULL，让上层按“无 IMU”降级继续跑 GUI。
 */
static esp_err_t lsm6ds3_init_and_check(void) {
  const uint8_t who_m0 = lsm6ds3_diag_read_who(0);
  const uint8_t who_m3 = lsm6ds3_diag_read_who(3);

  esp_err_t ret = lsm6ds3_init(LCD_HOST, PIN_LSM6DS3_CS, &s_lsm6ds3);
  if (ret != ESP_OK) {
    ESP_LOGE(TAG, "lsm6ds3_init 失败: %s", esp_err_to_name(ret));
    errlog_add('E', TAG, "lsm6ds3_init 失败: %s", esp_err_to_name(ret));
    s_lsm6ds3 = NULL;
    return ret;
  }

  /* ── WHO_AM_I 校验 + 寄存器配置（放在同一个重试循环里）──
     实测上电初期 SPI 首帧偶发读到 0x40（ret=0 但数据错，约 30%）：关掉引导页
     （APP_BOOT_SCREEN=0）同样复现，与本轮改动无关，属模块+杜邦线首帧采样不稳。
     注意 lsm6ds3_configure() 内部**还会再读一次 WHO_AM_I**，所以只重试“读”没用
     （实测 configure 仍会因同一原因报 ESP_ERR_NOT_FOUND，整机退化成“无 IMU”）。
     最多 3 次、每次隔 50ms，可把偶发失败压掉。 */
  uint8_t who = 0;
  uint8_t who_seq[LSM6DS3_WHO_RETRY];
  int who_ret_seq[LSM6DS3_WHO_RETRY];
  esp_err_t who_ret = ESP_FAIL;
  esp_err_t cfg_ret = ESP_FAIL;
  for (int attempt = 0; attempt < LSM6DS3_WHO_RETRY; attempt++) {
    who_ret = lsm6ds3_read_who_am_i(s_lsm6ds3, &who);
    who_seq[attempt] = who;
    who_ret_seq[attempt] = (int)who_ret;
    if (who_ret == ESP_OK && who == LSM6DS3_WHO_AM_I_VALUE) {
      cfg_ret = lsm6ds3_configure(s_lsm6ds3);
      if (cfg_ret == ESP_OK) {
        break;
      }
    }
    ESP_LOGW(TAG,
             "LSM6DS3 初始化第 %d/%d 次失败 (WHO=0x%02X ret=%d cfg=%d)，重试",
             attempt + 1, LSM6DS3_WHO_RETRY, who, who_ret, cfg_ret);
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  ESP_LOGI(
      TAG,
      "LSM6DS3 诊断: 正式读 ret=%d val=0x%02X | Mode0=0x%02X | Mode3=0x%02X "
      "| cfg=%d",
      who_ret, who, who_m0, who_m3, cfg_ret);

  if (who_ret != ESP_OK || who != LSM6DS3_WHO_AM_I_VALUE) {
    ESP_LOGE(TAG,
             "WHO 诊断序列(stage=sensor_app_init): WHO=[0x%02X,0x%02X,0x%02X] "
             "ret=[%d,%d,%d] cfg=%d",
             (unsigned)who_seq[0], (unsigned)who_seq[1], (unsigned)who_seq[2],
             who_ret_seq[0], who_ret_seq[1], who_ret_seq[2], cfg_ret);
    ESP_LOGE(TAG, "LSM6DS3 未找到！接线: CS=%d SCK=%d MOSI=%d MISO/SAO=%d",
             (int)PIN_LSM6DS3_CS, (int)PIN_SCK, (int)PIN_MOSI, (int)PIN_MISO);
    ESP_LOGE(TAG,
             "三个 WHO_AM_I 都是 0xFF 时：查 CS 是否在读时拉低、MISO 是否恒高"
             "(供电 / SAO 是否接到 SDO / 模块是否损坏)");
    errlog_add('E', TAG, "LSM6DS3 未找到（WHO_AM_I=0x%02X）：查接线 CS/SCK/MOSI/MISO",
               (unsigned)who);
    lsm6ds3_deinit(s_lsm6ds3);
    s_lsm6ds3 = NULL;
    return ESP_ERR_NOT_FOUND;
  }

  if (cfg_ret != ESP_OK) {
    ESP_LOGE(TAG, "lsm6ds3_configure 失败: %s（重试 %d 次仍失败）",
             esp_err_to_name(cfg_ret), LSM6DS3_WHO_RETRY);
    errlog_add('E', TAG, "lsm6ds3_configure 失败: %s（重试 %d 次仍失败）",
               esp_err_to_name(cfg_ret), LSM6DS3_WHO_RETRY);
    return cfg_ret;
  }

  ESP_LOGI(TAG, "LSM6DS3 就绪 (WHO_AM_I=0x%02X): ±2g / ±245dps @104Hz", who);
  return ESP_OK;
}

/**
 * @brief 把最近一次环境量刷到卡片（gui_update_env 内部按值变化节流，
 *        温度/湿度 0.1、气压 0.01 kPa，值不变不会重绘）
 */
static void env_publish(float temperature_c, float humidity_pct,
                        float pressure_kpa, bool temperature_valid) {
  const gui_env_t env = {.temperature_c = temperature_c,
                         .humidity_pct = humidity_pct,
                         .pressure_kpa = pressure_kpa,
                         .temperature_valid = temperature_valid,
                         .pressure_valid = sensor_env_bmp280_present()};
  gui_update_env(&env);
}

/* ── HTTP 遥测独立快照（不触碰 GUI/LVGL）─────────────────────────────────
   🔴 只由 sensor_display_task 更新；其它任务（HTTP handler）仅通过
   sensor_app_get_env_snapshot() 在短临界区内拷出。esp_timer_get_time()
   在临界区外取，保证临界区只有几次浮点/整数赋值。 */
static portMUX_TYPE s_env_snap_mux = portMUX_INITIALIZER_UNLOCKED;
static sensor_env_snapshot_t s_env_snap;

static void sensor_env_record_th(float temperature_c, float humidity_pct) {
  const int64_t now_ms = esp_timer_get_time() / 1000;
  portENTER_CRITICAL(&s_env_snap_mux);
  s_env_snap.temperature_c = temperature_c;
  s_env_snap.humidity_pct = humidity_pct;
  s_env_snap.th_valid = true;
  s_env_snap.th_seq++;
  s_env_snap.th_updated_ms = now_ms;
  portEXIT_CRITICAL(&s_env_snap_mux);
}

static void sensor_env_record_pressure(float pressure_kpa) {
  const int64_t now_ms = esp_timer_get_time() / 1000;
  portENTER_CRITICAL(&s_env_snap_mux);
  s_env_snap.pressure_kpa = pressure_kpa;
  s_env_snap.pressure_valid = true;
  s_env_snap.pressure_seq++;
  s_env_snap.pressure_updated_ms = now_ms;
  portEXIT_CRITICAL(&s_env_snap_mux);
}

void sensor_app_get_env_snapshot(sensor_env_snapshot_t *out) {
  if (out == NULL) {
    return;
  }
  portENTER_CRITICAL(&s_env_snap_mux);
  *out = s_env_snap;
  portEXIT_CRITICAL(&s_env_snap_mux);
}

#if APP_TWDT_STARVE_DRILL
/** 【P0-1 演练】一次性门闩。`RTC_NOINIT_ATTR` 变量**不参与 C 运行时初始化**
    ⇒ 冷启动时其值是随机的，因此必须用 magic 校验，
    不能写成"等于 0 就是没跑过"。
    必须定义在 sensor_display_task **之前**（C 需先声明后使用）。 */
#if APP_TWDT_STARVE_DRILL == 1
#define TWDT_DRILL_LATCH_MAGIC 0x54574444u /* 'TWDD' */
RTC_NOINIT_ATTR static uint32_t s_twdt_drill_latch;
#endif /* APP_TWDT_STARVE_DRILL == 1：模式 2 用复位原因自限，不需要 RTC 门闩 */

/** @return true = 本次启动应当注入饥饿（且已置位门闩，保证只注入一次） */
static bool twdt_starve_drill_should_fire(void) {
#if APP_TWDT_STARVE_DRILL == 2
  /* 可重复演示模式：门闩来自"复位原因"本身，与 RTC 内存无关。
     上次复位若是本演练造成的 TWDT 崩溃 ⇒ 本次跳过（防无限重启循环）；
     否则（烧录 / EN / 软复位后的启动）⇒ 注入，因此每次复位都能重演。 */
  if (esp_reset_reason() == ESP_RST_TASK_WDT) {
    return false;
  }
#else
  if (s_twdt_drill_latch == TWDT_DRILL_LATCH_MAGIC) {
    return false; /* 已演练过 ⇒ 不再重复，避免无限重启循环 */
  }
#endif
  if (esp_timer_get_time() < (int64_t)APP_TWDT_STARVE_DELAY_MS * 1000) {
    return false; /* 还没到注入时刻 */
  }
#if APP_TWDT_STARVE_DRILL != 2
  s_twdt_drill_latch = TWDT_DRILL_LATCH_MAGIC;
#endif
  return true;
}
#endif /* APP_TWDT_STARVE_DRILL */

/* 【锚点 A2】IMU 环节：I2C → BMP280 → AHT20 → LSM6DS3 → 陀螺零偏校准。
   每个器件的结论用 boot_flow_log_line() 上报到引导页（成功行尾 ✅ / 失败整行红字），
   调试时按符号名下断点：debug/bp_boot_flow.gdb。 */
/** ① 设备就绪阶段：I2C 总线 → BMP280 → AHT20 → LSM6DS3 → 陀螺零偏 → 温漂模型 → IMU FIFO。
 *
 * 返回 false ⇒ **I2C 总线级失败**（i2cdev 的 init_desc 挂），调用方必须直接结束任务
 *   （原实现在这里就是 `return;`，因为本环节后面不会再推进，不返回会白等引导页超时）。
 * 返回 true ⇒ 后续环节已尽力跑完；**单个器件不在不代表失败**，各自的结论行走
 *   boot_flow_log_line() 的 ok 标志，主循环按 `imu_ok` / `sensor_env_*_present()` 降级运行。
 *
 * out_temp/out_hum/out_env_ok：AHT20 首采结果，供主循环变量赋初值（切页第一帧就有数）。
 * out_imu_ok：LSM6DS3 是否可用，主循环每拍据此决定要不要走 IMU 采样。 */
static bool sensor_display_bringup(float *out_temp, float *out_hum,
                                   bool *out_env_ok, bool *out_imu_ok) {
  // ── 1. 初始化 I2C 总线（使用 esp-idf-lib i2cdev） ──
  // 注意：先初始化 BMP280（i2cdev 会自动创建 I2C bus handle）
  //       AHT20 复用同一总线，不需要第二次初始化
  boot_flow_report(BOOT_PART_IMU, 10, "正在初始化 I2C 总线");
  ESP_ERROR_CHECK(i2cdev_init());
  boot_flow_log_line("I2C总线就绪！", true);
  boot_flow_report(BOOT_PART_IMU, 20, "正在初始化 BMP280");

  // ── BMP280 初始化（设备层在 sensor_drivers.c，本文件只做日志/引导编排）──
  const esp_err_t bmp_er = sensor_env_init_bmp280();
  if (bmp_er == ESP_ERR_INVALID_STATE) {
    /* I2C 总线级失败（init_desc 挂）⇒ 本环节后面都不会再推进，这里直接报 100，
       否则引导页会一直等到 APP_BOOT_MAX_MS 才超时切页 */
    boot_flow_log_line("I2C总线初始化失败！", false);
    boot_flow_report(BOOT_PART_IMU, 100, "I2C 总线失败");
    return false;
  }
  /* 引导页结论行：中文短句（chip_id 已在设备层 ESP_LOGI 里打印，屏幕不占宽度） */
  boot_flow_log_line("BMP280气压计就绪！", sensor_env_bmp280_present());
  boot_flow_report(BOOT_PART_IMU, 30, "正在初始化 AHT20");

  // ── 2. 初始化 AHT20（复用 BMP280 创建的 I2C 总线；设备层在 sensor_drivers.c）──
  /* 首采结果暂存：主循环变量声明处用它初始化 temperature/humidity/
     env_temp_valid ⇒ 切页第一帧就有温湿度（不再等主循环 5s 边界）。 */
  float boot_env_temp = 0.0f;
  float boot_env_hum = 0.0f;
  bool boot_env_ok = false;

  const esp_err_t aht_er =
      sensor_env_init_aht20(&boot_env_temp, &boot_env_hum);
  if (aht_er == ESP_OK) {
    boot_env_ok = true;
    ESP_LOGI(TAG, "AHT20 就绪: 首次读数 %.1fC / %.1f%%", boot_env_temp,
             boot_env_hum);
    /* 立刻刷一次卡片：切页时标签里已经有文字，第一帧就有数 */
    env_publish(boot_env_temp, boot_env_hum, 0.0f, true);
    sensor_env_record_th(boot_env_temp, boot_env_hum);
    /* 引导页结论行：只放中文结论（18 号字一行放不下温度+湿度），
       首次读数走串口日志，两路都能确认 AHT20 真的出数 */
    boot_flow_log_line("温湿度传感器就绪！", true);
    ESP_LOGI("BOOT", "AHT20 首采 %.1f C / %.1f %%", boot_env_temp,
             boot_env_hum);
  } else if (sensor_env_aht20_present()) {
    /* 就绪了但首采失败：芯片在，只是这次没读到，主循环 5s 会重试 */
    ESP_LOGW(TAG, "AHT20 已就绪但首次读数失败: %s，稍后 5s 重试",
             esp_err_to_name(aht_er));
    boot_flow_log_line("AHT20读数失败！", false);
  } else if (aht_er == ESP_ERR_TIMEOUT) {
    ESP_LOGW(TAG, "AHT20 未就绪：温湿度显示 --，每 5s 仍会重试");
    boot_flow_log_line("AHT20未就绪！", false);
  } else {
    ESP_LOGW(TAG, "AHT20 软复位失败: %s（温湿度显示 --，每 5s 仍会重试）",
             esp_err_to_name(aht_er));
    boot_flow_log_line("AHT20复位失败！", false);
  }
  boot_flow_report(BOOT_PART_IMU, 40, "正在初始化陀螺仪");

  // ── 3. LSM6DS3（与屏幕共用 LCD_HOST，总线已由 lcd_init() 建好）──
  srand(esp_random());
  const bool imu_ok = (lsm6ds3_init_and_check() == ESP_OK);
  if (!imu_ok) {
    ESP_LOGW(TAG, "LSM6DS3 不可用：表盘/角度显示 --，其余功能继续");
  }
  boot_flow_log_line(imu_ok ? "LSM6DS3陀螺仪就绪！" : "LSM6DS3未找到！", imu_ok);

  /* ── 陀螺零偏校准：算法全部在驱动里（components/LSM6DS3/lsm6ds3.c 的
        lsm6ds3_calibrate_gyro()）：预热 200ms → 采 30 个样本（间隔 10ms）求平均
        → 单轴限幅 3 dps 判定。这里只负责进度上报与结论文案。
        校准成功后零偏存进驱动，主循环用 lsm6ds3_gyro_apply_bias() 扣掉，
        所以这里不再需要往外传 gyro_bias[]。
        校准失败只影响精度，不影响功能。 ── */
  boot_flow_report(BOOT_PART_IMU, 55, "正在校准陀螺仪零偏");
  if (imu_ok) {
    lsm6ds3_gyro_calib_cfg_t cal_cfg;
    lsm6ds3_gyro_calib_defaults(&cal_cfg);
    /* 驱动内部按 0..100 回调 → 桥接成 IMU 环节的 55%..100% */
    cal_cfg.progress = gyro_calib_progress;

    lsm6ds3_gyro_bias_t gyro_bias = {0.0f, 0.0f, 0.0f, 0u};
    const esp_err_t cal_ret =
        lsm6ds3_calibrate_gyro(s_lsm6ds3, &cal_cfg, &gyro_bias);
    if (cal_ret == ESP_OK) {
      /* 引导页结论行：只放中文结论（18 号字放不下三个零偏数值），
         零偏值走串口日志 */
      ESP_LOGI(TAG, "陀螺零偏: X %.2f Y %.2f Z %.2f dps (n=%u)",
               gyro_bias.x_dps, gyro_bias.y_dps, gyro_bias.z_dps,
               (unsigned)gyro_bias.samples_used);
      boot_flow_log_line("陀螺仪零偏校准完成！", true);
    } else {
      /* 限幅超限（疑似开机时在动）或有效样本不足：不采纳，yaw 按不扣零偏走 */
      ESP_LOGW(TAG, "陀螺零偏未采纳(%s)：X %.2f Y %.2f Z %.2f dps (n=%u)",
               esp_err_to_name(cal_ret), gyro_bias.x_dps, gyro_bias.y_dps,
               gyro_bias.z_dps, (unsigned)gyro_bias.samples_used);
      boot_flow_log_line("陀螺仪零偏校准跳过！", false);
    }
  }

#if APP_GYRO_TEMPCAL
  /* ── 温漂补偿初始化 ──
     驱动里那次 calibrate_gyro 只给出"开机温度下"的一个固定零偏；
     本模块在此基础上叠加「零偏-温度」模型，专门压制运行中的慢漂。
     接线关系：
       · gyro_tempcal_init()      —— 建互斥 + 从 NVS 读回历史模型；
       · gyro_tempcal_start_session() —— 开一轮自动标定（冷启动升温扫描）；
     标定是**后台进行**的（由主循环每拍喂样本驱动），不在这里阻塞引导页，
     所以引导页进度不受影响、开机时长也不变。
     已有历史模型时，init() 里就已经生效 —— 即使本轮标定没凑够温度跨度，
     本次运行的温漂补偿也不会缺席。 */
  if (imu_ok) {
    const esp_err_t tc_ret = gyro_tempcal_init();
    if (tc_ret == ESP_OK) {
      const gyro_tempcal_status_t tc = gyro_tempcal_get_status();
      if (tc.valid) {
        char tc_line[40];
        snprintf(tc_line, sizeof(tc_line), "温漂模型已载入！%u点",
                 (unsigned)tc.model.points_used);
        boot_flow_log_line(tc_line, true);
      } else {
        boot_flow_log_line("温漂模型：待标定", true);
      }
      /* 会话即使失败也不影响功能（退化为"只有固定零偏"），故不检查返回值。 */
      (void)gyro_tempcal_start_session();
    } else {
      ESP_LOGW(TAG, "温漂模块初始化失败(%s)：退化为仅开机固定零偏",
               esp_err_to_name(tc_ret));
      boot_flow_log_line("温漂模型：不可用", false);
    }
  }
#endif /* APP_GYRO_TEMPCAL */

#if APP_IMU_FIFO_SOURCE
  /* ── IMU FIFO 源：GPIO46 INT1 配置 + ISR 注册 + 启动采样任务 ──
     顺序有讲究：**先装 ISR，再启动 FIFO 任务**。
     反过来会有竞态：FIFO 一开硬件就可能拉 INT1，
     而那时 ISR 还没注册 ⇒ 首次通知丢失（不致命，但要等下一个水印周期，
     平白晚 500 ms 才有第一帧数据）。
     注：GPIO 的 ISR service 是全局资源，只应安装一次；
     这里用 ESP_ERR_INVALID_STATE 容忍"已被别处安装"。

     ⚠️ 本段落必须留在**本任务内**（不能搬到 app_main）：它依赖 imu_ok，
     而 imu_ok 是本任务里 lsm6ds3_init_and_check() 的局部结果。
     放这里还有个额外好处：FIFO 任务由本任务创建 ⇒ 与主循环同核，
     两者共享 SPI 总线的抢占节奏可预期（见 imu_source_init 的说明）。 */
  if (imu_ok) {
    const gpio_config_t int_cfg = {
        .pin_bit_mask = 1ULL << PIN_LSM6DS3_INT1,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        /* ⚠️ 必须是**边沿**触发，不能用 GPIO_INTR_HIGH_LEVEL（实机踩过的坑）：
         *
         * INT1 由驱动配成锁存型（TAP_CFG1.LIR=1），水印事件把引脚拉高并保持。
         * 若这里用电平触发，会形成 ISR 风暴：
         *   电平高 → ISR 触发 → ISR 只发通知、不读 FIFO（读 FIFO 归任务）
         *   → 电平仍高 → ISR 立即再触发 → ……
         * 实测现象：`Interrupt wdt timeout on CPU1`，
         *   gpio_isr_loop() 在 ISR 上下文被反复调用，300 ms 内中断看门狗 panic，
         *   设备陷入重启循环。
         *
         * 用电平触发时的正确写法是"ISR 内必须消除中断源"（读 FIFO 排空水位），
         * 但那会把 SPI 事务塞进 ISR —— 正是本项目要避免的。
         * 所以走"锁存 + 边沿"：一个水印事件 = 一次中断，
         * 消除锁存由任务侧的 lsm6ds3_fifo_status()（读状态寄存器）顺带完成。 */
        .intr_type = GPIO_INTR_POSEDGE,
    };
    esp_err_t gpio_ret = gpio_config(&int_cfg);
    if (gpio_ret == ESP_OK) {
      const esp_err_t isr_ret = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
      if (isr_ret == ESP_OK || isr_ret == ESP_ERR_INVALID_STATE) {
        gpio_ret = gpio_isr_handler_add(PIN_LSM6DS3_INT1, lsm6ds3_int1_isr, NULL);
      } else {
        gpio_ret = isr_ret;
      }
    }

    if (gpio_ret == ESP_OK) {
      const esp_err_t src_ret = imu_source_init(s_lsm6ds3);
      if (src_ret == ESP_OK) {
        /* ⚠️ 这里**故意不置位** s_imu_fifo_ready。
           init 成功只代表寄存器写进去了，不代表数据在流
           （INT1 未接出 / 中断不触发 ⇒ 任务空等 ⇒ 环缓恒空）。
           置位推迟到主循环**首次真的取到帧**的那一刻，
           详见 s_imu_fifo_ready 的声明注释。
           在此之前主循环用直读顶着，功能不受影响。 */
        boot_flow_log_line("IMU FIFO 采样已启用！", true);
      } else {
        /* 启动失败不致命：下面的主循环会走直读路径（见 s_imu_fifo_ready）。 */
        ESP_LOGW(TAG, "IMU FIFO 源启动失败(%s)：回退到主循环直读",
                 esp_err_to_name(src_ret));
        boot_flow_log_line("IMU FIFO 不可用，用直读", false);
      }
    } else {
      ESP_LOGW(TAG, "INT1(GPIO%d) 配置失败(%s)：回退到主循环直读",
               (int)PIN_LSM6DS3_INT1, esp_err_to_name(gpio_ret));
      boot_flow_log_line("INT1 配置失败，用直读", false);
    }
  }
#endif /* APP_IMU_FIFO_SOURCE */

  boot_flow_report(BOOT_PART_IMU, 100, imu_ok ? "传感器全部就绪" : "陀螺仪不可用");

  *out_temp = boot_env_temp;
  *out_hum = boot_env_hum;
  *out_env_ok = boot_env_ok;
  *out_imu_ok = imu_ok;
  return true;
}

/** ② 环境量轮询：每拍检查一次 AHT20 / BMP280 的转换结果（非阻塞）。
 *
 * 两个器件都已在 5s 节拍上被触发过转换，这里只做"到点没到点"的读取：
 *   · 未在测量 ⇒ 一次空判断（纳秒级），直接返回；
 *   · 转换中    ⇒ poll 返回 ESP_ERR_NOT_FINISHED，静默跳过本拍；
 *   · 出结果    ⇒ 写回 *temperature / *humidity / *pressure 并刷新 GUI 卡片。
 *
 * 环境量由调用方持有（原为 sensor_display_task 的局部变量），所以按指针进出；
 * *env_temp_valid 的语义是"AHT20 是否**成功读到过**值"，一旦为真不再回退。 */
static void sensor_display_poll_env(float *temperature, float *humidity,
                                    float *pressure, bool *env_temp_valid) {
  /* ── AHT20：每拍检查一次结果（未在测量时只是一次空判断，几乎零开销） ──
     读到新值立刻刷卡片；ESP_ERR_NOT_FINISHED = 还没转换完，静默跳过本拍。 */
  if (sensor_env_aht20_measuring()) {
    const esp_err_t ret_aht = sensor_env_poll_aht20(temperature, humidity);
    if (ret_aht == ESP_OK) {
      *env_temp_valid = true;
      sensor_env_record_th(*temperature, *humidity);
      env_publish(*temperature, *humidity, *pressure, *env_temp_valid);
      /* 【阶段 2b / 第四梯队】L3 心跳：环境量流水线关口（**AHT20 自己那条**）。
         2026-09-25 拆两源：原先 AHT20 与 BMP280 共用一条
         HB_ENV_MEASUREMENT（"任一器件出数即健康"）⇒ 单器件掉线会被另一个
         器件**喂饱**，心跳不动、ENV_STALL 也不置位（P1-2 实测：只掉 AHT20
         时屏幕/ringlog/errlog 三通道零痕迹，只有串口留 36 条 W）。
         现在每个器件各一条独立源 —— 一个器件不出数只影响它自己那一源，
         既保住了"一个坏了不连带另一个"，又让单器件掉线**可见**。 */
      heartbeat_feed(HB_ENV_AHT20);
    } else if (ret_aht != ESP_ERR_NOT_FINISHED) {
      ESP_LOGW(TAG, "AHT20 read failed (ret=%d), keeping last values",
               ret_aht);
    }
  }

  /* ── BMP280：同上，每拍只做一次空判断 + 到点后一次 I2C 读 ──
     转换约 21ms；dt 粒度 10ms ⇒ 触发后第 3~4 拍读到结果。 */
  if (sensor_env_bmp280_measuring()) {
    float bmp280_temp = 0.0f;
    float pressure_pa = 0.0f;
    const esp_err_t ret_p =
        sensor_env_poll_bmp280(&bmp280_temp, &pressure_pa);
    if (ret_p == ESP_OK) {
      *pressure = pressure_pa / 1000.0f; /* Pa -> kPa */
      sensor_env_record_pressure(*pressure);
      env_publish(*temperature, *humidity, *pressure, *env_temp_valid);
      /* 【阶段 2b / 第四梯队】L3 心跳：环境量流水线关口（**BMP280 自己那条**）。
         与 AHT20 侧各喂各的源，理由见上面 AHT20 分支的注释。 */
      heartbeat_feed(HB_ENV_BMP280);
    } else if (ret_p != ESP_ERR_NOT_FINISHED) {
      ESP_LOGW(TAG, "BMP280 read failed (ret=%d), keeping last values", ret_p);
    }
    (void)bmp280_temp; /* 温度以 AHT20 为准 */
  }
}

/** ③ 1 Hz 汇聚上报（调用方负责按 `tick_now % 20` 打节拍）。
 *
 * 为什么这十几件事挤在一个函数里而不是再拆：它们**必须同源同拍**——
 *   采样率统计 → 状态栏刷新 → 健康位判定 → 健康位日志 → 1 Hz 业务日志 →
 *   FIFO 观测量 → 栈/堆水位 → 心跳汇报 → 温漂进度 → ringlog 镜像，
 *   拆开会出现"屏幕显示的与日志记录的不同秒"的错位（原注释对此有专门说明）。
 *
 * 读写分工：
 *   · temperature/humidity/pressure、roll/pitch/yaw 只读（用于状态栏与 1 Hz 日志）；
 *   · *imu_frame_cnt / *rate_window_start 进出——本函数读完即清零并重置窗口；
 *   · gap_max_plain_ms / gap_max_report_ms 按值传入（调用方随后清零，见主循环）
 *     ——【第四梯队 · R5-1】本秒内 core1 **两类拍**（常规拍 / 含 1 Hz 汇聚块的拍）
 *     各自的最大间隔，只用于 1 Hz 并发观测量那一行。分两桶的理由见主循环注释。
 *
 * 函数内的 static 局部量（健康位上/下一次、FIFO 计数上一次）语义与拆分前一致：
 * 只有本任务会调用，且节拍不变 ⇒ 仍是"跨 1s 记忆"。 */
static void sensor_display_report_1hz(float temperature, float humidity,
                                      float pressure, float roll, float pitch,
                                      float yaw, uint32_t *imu_frame_cnt,
                                      TickType_t *rate_window_start,
                                      uint32_t gap_max_plain_ms,
                                      uint32_t gap_max_report_ms) {
  /* 采样率按真实经过时间算（原来写死 *2 会把 20Hz 显示成 40Hz；
     AHT20 已改为非阻塞，窗口现在接近整 1s） */
  const TickType_t rate_now = xTaskGetTickCount();
  const uint32_t window_ms =
      (uint32_t)((rate_now - *rate_window_start) * portTICK_PERIOD_MS);
  const int imu_rate_hz =
      window_ms
          ? (int)(((*imu_frame_cnt) * 1000u + window_ms / 2u) / window_ms)
          : 0;
  *rate_window_start = rate_now;
  *imu_frame_cnt = 0;

  /* ── 状态栏数据：右上角 = IMU 采样率 + NTP 北京时间（未同步 → --:--），
        桌面时钟页 = 中文日期行 + 七段 HH:MM ──
     时间取不到（还没授时成功）时 time_valid = false，界面显示占位符。 */
  uint8_t time_hour = 0;
  uint8_t time_min = 0;
  uint8_t time_sec = 0;
  /* 时:分:秒 一次取回（time_sync_get_hms 内部 new 一次 time()+localtime_r，
     比先调 get_hhmm 再单独取秒少一次系统调用）。
     秒**只给 ② 页冒号秒闪用**，不参与任何时间判据（见 gui.h 的字段注释）。 */
  const bool time_ok =
      time_sync_get_hms(&time_hour, &time_min, &time_sec);
  uint16_t date_year = 0;
  uint8_t date_month = 0;
  uint8_t date_day = 0;
  uint8_t date_wday = 0;
  const bool date_ok =
      time_sync_get_ymd(&date_year, &date_month, &date_day, &date_wday);

  /* ── 【P1-4】传感器健康位：把"静默降级"变成界面可见 + 日志可查 ──
     解决 R6 / §3.5-3 的原始诉求（降级状态此前只出现在引导页一次性文字里，
     主界面只能靠"卡片数值不更新"间接判断）。

     为什么在这里算：数据源分属三处 —— 两个 present 标志来自 sensor_drivers
     （`sensor_env_*_present()`）、停滞状态在 heartbeat、FIFO 溢出在
     imu_source —— 只有 1 Hz 这个
     汇聚点能同时看到。放在 1 Hz 节拍上开销可忽略，且与状态栏**同一次
     刷新**写入，不会出现"健康位与其它字段不同秒"的错位。

     ⚠️ 两类判据的时会语义不同，不要混：
       · present 标志（器件缺失）—— 开机时没应答 ⇒ **永久降级**（事实，不恢复）
       · 停滞 / 溢出           —— "当前是否正在发生" ⇒ **可自愈**（不 latch） */
  uint8_t sensor_health = 0u;
  if (!sensor_env_aht20_present()) {
    sensor_health |= GUI_HEALTH_AHT20_DOWN;
  }
  if (!sensor_env_bmp280_present()) {
    sensor_health |= GUI_HEALTH_BMP280_DOWN;
  }
  const heartbeat_liveness_t live = heartbeat_liveness();
  if (live.valid) {
    if ((live.stalled_mask & (1u << HB_SENSOR_ATTITUDE)) != 0u) {
      sensor_health |= GUI_HEALTH_IMU_DOWN;
    }
    /* 【第四梯队 · 心跳拆两源】任一条环境量心跳停滞 ⇒ 置 ENV_STALL。
       语义变化（本次有意收紧）：原先两器件共用一条源 ⇒ 只有"两个器件
       同时掉线"才置位；现在 AHT20 或 BMP280 **任一**掉线即置位 ——
       这正是"单器件掉线可见"的落地方式。 */
    if ((live.stalled_mask &
         ((1u << HB_ENV_AHT20) | (1u << HB_ENV_BMP280))) != 0u) {
      sensor_health |= GUI_HEALTH_ENV_STALL;
    }
  }
  /* FIFO 溢出判据 = "**本秒内**计数有没有增长"，不是"累计值 > 0"：
     累计值一旦 >0 就永远非 0，会把一次瞬时溢出永久显示成故障。
     （imu_source 的 lvl/max 是水位，ovf 才是丢帧计数。） */
  static uint32_t s_health_prev_ovf = 0u;
  if (s_imu_fifo_ready) {
    const uint32_t ovf_now = imu_source_get_status().overrun_count;
    if (ovf_now != s_health_prev_ovf) {
      s_health_prev_ovf = ovf_now;
      sensor_health |= GUI_HEALTH_IMU_OVERRUN;
    }
  }

  /* 【阶段 4.2】内部堆碎片主动告警 ⇒ 一并合成进健康位。
     复用既有的「健康位 → 屏幕标记 + 日志」机制，好处是不必新增一条观测接口，
     且碎片告警也因此**在屏幕上可见**（不只串口/errlog/MQTT 可见），
     与 P1-4 解决"静默降级"的初衷一致。 */
  if (diag_heap_frag().frag_active) {
    sensor_health |= GUI_HEALTH_HEAP_FRAG;
  }

  /* 【P1-4 演练】注入一个假的降级位，让"健康位 → 界面标记 + 日志"
     这条链路真的被执行一次。注入点必须在**状态刷新之前** ——
     放在之后会变成"界面按 0x00 刷新、日志按 0xXX 记录"，两条证据不同源。 */
#if APP_HEALTH_DRILL == 1
  sensor_health |= GUI_HEALTH_BMP280_DOWN;
#elif APP_HEALTH_DRILL == 2
  sensor_health |= GUI_HEALTH_IMU_DOWN;
#endif

  const gui_status_t status = {
      .rssi_dbm = wifi_get_rssi(),
      .wifi_connected = wifi_is_connected(),
      .uptime_s =
          (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS / 1000u),
      .imu_rate_hz = imu_rate_hz,
      .time_valid = time_ok,
      .hour = time_hour,
      .minute = time_min,
      .second = time_sec,
      .year = date_ok ? date_year : 0,
      .month = date_ok ? date_month : 0,
      .day = date_ok ? date_day : 0,
      .weekday = date_ok ? date_wday : 0,
      .sensor_health = sensor_health};
  gui_update_status(&status);

  /* 健康位**变化时**才打日志（不是每秒打）。
     屏幕上只有一个 "!" / 一个短码，**完整位图只在这一行**；
     放在这里与状态栏刷新同源，保证"屏幕显示什么、日志就写什么"。 */
  static uint8_t s_health_prev = 0xFFu; /* 0xFF = 本次开机还没报过 */
  if (sensor_health != s_health_prev) {
    if (sensor_health == 0u) {
      ESP_LOGI(TAG, "传感器健康位: 0x00 全部正常（%s）",
               (s_health_prev == 0xFFu) ? "首次检查" : "已恢复");
    } else {
      /* 最长 9+13+15+14+12+10 = 73 字节，缓冲 96 足够（无需截断处理） */
      char hb[96];
      snprintf(hb, sizeof(hb), "%s%s%s%s%s%s",
               (sensor_health & GUI_HEALTH_IMU_DOWN) ? "IMU_DOWN " : "",
               (sensor_health & GUI_HEALTH_IMU_OVERRUN) ? "FIFO_OVERRUN "
                                                        : "",
               (sensor_health & GUI_HEALTH_BMP280_DOWN) ? "BMP280_MISSING "
                                                        : "",
               (sensor_health & GUI_HEALTH_AHT20_DOWN) ? "AHT20_MISSING "
                                                       : "",
               (sensor_health & GUI_HEALTH_ENV_STALL) ? "ENV_STALLED " : "",
               (sensor_health & GUI_HEALTH_HEAP_FRAG) ? "HEAP_FRAG " : "");
      ESP_LOGW(TAG, "传感器健康位: 0x%02X %s", (unsigned)sensor_health, hb);
    }
    s_health_prev = sensor_health;
  }

  char time_text[12];
  if (time_ok) {
    /* 带上秒：1 Hz 日志里秒应逐行 +1（是"时间链路在走"的最直接证据），
       同时能核验 ② 页冒号秒闪的相位来源。 */
    snprintf(time_text, sizeof(time_text), "%02u:%02u:%02u",
             (unsigned)time_hour, (unsigned)time_min, (unsigned)time_sec);
  } else {
    snprintf(time_text, sizeof(time_text), "--:--:--");
  }
  ESP_LOGI(TAG,
           "wifi: %d dBm, time: %s, T: %.1fC, H: %.1f%%, P: %.1f kPa, "
           "IMU %dHz (roll %.1f pitch %.1f yaw %.1f)",
           wifi_get_rssi(), time_text, temperature, humidity, pressure,
           imu_rate_hz, roll, pitch, yaw);

#if APP_IMU_FIFO_SOURCE
  /* 【A-1 观测】FIFO 源生效后，把"取值路径健康度"并入这条 1 Hz 日志。
     这一行是判断"FIFO 是否真的在干活"的**唯一常驻证据**：
       · src=1      —— 标志已置位，主循环不再发 SPI（0 = 仍在直读兜底）
       · pub=N/s    —— 环缓发布速率，应 ≈ 100（传感器 FIFO 100 Hz）
       · bat=N/s    —— SPI 批读次数，应 ≈ 2（水印 50 帧 / 100 Hz = 500 ms）
       · ovf / err  —— > 0 说明读得慢 / 读失败，需立刻关注
     三者同时看才能区分"数据在流但取值慢"与"任务根本没跑"。 */
  if (s_imu_fifo_ready) {
    static uint32_t s_prev_pub = 0u, s_prev_bat = 0u, s_prev_ovf = 0u,
                    s_prev_err = 0u;
    const imu_source_status_t fs = imu_source_get_status();
    ESP_LOGI(TAG,
             "  └ FIFO src=1 pub=%u/s bat=%u/s ovf=%u(+%u) err=%u(+%u) "
             "lvl=%u max=%u",
             (unsigned)(fs.published - s_prev_pub),
             (unsigned)(fs.batch_count - s_prev_bat), (unsigned)fs.overrun_count,
             (unsigned)(fs.overrun_count - s_prev_ovf),
             (unsigned)fs.read_error_count,
             (unsigned)(fs.read_error_count - s_prev_err),
             (unsigned)fs.last_level_words, (unsigned)fs.max_level_words);
    s_prev_pub = fs.published;
    s_prev_bat = fs.batch_count;
    s_prev_ovf = fs.overrun_count;
    s_prev_err = fs.read_error_count;
  }
#endif

  /* 【阶段 0 观测】长期采样点：app_main 在引导结束后已自删，这里承接
     "运行期持续记录栈/堆水位"的职责，与 1 Hz 状态日志同频。
     这正是回答"PSRAM+CLIB malloc 会不会长期碎片化"所必需的数据源。 */
  diag_periodic();

  /* 【阶段 2b / 第四梯队】心跳统计。**四条**流水线的累计成功产出次数放在同一条
     日志里，便于一眼看出"哪条没在动"：
       hb_sensor_attitude 应约 20/s（每拍 +1）
       hb_env_aht20       每个 5s 测量周期 +1（≈0.2 Hz）
       hb_env_bmp280      每个 5s 测量周期 +1（≈0.2 Hz）
       hb_wifi_link       约每 10s +1（稳态检查节拍）
     ⚠️ 拆两源前的口径是"hb_env_measurement 每 5s 周期 **+2**（0.4 Hz）"，
        判读时要靠"增量是不是偶数"**反推**是哪一个器件掉了；现在两条源各自
        独立，直接看是哪一条停了即可（见 heartbeat.h 的 HB_ENV_AHT20 注释）。
     heartbeat_report() 内部还会做两件事：逐源检查是否停滞（超阈值打 E 级
     「假活告警」），以及把阶段 2a 的 TWDT ISR 事件搬运到 RTC 黑匣子。 */
  heartbeat_report();

  /* 【第四梯队 · R5】并发量化判据 —— 这是 R5 剩余两条"先补判据"的落地。
     R5 第 1 条（跨核 IPI / 缓存抖动）与第 3 条（LVGL 锁竞争上界）此前都判为
     "无可观测手段"，本行就是补上的那个手段，三个量各自回答一个问题：
       · core1 拍间隔 max（目标 50 ms）—— core1 被 core0/兄弟任务拖长的最坏值；
       · LVGL 锁 max / 极值（µs）—— 取锁等待的**长尾**（均值会把尖峰摊平，
         而锁竞争的全部危害都在尖峰上：它直接加进本任务的单拍耗时）；
       · 取锁 / 超时次数 —— 超时非 0 表示确有调用点没拿到锁（该次业务被跳过）。
     ⚠️ 本行只**观察**、不改变任何行为；这里不设阈值、不告警 ——
        阈值要等实测数据出来后再定（"先补判据再决定动不动"的原意）。 */
  {
    uint32_t lock_max_us = 0u, lock_worst_us = 0u, lock_cnt = 0u, lock_to = 0u;
    gui_lock_stats(&lock_max_us, &lock_worst_us, &lock_cnt, &lock_to);
    ESP_LOGI(TAG,
             "  └ 并发: core1 拍间隔 常规 max=%u ms / 含汇聚块 max=%u ms "
             "| LVGL 锁 max=%u us 极值=%u us 取锁=%u 超时=%u",
             (unsigned)gap_max_plain_ms, (unsigned)gap_max_report_ms,
             (unsigned)lock_max_us, (unsigned)lock_worst_us,
             (unsigned)lock_cnt, (unsigned)lock_to);
  }

#if APP_GYRO_TEMPCAL
  /* ── 温漂标定进度：仅在采集会话进行中打印，避免稳态刷屏 ──
     目的：现场肉眼确认"点有没有在攒、温度有没有在爬"。
     一个会话通常 3~5 分钟（6 点 × 30s + 拟合），完成后自动静默。
     拟合成功/失败都会各自打一条日志（见 gyro_tempcal.c）。 */
  {
    const gyro_tempcal_status_t tc = gyro_tempcal_get_status();
    if (tc.session_active) {
      ESP_LOGI(TAG,
               "温漂标定中: 点数 %u/%u, 芯片温度 %.1fC, 已试 %u 轮(失败 %u)",
               (unsigned)tc.points_collected,
               (unsigned)GYRO_TEMPCAL_POINTS_PER_COMBO, tc.last_temp_c,
               (unsigned)tc.combos_done, (unsigned)tc.combos_failed);
    } else if (tc.valid) {
      /* 稳态：低频确认修正量仍在被施加（每 1s 一条，与其它状态行同频；
         数值含义 = 当前温度相对模型参考温度扣掉的三轴零偏量）。 */
      ESP_LOGD(TAG, "温漂修正量: X %+.3f Y %+.3f Z %+.3f dps",
               tc.current_bias[0], tc.current_bias[1], tc.current_bias[2]);
    }
  }
#endif /* APP_GYRO_TEMPCAL */

  /* 【阶段 0.5】把 1 Hz 诊断粒度的结论镜像进 PSRAM 环形区。
     为什么值得单独存：这条行是**唯一的**"业务全貌"时间序列
     （RSSI/温度/湿度/气压/IMU 频率/姿态角）。RTC 黑匣子只存计数与水位，
     存不下它；而它恰恰是判断"现场那一刻发生了什么"最直接的证据。
     8h soak 实测该行约占日志总量的 1/3，32 KB 窗口仍可覆盖约 90 s。 */
  ringlog_writef("MAIN",
                 "wifi=%ddBm time=%s T=%.1fC H=%.1f%% P=%.1fkPa IMU=%dHz",
                 wifi_get_rssi(), time_text, temperature, humidity, pressure,
                 imu_rate_hz);
}

/* ── M8-1 增量1：主循环实际执行耗时（文件级，diag 1Hz 快照读取）────────────
   口径：work = 单拍从唤醒到收尾的真实执行耗时（含业务与 I2C/SPI 等待），
   与 gap（拍间隔）分口径。overruns = 执行 >50ms 的拍数（缺拍风险代理）。
   热路径只更新极值/计数：32 位字段、无打印、无分配、无锁（单写者任务）。 */
static uint32_t s_rt_cycles = 0u;
static uint32_t s_rt_work_max_plain_us = 0u;
static uint32_t s_rt_work_max_report_us = 0u;
static uint32_t s_rt_work_over_50ms = 0u;

static void sensor_display_task(void *pvParameters) {
  ESP_LOGI(TAG, "Sensor/Display task started on core %d", xPortGetCoreID());

  /* ── ① 设备就绪（I2C / BMP280 / AHT20 / LSM6DS3 / 零偏 / 温漂 / IMU FIFO）──
     全部细节见 sensor_display_bringup()；返回 false 表示 I2C 总线级失败，
     本任务后续环节都不可能推进 ⇒ 直接结束（与原实现的 `return;` 等价）。 */
  float boot_env_temp = 0.0f;
  float boot_env_hum = 0.0f;
  bool boot_env_ok = false;
  bool imu_ok = false;
  if (!sensor_display_bringup(&boot_env_temp, &boot_env_hum, &boot_env_ok,
                              &imu_ok)) {
    return;
  }

  /* 引导阶段已首采一次（见上面的 AHT20 段）⇒ 直接用它的结果初始化，
     主界面第一帧就有温湿度，不必等主循环 5s 边界。气压仍由主循环的
     BMP280 forced 转换出值（首采只做 AHT20，方案 A 不改气压路径）。 */
  float temperature = boot_env_temp;
  float humidity = boot_env_hum;
  float pressure = 0.0f;
  bool env_temp_valid = boot_env_ok; /* AHT20 是否已成功读到过值 */

  /* 【锚点 A5】主循环 50ms 节拍（哨兵断点放在这里的常驻行：1 Hz ⇒ GDB 的
     continue 最多等 ~1 s，不会因为断点被删光而永久挂住）。
     每拍：一次 SPI 事务读回 14 字节 IMU 帧 → 互补滤波解算姿态 → 刷 GUI，
           并顺带轮询 AHT20 / BMP280 结果（均非阻塞，没转换完就跳过本拍）；
     每 20 拍（1s）：采样率统计 + WiFi RSSI + 状态栏 + 串口日志（用缓存值）；
     每 100 拍（5s）：触发 AHT20 与 BMP280 各一次（只发命令，不等结果）。
     gui_* 接口自带互斥锁与变化节流，这里不直接调用任何 LVGL 函数。
     单拍不让出上限：正常 ~50ms；最坏 = 一次 I2C 事务取锁失败
     （CONFIG_I2CDEV_TIMEOUT=1000）⇒ 1000ms，且每拍至多一次事务。 */
  const TickType_t period = pdMS_TO_TICKS(50);
  TickType_t last_wake = xTaskGetTickCount();
  TickType_t rate_window_start = last_wake; /* 采样率统计窗口起点 */
  uint32_t tick = 0;
  uint32_t imu_frame_cnt = 0;
  float roll = 0.0f, pitch = 0.0f, yaw = 0.0f;

  /* ── 互补滤波积分步长 dt ──
     原来写死 0.05f，隐含假设"每拍一定正好间隔 50ms"。该假设不成立：
       · vTaskDelayUntil 只保证"不早于"目标时刻唤醒，被高优先级任务抢占后
         实际间隔会变长（LVGL 刷屏、USB-Serial-JTAG 任务都会抢占）；
       · 一旦某拍被拖长而 dt 仍按 0.05 积分，陀螺积分项就系统性偏小，
         roll/pitch 会朝加速度校正方向漂，姿态逐渐失真。
     现在用 esp_timer_get_time()（µs，64 位单调）实测相邻两拍的真实间隔。
     钳位下限 1ms：防首拍 dt=0 或时间源异常导致光积分不出东西；
     钳位上限 100ms：防长时间滞回（看门狗复位前、断点停留）后
                     "一拍补几十拍"式积分，那会把姿态甩到离谱值。
     注：断点调试时 GDB 停住的时长同样会被计入 dt，上限钳位在此正是兜底。
     限值宏 IMU_DT_MIN_S / IMU_DT_MAX_S 定义在上方；钳位函数改用共享的
     gui_clampf()（见上方去重说明）。 */
  int64_t last_imu_us = esp_timer_get_time();

  /* 【第四梯队 · R5-1】core1 主循环**最大拍间隔**（跨核 IPI / 缓存抖动的可观测代理）。
     R5 第 1 条（WiFi 射频中断与 SNTP 回调在 core0 产生跨核 IPI、污染 core1 缓存）
     一直判为"无观测手段可量化"。拍间隔就是它的**可见后果**：
     本任务目标 50 ms 一拍，任何来自 core0 的干扰、任何兄弟任务抢占、
     任何长 I2C/SPI 事务，都会把某一拍拉长 ⇒ 窗口内取最大值即可量化，
     不需要（也无法）直接去数 IPI。
     ⚠️ 与互补滤波的 dt 不是同一个量：dt 被钳在 [1ms, 100ms]，被钳掉的
        那部分恰恰是这里要看的东西 ⇒ 本值取**未钳位**的真实间隔。

     🔴 **必须分两桶统计（首次实测后加的）**：第一版只记一个 max，实测
     中位数 87 ms 看着像"每拍都超标"，其实是被一个**确定性成本**带偏了 ——
     每 1 Hz 窗口里恰好有一拍要跑汇聚块（打 7 行日志 + diag + 心跳 + 并发），
     那一拍必然长于其余 19 拍。把它和"常规拍"混在一起统计，就等于让
     1 Hz 的成本掩盖掉真正想看的随机干扰。因此：
       · plain   —— **常规拍**的最大间隔 ⇒ 这才是 R5-1 要的量（随机干扰）；
       · report  —— **含 1 Hz 汇聚块那一拍**的最大间隔 ⇒ 确定性成本，单列。
     判读：plain 长期贴着 report 的值 ⇒ 干扰无处不在（真问题）；
           plain 明显小于 report ⇒ 长尖峰只来自汇聚块本身（预期，非故障）。 */
  int64_t last_loop_us = esp_timer_get_time();
  uint32_t gap_max_plain_ms = 0u;  /* 常规拍 */
  uint32_t gap_max_report_ms = 0u; /* 含 1 Hz 汇聚块的拍 */
  bool last_had_report = false;    /* 上一拍是否跑了汇聚块（决定本拍进哪个桶） */

  /* ── M8-1 增量1（只读诊断）：单拍**实际执行耗时**，与 gap（拍间隔）分口径 ──
     gap_max 是两拍之间的间隔（含 vTaskDelayUntil 等待），不代表任务忙了多久。
     这里在每拍收尾（vTaskDelayUntil 之前）取 esp_timer 差值 = 真实执行耗时，
     按同一 plain/report 分桶取最大值；执行 >50ms 计入 work_over_50ms（执行>50ms 拍数；非严格漏周期，1Hz 汇聚拍必然命中；真实漏拍看 gap）。
     热路径只更新极值/计数，无打印无分配。 */
  while (1) {
    /* 【第四梯队 · R5-1】本拍与上一拍的真实间隔（未钳位），按"上一拍是否
       含汇聚块"分桶取最大值。放在循环**最前**：这样计时窗口覆盖了上一拍
       末尾的 vTaskDelayUntil 与本次调度的全部等待时间。 */
    {
      const int64_t loop_now_us = esp_timer_get_time();
      const uint32_t gap_ms = (uint32_t)((loop_now_us - last_loop_us) / 1000);
      last_loop_us = loop_now_us;
      if (last_had_report) {
        if (gap_ms > gap_max_report_ms) {
          gap_max_report_ms = gap_ms;
        }
      } else if (gap_ms > gap_max_plain_ms) {
        gap_max_plain_ms = gap_ms;
      }
      last_had_report = false; /* 本拍自己还没跑过汇聚块 */
    }
    /* ── 按键事件处理（非阻塞）──
       事件由 button_ctl 的转发回调（跑在 iot_button 内部任务里）投进队列，
       在这里（**主循环自己的任务上下文**）取出并处理。

       为什么绕这一圈而不在回调里直接干活：
         回调不在本任务线程，直接碰 LVGL 会踩线程安全（本项目 LVGL 走
         esp_lvgl_port，必须持锁）；直接做耗时操作还会阻塞 iot_button
         的内部任务、拖垮去抖。转发一层把两件事解耦，详见 button_ctl.h。

       当前动作 = 只打日志（保持与迁移前一致的可见性）。
       下一步「按键跳转第三页面」就在这个 switch 里加分支调 gui 接口 ——
       此处是主循环上下文，调 LVGL 相关的 gui_* 封装是安全的。

       ⚠️ 这里**一次排空**，不是"每拍只取一条"（实测踩过的坑）：
         本循环 period = 50 ms（20 Hz）。原先每拍只取一条，前提是
         "人手操作不会积压" —— 那前提**只对边沿事件成立**。
         iot_button 的「长按保持」是驱动侧 50 Hz 的**周期性状态**，
         50 ms 只取一条时净积压 30 条/s，实测长按约 0.5 s 后队列即满，
         随后松手发出的「长按抬起/抬起/按压结束」被整批丢弃。
         现在两层防护：
           ① button_ctl 侧已把 LONG_HOLD 改为状态合并（不进队列）；
           ② 这里再排空一次作纵深防御。
         ⚠️ 用**有界**循环（上限 8 条/拍）而不是 `while (poll(...))`：
         长按期间每次 poll 都可能返回一条合并后的 LONG_HOLD，
         无界循环理论上会被它牵着走；有界上限同时保证单拍不会因此变长。 */
    {
      button_ctl_event_t btn_evt;
      for (int n = 0; n < 8 && button_ctl_poll_event(&btn_evt); ++n) {
        switch (btn_evt) {
        /* 【P0-2】单击 = 翻页：主界面 ↔ 姿态仪全屏页。
           这是用户可感知的语义动作 ⇒ 打日志 + 执行动作。 */
        case BUTTON_CTL_EVT_CLICK: {
          ESP_LOGI(TAG3, "按键事件：%s", button_ctl_event_name(btn_evt));
          const gui_page_t page_now = gui_page_toggle();
          ESP_LOGI(TAG3, "当前页面：%s", (page_now == GUI_PAGE_ATTITUDE)
                                           ? "姿态仪全屏页"
                                           : "主界面");
          break;
        }
        /* ④ LoRa 信息屏入口（2026-11-14）：GPIO4 **双击**进 / 出。
           选中双击而不是单击，是因为单击已承载已验收的 ②↔③ 翻页语义，
           改它会破坏用户手感；DOUBLE_CLICK 原先只打日志、无任何动作，
           是最干净的挂载点。OFF 构建下 gui_lora_screen()==NULL，
           gui_page_show() 会拒绝切入 ⇒ 双击只是打一行日志，行为不变。
           ⚠️ iot_button 报双击时可能伴随一次 CLICK 先翻页，最终落点仍由
              这里的 show(LORA) 决定，不需要额外屏蔽。 */
        case BUTTON_CTL_EVT_DOUBLE_CLICK: {
          ESP_LOGI(TAG3, "按键事件：%s", button_ctl_event_name(btn_evt));
          if (gui_page_get() == GUI_PAGE_LORA) {
            ESP_LOGI(TAG3, "GPIO4 双击：退出 ④ LoRa 信息屏");
            gui_page_show(GUI_PAGE_MAIN);
          } else {
            ESP_LOGI(TAG3, "GPIO4 双击：进入 ④ LoRa 信息屏");
            gui_page_show(GUI_PAGE_LORA);
          }
          break;
        }
        /* 只对"用户可感知的语义动作"打日志；按下/抬起/保持这类
           中间态事件量大且无信息量，静默跳过（迁移前是 8 种全打）。 */
        case BUTTON_CTL_EVT_LONG_START:
        case BUTTON_CTL_EVT_LONG_UP:
          ESP_LOGI(TAG3, "按键事件：%s", button_ctl_event_name(btn_evt));
          break;
        default:
          break;
        }
      }
    }

#if APP_EC11_TEST
#if APP_EC11_AUTOSHOW
    /* 诊断模式（默认关闭）：引导页结束后自动切到 ③ 测试屏一次。
       用于在无人按键的情况下验证「建屏 → lv_screen_load → 首帧刷新 →
       持续 20 Hz 刷新」这条链路不会崩。正常交付 -DAPP_EC11_AUTOSHOW=0。 */
    {
      static bool s_autoshow_done = false;
      if (!s_autoshow_done && !gui_boot_active()) {
        s_autoshow_done = true;
        ESP_LOGW(TAG3, "诊断模式：上电自动切入 ③ EC11 测试屏");
        gui_page_show(GUI_PAGE_EC11);
      }
    }
#endif

    /* ── EC11 按键入口（SW = GPIO6）────────────────────────────────────
       EC11 的 A/B 相在 GPIO5/15、SW 在 GPIO6，与 GPIO4 外接按键模块互不冲突；
       外接按钮(GPIO4)与 EC11 自带 SW 各自驱动切页，互不影响。

       事件由 ec11_probe 的 10 ms 采集任务投队列，在**本主循环任务**里
       消费后才调 gui_page_show()，与 button_ctl 的转发约定完全一致：
       不在采集任务里碰 LVGL，不在回调里做切屏。

       交互约定（详见 docs/ec11-屏幕测试与按键入口.md）：
         · 短按 CLICK       → 非测试屏时「一键进入第三屏」；
                              已在测试屏时复位计数 / 三项检查。
         · 长按 LONG_PRESS  → 测试屏内返回主界面；
                              非测试屏时切换 ② 主界面 ↔ ③ 姿态页。
         · PRESS / LONG_RELEASE 只刷新屏上「按键状态」，不切屏
           ⇒ 长按退出后松手不会再误触一次，切换稳定。
       ⚠️ 有界排空（8 条/拍），与上方 button_ctl 同样的纵深防御。
       🔴 2026-11-13 路由：仅 EC11_ROUTE_LEGACY 消费这些事件。
          未来菜单页把路由切到 EC11_ROUTE_LVGL 后，SW 由 LVGL read_cb
          映射成 LV_KEY_ENTER；此处必须跳过，否则一次短按既切屏又触发
          焦点控件（双重响应）。LEGACY 是默认值 ⇒ 现有行为零变化。 */
    if (ec11_probe_get_route() == EC11_ROUTE_LEGACY) {
      ec11_event_t ec_evt;
      for (int n = 0; n < 8 && ec11_probe_poll_event(&ec_evt); ++n) {
        const gui_page_t pg = gui_page_get();
        switch (ec_evt) {
        case EC11_EVT_CLICK:
          if (pg == GUI_PAGE_EC11) {
            ESP_LOGI(TAG3, "EC11 SW 短按：复位计数与检查项");
            ec11_probe_reset();
          } else {
            ESP_LOGI(TAG3, "EC11 SW 短按：进入 ③ EC11 测试屏");
            gui_page_show(GUI_PAGE_EC11);
          }
          break;
        case EC11_EVT_LONG_PRESS:
          if (pg == GUI_PAGE_EC11) {
            ESP_LOGI(TAG3, "EC11 SW 长按：返回主界面");
            gui_page_show(GUI_PAGE_MAIN);
          } else {
            ESP_LOGI(TAG3, "EC11 SW 长按：切换主界面 / 姿态页");
            gui_page_toggle();
          }
          break;
        default:
          /* PRESS / LONG_RELEASE 只由快照刷新到屏幕，不参与切屏 */
          break;
        }
      }
    }

    /* ③ EC11 测试屏：20 Hz 刷新。只在可见时取 LVGL 锁，
       避免给其它页面引入额外锁竞争（CONFIG_LV_DEF_REFR_PERIOD=33 ms）。 */
    if (gui_page_get() == GUI_PAGE_EC11) {
      ec11_snapshot_t ec_snap;
      ec11_probe_get_snapshot(&ec_snap);
      gui_ec11_update(&ec_snap);
    }
#endif

    /* ④ LoRa 信息屏：与 ③ 同频刷新，仅在本页可见时取 LVGL 锁。
       OFF 构建下该页永远不可达 ⇒ 空 stub 不会被调用到，零开销。 */
    if (gui_page_get() == GUI_PAGE_LORA) {
      lora_snapshot_t lora_snap;
      lora_probe_get_snapshot(&lora_snap);
      gui_lora_update(&lora_snap);
    }

    /* ── IMU 采样 + 姿态解算 ──
       取数路径由 APP_IMU_FIFO_SOURCE 选择：
         · FIFO 路径：imu_source 任务已在后台按 100 Hz 批采并发布，
           这里只做一次**内存读**（无锁、无 SPI、无阻塞）；
         · 直读路径：本拍发一次 14 B SPI 事务（改动前的原始行为）。
       两条路径产出的数据语义完全一致（都已换算、都已扣驱动零偏），
       所以下面的姿态解算代码对两者**完全共用**。 */
    const int64_t now_imu_us = esp_timer_get_time();
    if (imu_ok) {
      lsm6ds3_accel_t acc_cal;
      lsm6ds3_gyro_t gyro_cal;
      float chip_temp_c = 0.0f;
      bool have_frame = false;
      bool imu_fresh = false; /* M8-1.4：FIFO 路径下本拍是否读到新发布样本 */

#if APP_IMU_FIFO_SOURCE
      /* ── FIFO 路径（纯内存读，无 SPI、无阻塞、无锁）──
         ⚠️⚠️ 这里**不能**写 `if (s_imu_fifo_ready) { 取帧 }` ——
         那是一个逻辑死锁（实机定位到的第二个坑，比 SPI 并发更隐蔽）：

             if (s_imu_fifo_ready)  ...取帧, 成功则 have_frame = true
             if (have_frame && !s_imu_fifo_ready) ...置位 ready
             if (!have_frame) ...直读, have_frame = true

         置位判据在直读**之前**，而唯一能置位的条件 `have_frame`
         又只能由"已经进过取帧分支"来提供 —— 鸡生蛋：
             ready 为假 ⇒ 取帧分支被跳过 ⇒ have_frame 为假
             ⇒ 置位分支不执行 ⇒ ready 永远为假。

         实测现象极具迷惑性：**不崩溃、不告警、IMU 稳定停在 20 Hz**，
         同时 FIFO 任务确实发布过 150 帧（`get_latest` 返回 ESP_OK、
         `seq_probe=150`）—— 数据就在环缓里，主循环却永远取不到。

         正解：取帧**无条件进行**（它只是一次内存拷贝 + seq 校验，
         纳秒级成本，失败时返回 ESP_ERR_INVALID_STATE，无副作用），
         取到就置位。这样"首次成功取到帧"既是判据本身、又是判据的来源。 */
      {
        imu_sample_t smp;
        bool fresh = false;
        if (imu_source_get_latest(&smp, &fresh) == ESP_OK) {
          /* M8-1.4：只把"未超龄"的发布样本当作当前可用帧。
             smp.timestamp_us 是软件处理并发布的时刻（非硬件采样时间戳），
             用它判断"多久没有新发布"：>1500ms 视为 FIFO 发布已停滞。 */
          const int64_t age_us = (int64_t)now_imu_us - smp.timestamp_us;
          if (age_us <= IMU_SAMPLE_STALE_US) {
            have_frame = true;
            imu_fresh = fresh;
            acc_cal.x_g = smp.accel_g[0];
            acc_cal.y_g = smp.accel_g[1];
            acc_cal.z_g = smp.accel_g[2];
            gyro_cal.x_dps = smp.gyro_dps[0];
            gyro_cal.y_dps = smp.gyro_dps[1];
            gyro_cal.z_dps = smp.gyro_dps[2];
            chip_temp_c = smp.chip_temp_c;

            if (s_imu_stale_active) {
              s_imu_stale_active = false;
              ESP_LOGW(TAG, "IMU FIFO 样本恢复更新（age=%lld ms）",
                       (long long)(age_us / 1000));
            }

            /* 首次取到帧 ⇒ 此刻才敢宣布"FIFO 路径真的可用"，
               从下一拍起主循环彻底不再发 SPI。
               置位必须**在成功取到数据之后**，这是本标志防"静默失效"的
               关键（见其声明注释）：若 INT1 没接 / 任务没跑，这里永远
               取不到帧，标志保持 false，自动回退直读，姿态不会冻结。 */
            if (!s_imu_fifo_ready) {
              s_imu_fifo_ready = true;
              const imu_source_status_t st = imu_source_get_status();
              ESP_LOGI(TAG,
                       "IMU FIFO 路径确认可用（首帧已产出）：已发布 %u 帧、"
                       "批读 %u 次、溢出 %u、错误 %u",
                       (unsigned)st.published, (unsigned)st.batch_count,
                       (unsigned)st.overrun_count, (unsigned)st.read_error_count);
            }
          } else if (s_imu_fifo_ready) {
            /* FIFO 路径已确认可用，但距上次发布已超过阈值：
               不再把旧样本当新帧（不进姿态解算/不计帧/喂心跳），
               由心跳 2s 预算与超龄日志暴露故障。 */
            if (!s_imu_stale_active) {
              s_imu_stale_active = true;
              ESP_LOGE(TAG,
                       "IMU FIFO 样本超龄（age=%lld ms > %lld ms）：暂停姿态更新，"
                       "等待恢复",
                       (long long)(age_us / 1000),
                       (long long)(IMU_SAMPLE_STALE_US / 1000));
            }
          }
        }
        /* 取不到（环缓还空着）⇒ have_frame 保持 false，本拍走直读兜底。
           这是冷启动最初 0~500 ms（等第一个水印）的正常状态，不是错误。 */
      }
#endif /* APP_IMU_FIFO_SOURCE */


      /* 直读路径。两种情况下会走到：
         · 编译期就选了直读（APP_IMU_FIFO_SOURCE=0）；
         · FIFO 源启动失败 ⇒ s_imu_fifo_ready 为 false ⇒ 自动回退。

         ⚠️⚠️ 必须持「总线锁」——这是 A-1 双跑最凶的一个坑：
         即便 s_imu_fifo_ready 还是 false（FIFO 尚未产出首帧），
         imu_source 的**后台任务已经起来了**，正在用同一个
         spi_device_t 跑 spi_device_transmit()。LSM6DS3 驱动内部
         没有互斥量，两个任务同时提交事务会让 SPI 驱动的事务队列
         错配 ⇒ spi_master.c 的 `assert(ret_trans == trans_desc)`
         触发 panic ⇒ 设备每 1~5 s 重启一次。

         超时取 50 ms（= 主循环一拍）：拿不到锁说明 FIFO 任务正忙，
         本拍跳过姿态更新即可（下一拍再说），**绝不能阻塞等待**，
         否则 I2C 的 1 s 超时叠加起来会把整拍拖长、拖垮采样率。 */
      if (!have_frame
#if APP_IMU_FIFO_SOURCE
          && !s_imu_fifo_ready /* M8-1.4：FIFO 已确认可用后，超龄不得用直读兜底掩盖停滞 */
#endif
      ) {
#if APP_IMU_FIFO_SOURCE
        const bool bus_locked = imu_source_lock_bus_ex(50u, IMU_LOCK_CALLER_SENSOR);
        if (bus_locked) {
#endif
          lsm6ds3_frame_t frame;
          if (lsm6ds3_read_all(s_lsm6ds3, &frame) == ESP_OK) {
            have_frame = true;
            /* 单位换算与零偏扣除都在驱动里做（灵敏度自动跟随量程，这里不再
               硬编码 0.061 mg/LSB / 8.75 mdps/LSB）。
               read_all() 已用一次事务读回温度+陀螺+加速度原始码，所以这里用
               from_raw + apply_bias，而不是再单读一次陀螺仪——两者结果完全一致，
               lsm6ds3_read_gyro_calibrated() 只是多一次 SPI 事务的版本。
               未校准成功时 apply_bias 是空操作（零偏全 0）。 */
            lsm6ds3_accel_from_raw(s_lsm6ds3, &frame.accel, &acc_cal);
            lsm6ds3_gyro_from_raw(s_lsm6ds3, &frame.gyro, &gyro_cal);
            lsm6ds3_gyro_apply_bias(s_lsm6ds3, &gyro_cal);

            /* 芯片温度：与陀螺/加速度同一次 SPI 事务读回（frame.temperature_raw），
               换算 25 + raw/16 (℃)（见 lsm6ds3.h 的字段注释）。
               ⚠️ 这里用的是**芯片温度**而不是 AHT20 的环境温度 —— 温漂的物理
                  来源是陀螺硅片自身的温度，两者在自发热工况下能差十几度。
               片内温度传感器的绝对精度一般（±2℃ 量级），但本模型只需要
               它的**相对变化**，而相对变化的线性度远好于绝对精度，够用。 */
            chip_temp_c = 25.0f + (float)frame.temperature_raw / 16.0f;
          }
#if APP_IMU_FIFO_SOURCE
          imu_source_unlock_bus();
        }
        /* 未取到锁 ⇒ 本拍静默跳过（不置 have_frame），
           下一拍重试；连续发生说明总线争用异常，靠 FIFO 溢出计数暴露。 */
#endif
      }

      if (have_frame) {
        imu_frame_cnt++;

        /* ── 「零偏 - 温度」修正（在驱动固定零偏之上叠加）──
           级联关系：驱动扣的是"开机温度下"的整体零偏，本模块扣的是
           "当前温度相对模型参考温度的增量"。两者不重复（见头文件说明）。
           feed() 是**无阻塞**的：它只是把样本累加进平均窗口、到边界时
           结算一个标定点；拟合+落盘只在攒够点时发生一次。

           姿态判据传的是**上一拍的** roll/pitch：本拍的新值在下面才算出来，
           而 20 Hz 的一拍延迟对 1 s 的采样窗口（20 帧）毫无影响。
           这样安排是为了让 feed() 保持在"换算完就喂"的位置，
           不必把温度修正逻辑拆到循环后半段去。 */
#if APP_GYRO_TEMPCAL
        {
          const float accel_mag_g =
              sqrtf(acc_cal.x_g * acc_cal.x_g + acc_cal.y_g * acc_cal.y_g +
                    acc_cal.z_g * acc_cal.z_g);
          const float gyro_dps[3] = {gyro_cal.x_dps, gyro_cal.y_dps,
                                     gyro_cal.z_dps};
          float gyro_temp_fixed[3] = {gyro_cal.x_dps, gyro_cal.y_dps,
                                      gyro_cal.z_dps};

          const bool tc_committed = gyro_tempcal_feed(
              chip_temp_c, gyro_dps, accel_mag_g, roll, pitch);
          if (tc_committed) {
            /* 拟合成功：给引导页/串口一条结论（引导页可能已切走，无副作用） */
            boot_flow_log_line("温漂模型标定完成！", true);
            ringlog_writef("GYROCAL", "温漂模型已更新并落盘");
          }

          (void)gyro_tempcal_apply(chip_temp_c, gyro_temp_fixed);
          gyro_cal.x_dps = gyro_temp_fixed[0];
          gyro_cal.y_dps = gyro_temp_fixed[1];
          gyro_cal.z_dps = gyro_temp_fixed[2];
        }
#endif /* APP_GYRO_TEMPCAL */

        const float ax = acc_cal.x_g;
        const float ay = acc_cal.y_g;
        const float az = acc_cal.z_g;
        const float gx = gyro_cal.x_dps;
        const float gy = gyro_cal.y_dps;
        const float gz = gyro_cal.z_dps;

        /* 加速度给出的重力方向角 */
        const float roll_acc = atan2f(ay, az) * 57.29578f;
        const float pitch_acc =
            atan2f(-ax, sqrtf(ay * ay + az * az)) * 57.29578f;

        /* 互补滤波（alpha = 0.98）：陀螺积分给高频，加速度做低频校正。
           dt 用本拍实测间隔（见循环外说明），不再写死 0.05f。 */
        const float dt = gui_clampf((float)(now_imu_us - last_imu_us) * 1e-6f,
                                    IMU_DT_MIN_S, IMU_DT_MAX_S);
        last_imu_us = now_imu_us;
        roll = 0.98f * (roll + gx * dt) + 0.02f * roll_acc;
        pitch = 0.98f * (pitch + gy * dt) + 0.02f * pitch_acc;
        /* 无磁力计：航向只能靠积分，所以零偏残差会直接变成航向漂移。
           现在零偏被扣了两层：驱动里的开机固定校准 + 上面的温度模型。
           温度模型的斜率残差仍在（拟合噪声、模型阶数），只是把"随温度
           单调累积的确定性慢漂"压掉，随机漂移依旧存在且必须靠磁力计才能
           根治 —— 本模块解决的是前者。 */
        yaw += gz * dt;
        if (yaw >= 180.0f) {
          yaw -= 360.0f;
        } else if (yaw < -180.0f) {
          yaw += 360.0f;
        }

        const gui_attitude_t attitude = {.roll_deg = roll,
                                         .pitch_deg = pitch,
                                         .yaw_deg = yaw,
                                         .accel_x_g = ax,
                                         .accel_y_g = ay,
                                         .accel_z_g = az,
                                         .valid = true};
        gui_update_attitude(&attitude);

        const gui_gyro_t gyro = {.gyro_x_dps = gx,
                                 .gyro_y_dps = gy,
                                 .gyro_z_dps = gz,
                                 .valid = true};
        gui_update_gyro(&gyro);

        /* 【阶段 2b】L3 心跳：姿态流水线关口。
           放在这里（而不是循环末尾）是**本模块存在的全部意义**：
           只有"帧读回成功 → 解算完成 → GUI 已接受"三件事都发生了，
           才算这条流水线真的产出了正确结果。
           若 lsm6ds3_read_all() 持续失败（传感器掉电 / SPI 被拉死），
           下面的 else 分支会接管，本行永不执行 ⇒ 2s 后 TWDT 告警
              "hb_sensor_attitude ... did not reset the watchdog in time"
           —— 而阶段 2a 的任务级订阅此刻毫无反应（任务仍在 50ms 节拍里
           正常喂狗）。这正是"任务活着但业务已死"的假活场景。 */
        /* M8-1.4 P1：FIFO 路径只在"有新发布样本"时喂姿态心跳：
           FIFO 按水印突发发布（~2 次/s），fresh 每次新发布会真一拍，
           喂狗间隔约 500 ms 远小于 2 s 预算；若 FIFO 停发，最后一次喂狗后
           2 s 由 heartbeat_report 报假活（不再被旧样本无限续命）。
           直读路径/启动期（s_imu_fifo_ready=false）每拍是实采样本，仍每拍喂。 */
        if (!s_imu_fifo_ready || imu_fresh) {
          heartbeat_feed(HB_SENSOR_ATTITUDE);
        }
      } else {
        /* 本拍没拿到可用的 IMU 数据。按**运行时**状态区分语义：
             · FIFO 路径已确认可用（s_imu_fifo_ready=true）：
               只可能是"FIFO 任务一时没跟上"，属正常抖动，静默跳过即可；
               心跳不喂 ⇒ 若持续 2s 仍无数据，TWDT 会以"业务假活"告警，
               无需在此刷屏。
             · 尚未确认 FIFO（含冷启动最初一段、以及 FIFO/INT1 静默失效）：
               说明这一拍走的就是直读，而直读失败了，必须告警
               （传感器掉电 / SPI 被拉死）。 */
        if (!s_imu_fifo_ready) {
          ESP_LOGW(TAG, "lsm6ds3_read_all failed（直读路径）");
        }
      }
    }

    const uint32_t tick_now = ++tick;

    /* ── ② 环境量轮询（AHT20 / BMP280，非阻塞）── */
    sensor_display_poll_env(&temperature, &humidity, &pressure,
                            &env_temp_valid);

    /* ── 每 1s：采样率统计 + 状态栏 + 健康位 + 日志 + 心跳（详见该函数）──
       环境量与姿态角按值传入（只读）；两个统计量按指针进出（函数内会清零/重置）。 */
    if (tick_now % 20u == 0u) {
      sensor_display_report_1hz(temperature, humidity, pressure, roll, pitch,
                                yaw, &imu_frame_cnt, &rate_window_start,
                                gap_max_plain_ms, gap_max_report_ms);
      /* 【R5-1】窗口读走即清零 ⇒ 1 Hz 行里的两个 max 都是"本秒内"的；
         并标出本拍含汇聚块，供下一拍的间隔分桶。 */
      gap_max_plain_ms = 0u;
      gap_max_report_ms = 0u;
      last_had_report = true;
    }

    /* ── 每 5s：触发 AHT20 与 BMP280 各一次转换（forced） ──
       环境温湿度时间常数是分钟级，1Hz 采样没有信息量，只会让 AHT20 长期处于
       ~10% 的测量占空比（还有轻微自热）。降到 0.2Hz 后占空比 ~2%。
       触发与读数分离：这里只发触发命令，值由上面那两段 poll 在 100ms（AHT20）
       或 30~40ms（BMP280）后读到并刷卡片。
     */
    if (tick_now % 100u == 0u) {
      if (!sensor_env_aht20_measuring()) {
        const esp_err_t ret_aht = sensor_env_start_aht20();
        if (ret_aht != ESP_OK) {
          /* 引导阶段就没应答过（sensor_env_aht20_present()=false）的芯片降为 D 级：
             开机已有 W 级说明，这里再每 5s 刷屏没有信息量 */
          if (sensor_env_aht20_present()) {
            ESP_LOGW(TAG, "AHT20 trigger failed (ret=%d), keeping last values",
                     ret_aht);
          } else {
            ESP_LOGD(TAG, "AHT20 未就绪，跳过本次触发 (ret=%d)", ret_aht);
          }
        }
      }

      /* BMP280 只发触发，不再在这里等转换完：
         原来的 vTaskDelay(2)+3×vTaskDelay(1) 最多让出 50ms，
         加上 I2C 取锁失败（CONFIG_I2CDEV_TIMEOUT=1000）最坏 3020ms，
         是全项目唯一单拍逼近看门狗阈值的路径。
         现在值由上面那段 poll 在 3~4 拍后读到并刷卡片。 */
      if (sensor_env_bmp280_present() && !sensor_env_bmp280_measuring()) {
        const esp_err_t ret_p = sensor_env_start_bmp280();
        if (ret_p != ESP_OK) {
          ESP_LOGW(TAG, "BMP280 trigger failed (ret=%d), keeping last values",
                   ret_p);
        }
      }

      env_publish(temperature, humidity, pressure, env_temp_valid);
    }

#if APP_TWDT_STARVE_DRILL
    /* 【P0-1 演练】时间到了就停止喂狗并让出 CPU，等 TWDT 触发 panic。
       ⚠️ 用 vTaskDelay 而**不是**忙等：忙等会让 IWDT(800ms) 抢先，
          复位原因会变成 5 而不是 6。APP_TWDT_STARVE_DRILL=0 时不参与编译。 */
    if (twdt_starve_drill_should_fire()) {
      ESP_LOGW(TAG, "【P0-1 演练】本任务停止喂狗，预期 ≤5s 后 TWDT → panic → 复位");
      for (;;) {
        vTaskDelay(pdMS_TO_TICKS(200));
      }
    }
#endif /* APP_TWDT_STARVE_DRILL */

    /* 【阶段 2】喂 TWDT。放在让出之前：语义是"这一拍的业务逻辑已经跑完
       并且状态正常"。周期 period=50ms，远小于 5s 超时。
       若本任务在此之前的任何环节卡死，这一行就不会执行 ⇒ 5s 后 TWDT 告警。 */
    twdt_feed("sensor");

    /* ── M8-1：本拍实际执行耗时（唤醒→收尾，含全部业务与 I2C/SPI 等待）── */
    {
      const uint32_t work_us =
          (uint32_t)((esp_timer_get_time() - last_loop_us) / 1u);
      s_rt_cycles++;
      if (last_had_report) {
        if (work_us > s_rt_work_max_report_us) s_rt_work_max_report_us = work_us;
      } else {
        if (work_us > s_rt_work_max_plain_us) s_rt_work_max_plain_us = work_us;
      }
      if (work_us > 50000u) s_rt_work_over_50ms++;
    }
    vTaskDelayUntil(&last_wake, period);
  }
}

/* ── 对外入口 ────────────────────────────────────────────────────────────────
   与 v1.17 及以前 app_main 里那段 xTaskCreatePinnedToCore(...) **逐参数相同**：
     · 任务体   sensor_display_task（static ⇒ 必须留在本文件内创建）
     · 名字     "sensor_display_task"（长度 19 > configMAX_TASK_NAME_LEN=16，
                这是"禁止 xTaskGetHandle 按名反查"那条实测陷阱的源头，见
                main.c 里 diag_task_register 的长注释 —— 名字不许改短，
                改了会让那份注释与实测证据失去对应关系）
     · 栈/优先级 SENSOR_TASK_STACK_SIZE(8192) / prio 3
     · 核       APP_CPU_NUM（core1 = 纯实时链）
   句柄按 out 参数回填，供 app_main 登记栈水位与订阅 TWDT（语义与原
   `&hdl_sensor` 完全一致）。 */
BaseType_t sensor_app_start(TaskHandle_t *out_handle) {
  return xTaskCreatePinnedToCore(sensor_display_task, "sensor_display_task",
                                 SENSOR_TASK_STACK_SIZE, NULL, 3, out_handle,
                                 APP_CPU_NUM);
}

/* ── M8-1 增量1：只读诊断快照（diag_periodic 1Hz 汇总调用）────────────────── */
void sensor_rt_get_stats(sensor_rt_stats_t *out) {
  if (out == NULL) return;
  out->cycles = s_rt_cycles;
  out->work_max_plain_us = s_rt_work_max_plain_us;
  out->work_max_report_us = s_rt_work_max_report_us;
  out->work_over_50ms = s_rt_work_over_50ms;
}
