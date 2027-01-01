/**
 * @file imu_source.h
 * @brief IMU 采样源：FIFO + INT1 硬件批采，主循环无 SPI 消费。
 *
 * ══════════════════════════════════════════════════════════════════════════
 * 要解决的问题
 * ══════════════════════════════════════════════════════════════════════════
 *
 * 改动前：`sensor_display_task` 主循环每拍（20 Hz）**亲自**发一次
 * `lsm6ds3_read_all()`（14 字节 SPI 事务）取 IMU 数据。也就是说：
 *
 *   · 主循环的**节奏被 SPI 事务绑架**：每拍必须等 SPI 回来才能继续；
 *   · 主循环与 LCD 共用 `LCD_HOST` 总线 ⇒ SPI 事务排队会直接拖慢刷屏；
 *   · 想提高采样率 ⇒ 只能提高主循环频率 ⇒ 刷屏和业务逻辑一起被拖累。
 *
 * 本模块把"取数据"这件事从主循环里**彻底剥离**：
 *
 *   硬件 FIFO（FIFO ODR 100 Hz 自动灌）→ INT1 水印中断 → 本模块的任务批量读出
 *   → 解帧后写入环形缓冲 → 主循环只做一次内存读（无 SPI）
 *
 * ══════════════════════════════════════════════════════════════════════════
 * 为什么这样能降低主循环的 SPI 占用
 * ══════════════════════════════════════════════════════════════════════════
 *
 *   · **事务次数降 10 倍**：原来 20 次/s × 14 B 小事务；
 *     现在 100 Hz ÷ 水印 50 帧 = **2 次/s** × 300 B 大事务。
 *     SPI 大事务的效率远高于小事务（省掉了每事务的 CS 拉低/命令字节开销）。
 *   · **主循环 SPI 占用归零**：主循环完全不再碰 SPI，
 *     每拍只做一次内存读（取"最新已发布帧"）。
 *   · **抖动解耦**：SPI 事务发生在独立任务里，即使某次事务被 LCD 抢占，
 *     也只是这一批数据晚几毫秒，不会拖慢主循环的 50 ms 节拍。
 *
 * ══════════════════════════════════════════════════════════════════════════
 * 并发模型：单写单读无锁环形缓冲
 * ══════════════════════════════════════════════════════════════════════════
 *
 * 写者：本模块的 FIFO 任务（唯一）
 * 读者：主循环（唯一，通过 imu_source_get_latest()）
 *
 * 用 **序号（seq）+ 内存屏障**实现无锁发布，不用互斥量：
 *   · 写者先写槽位（样本含 seq），最后原子 release-store `s_write_seq`
 *   · 读者 acquire-load `s_write_seq` 得快照 seq_snapshot，按
 *     `idx = (seq_snapshot - 1) % IMU_SOURCE_RING_FRAMES` 选已提交槽位
 *     （M8-1.4.1：不读写者私有的 s_write_idx，避免同核抢占时读到未提交样本）
 *   · 复制样本到局部变量后双重校验：`s_write_seq` 未变 **且** `tmp.seq == seq_snapshot`；
 *     不一致重试（最多 4 次）并计入 `seq_errors`，耗尽返回 `ESP_ERR_INVALID_STATE`
 *   · 读者发现 seq 变了 ⇒ 数据是新的；没变 ⇒ 沿用上次的值
 *
 * 为什么不用互斥量：主循环是**强实时**的 50 ms 节拍，
 * 让它去等一个可能正在做 300 B SPI 事务的写者，会把节拍拖坏 ——
 * 而这正是本模块要消除的问题。无锁方案下读者**永远不会被阻塞**。
 *
 * 代价：极端情况下读者可能读到"写者刚写了前半、还没写后半"的撕裂数据。
 * **本模块用 seq 快照选槽位 + 双重校验消除它**（见 imu_source_get_latest 实现）。
 * 这种情况在 20 Hz 读 / 100 Hz 写下概率极低，且跳过一拍对姿态解算
 * 毫无影响（dt 是实测的，不吃固定值）。
 *
 * ══════════════════════════════════════════════════════════════════════════
 * 设计红线（与项目既有约定一致）
 * ══════════════════════════════════════════════════════════════════════════
 *
 *   · **不阻塞主循环**：get_latest() 是纯内存操作，无锁、无等待、无系统调用；
 *   · **失败不致命**：FIFO 起不来 ⇒ init() 返回错误，调用方回退到
 *     原来的 `lsm6ds3_read_all()` 直读路径（见 main.c 的 imu_ok 分支）；
 *   · **可观测**：溢出次数、掉帧数、实际发布频率都可通过 status 读取；
 *   · **不改变姿态解算**：解算仍留在主循环原位，本模块只提供数据。
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "lsm6ds3.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ══════════════════════════════════════════════════════════════════════════
   编译期配置
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 传感器自身 ODR（Hz）—— 写进 CTRL1_XL（加速度）/ CTRL2_G（陀螺）。
 *
 * ⚠️⚠️ **这个值不是 100，也不能随便填**（实机踩过的坑，务必先读）：
 *
 * LSM6DS3 有两个**互相独立**的采样率寄存器域，合法取值集合**完全不同**：
 *
 *   域                    寄存器                  合法档位
 *   ─────────────────────────────────────────────────────────────────
 *   传感器 ODR            CTRL1_XL / CTRL2_G      13 26 52 104 208 416 833 1660
 *   FIFO 写入基准率        FIFO_CTRL5[6:3]         10 25 50 100 200 400 800
 *
 * 早期版本把两者都写成 100 Hz ⇒ 传感器侧的 map_accel_odr(100) 落到
 * `default:` 分支返回 ESP_ERR_INVALID_ARG ⇒ lsm6ds3_fifo_start() 整体失败
 * ⇒ 现象是"FIFO 静默回退直读"，IMUSRC 只留下一行
 * `FIFO 启动失败(ESP_ERR_INVALID_ARG)`。
 *
 * 现取 **104 Hz**：它是传感器侧最接近 100 的档位，且
 * ≥ FIFO ODR(100)，满足"FIFO 写入率不高于采样率"的物理约束。
 */
#define IMU_SOURCE_SENSOR_ODR_HZ 104u

/**
 * @brief FIFO 写入基准率（Hz）—— 写进 FIFO_CTRL5[6:3]。
 *
 * 合法档位只有 10/25/50/100/200/400/800（**与传感器 ODR 不是同一套编码**，
 * 详见 IMU_SOURCE_SENSOR_ODR_HZ 的说明）。
 *
 * ⚠️ FIFO 速率口径（M8-1.3.2 核对）：`LSM6DS3_ODR_FIFO_100HZ` = 0x20 ⇒
 *   FIFO_CTRL5.ODR_FIFO[3:0] = 0100。ST 文档对该编码存在口径差异：
 *     · 原版 LSM6DS3 数据手册 DocID026899 Rev 8 Table 35：0100 = 104 Hz；
 *     · 原版 LSM6DS3 AN4650 DocID027415 Rev 1 Table 62：0100 = 100 Hz；
 *     · LSM6DS3TR-C 数据手册 DocID030071 Rev 3 Table 41：0100 = 104 Hz。
 *   宏名中的 "100HZ" 只是历史命名/名义配置；本板实测稳态约 103.8 帧/s，
 *   与 104 Hz 档一致。表注：若传感器 ODR 低于所选 FIFO ODR，FIFO ODR
 *   会被限制为该传感器 ODR。传感器 ODR 配 104 Hz、水印 50 帧 ⇒
 *   理论通知率 104/50 ≈ 2.08 次/s（按 AN4650 的 100 Hz 口径为 2.00 次/s）。
 *
 * 取 100 Hz 的理由：
 *   · 相对主循环的 20 Hz 有 5 倍余量 —— **这是"取最新帧"能成立的前提**：
 *     余量越大，主循环每次取到的新数据越"新鲜"，姿态更新越平滑；
 *   · 再高（200 Hz）会让 SPI 事务翻倍而当前看不到收益（姿态只用 20 Hz），
 *     留给将来的振动/FFT 分析再提。
 */
#define IMU_SOURCE_FIFO_ODR_HZ 100u

/**
 * @brief FIFO 水印（帧数）—— 达到此帧数触发 INT1。
 *
 * 取 50 的理由：
 *   · 对应 50/100 Hz = **500 ms** 一次批读，即 2 次/s SPI 事务；
 *   · 事务太小 ⇒ 次数多、省不下多少总线时间；
 *     事务太大 ⇒ 单次占用总线时间长，会与 LCD 抢得更凶；
 *   · 500 ms 的数据量 = 300 字（6 字/帧）⇒ 栈上 600 B 缓冲，安全。
 *
 * 注意单位是**帧**：驱动内部会乘 6（每帧 6 字）换算成
 * FIFO_CTRL1/2 需要的水印"字数"，不要在这里自己乘。
 *
 * ⚠️ 与 `IMU_SOURCE_TASK_STACK` 联动：保守取 2 倍余量。
 */
#define IMU_SOURCE_WATERMARK_FRAMES 50u

/**
 * @brief 一次唤醒内最多连续排空多少轮（**防紧循环的硬上限**）。
 *
 * ⚠️ 这个常量不是性能调优参数，而是**安全阀**，不要为了"读得更快"调大：
 *
 * 本任务优先级(4)高于主循环(3)且与之同核 ⇒ 任务内任何不阻塞的循环
 * 都会饿死主循环与 idle 任务，5 s 后 TWDT 触发 esp_restart()。
 *
 * 取 2 的理由：正常稳态下每次水位通知来一批（50 帧）就读完，
 * 第一轮排空后水位低于水印 ⇒ 第二轮起就靠闸门 ② 退出，通常只跑 1 轮。
 * 只有真正积压（读到一半又灌满）时才需要第 2 轮；
 * 2 轮已是极端情况，再多说明系统整体过载，应当交给"溢出计数"去暴露，
 * 而不是靠无限排空硬扛。
 */
#define IMU_SOURCE_MAX_DRAIN_ROUNDS 2u

/**
 * @brief 环形缓冲深度（帧）。
 *
 * 主循环若因某拍长事务（I2C 1 s 超时最坏情况）落后，
 * 缓冲要能兜住这段落后而不覆盖未读数据。
 * 20 Hz 消费 vs 100 Hz 生产 ⇒ 每拍净增 4 帧；
 * 落后 1 s = 5 拍 ⇒ 净增 20 帧。取 64 留足余量（256 ms 的 100 Hz 数据）。
 *
 * 注意：本模块的语义是"给消费者**最新**的"，因此覆盖旧数据**不是错误**，
 * 而是设计意图（消费者本来也只用最新帧）。掉帧计数只用于观测。
 */
#define IMU_SOURCE_RING_FRAMES 64u

/**
 * @brief 每批最多读取的帧数（单次 SPI 事务上限）。
 *
 * 用于把"水位很高"的情况切成多次事务，避免一次事务占用总线过久。
 * 取 60：略大于水印 50，正常情况下一批就能读完；只有积压时才分批。
 */
#define IMU_SOURCE_MAX_BURST_FRAMES 60u

/** FIFO 任务栈大小（字节）。600 B 缓冲 + 调用链余量。 */
#define IMU_SOURCE_TASK_STACK 4096u

/**
 * @brief FIFO 任务的 FreeRTOS 优先级。
 *
 * ⚠️ 取 2 —— **低于** sensor_display_task（3）。这个方向是刻意的，
 *    曾经取 4（高于主循环）并因此引发过一次严重故障，见下：
 *
 * 反例（原设计，优先级 4）：
 *   为了让 FIFO 及时排空（避免硬件 FIFO 溢出），把本任务放在主循环之上。
 *   但优先级高于主循环意味着：**任务内任何不阻塞的循环都会饿死主循环
 *   和同核的 idle 任务**。当时排空循环的退出条件写错（见 imu_source.c
 *   的 imu_source_task 函数头注释），形成无出口紧循环，
 *   结果 CPU1 的 idle 任务 5 s 拿不到时间片 ⇒ TWDT ⇒ esp_restart()，
 *   设备每 1~5 s 重启一次，且主循环因抢不到 CPU 而始终停在直读路径。
 *
 * 正解（现在，优先级 2）：
 *   本任务的实时性要求其实**远没有想象中高**：
 *     · 硬件 FIFO 能存 4095 字 ≈ 682 帧 ≈ 6.8 s 的 100 Hz 数据；
 *     · 水印 50 帧即每 500 ms 才需要读一次；
 *     · 即使被主循环/拖慢到 2 s 才读一次，也远未到溢出水位。
 *   换句话说"必须抢在主循环之前"是个**伪需求** —— 溢出裕度有 10 倍以上。
 *   放在主循环之下，反而得到一条重要保障：
 *     **FIFO 任务再怎么出 bug，也饿不死主循环与 idle 任务**，
 *     TWDT 不会因此触发，系统最多是"IMU 数据变旧"而不是重启。
 *
 * 留在 WiFi 任务（4）与 button 之下也无妨：它们都不做长阻塞。
 */
#define IMU_SOURCE_TASK_PRIO 2

/**
 * @brief 等待 INT1 通知的超时（毫秒）。
 *
 * 用途：**兜底**。即使 INT1 没来（接线问题 / 水印配置失败），
 * 任务也会周期醒来检查一次 FIFO 状态，不至于完全静默。
 * 取 1000：比正常水印周期（500 ms）长一倍，正常情况永不触发，
 * 因此不影响正常路径的实时性。
 */
#define IMU_SOURCE_WAIT_TIMEOUT_MS 1000u

/**
 * @brief 取「总线锁」的默认超时（毫秒）—— 初始化路径用。
 *
 * 为什么初始化路径可以等：
 *   本函数（imu_source_init）在 sensor_display_task 里被调用，此时
 *   主循环还没进 while(1)（FIFO 初始化块就在循环之前），唯一的潜在
 *   竞争者是自己 —— 所以这里**几乎不会真的等待**，给个宽裕值即可。
 *
 * 主循环侧请**不要**用这个值：主循环每拍只有 50 ms 预算，
 *   拿不到锁应当立刻跳过本拍（见 main.c 的直读回退路径）。
 */
#define IMU_SOURCE_LOCK_TIMEOUT_MS 1000u

/* ══════════════════════════════════════════════════════════════════════════
   数据结构
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 一帧已换算、已扣零偏的 IMU 数据 —— 主循环直接可用。
 *
 * 为什么在这里就换算成物理量（而不是像原来那样把原始码传出去）：
 *   · 换算是纯计算，放在生产者侧做一次，比让消费者每拍做更省；
 *   · 零偏扣除需要 `lsm6ds3_t` 句柄，放在本模块内可避免句柄外泄；
 *   · 让主循环的代码保持"拿到就能用"的形态，改动面最小。
 */
typedef struct {
    float accel_g[3];   /**< [0]=X [1]=Y [2]=Z，单位 g，已按量程换算 */
    float gyro_dps[3];  /**< [0]=X [1]=Y [2]=Z，单位 dps，**已扣驱动零偏** */
    float chip_temp_c;  /**< 芯片温度（℃）。见下方「关于温度」的说明 */
    int64_t timestamp_us; /**< 读出时刻（esp_timer µs） */
    uint32_t seq;       /**< 全局递增帧序号（与发布计数一致，首帧 1，严格 +1；非硬件采样时间戳） */
} imu_sample_t;

/**
 * ══ 关于温度（重要：FIFO 不含温度通道）══
 *
 * LSM6DS3 的硬件 FIFO **只有加速度和陀螺两个通道**，温度在
 * `OUT_TEMP_L` 独立寄存器里，必须单独发事务读。
 *
 * 本模块的处理：FIFO 任务在**每次批读时顺带读一次温度**，
 * 并把该值赋给这一批的所有帧（一批 50 帧 = 500 ms）。
 *
 * 这样做的依据是**温度是慢变量**：
 *   · 芯片热惯性以分钟计 ⇒ 500 ms 内温度变化 < 0.01 ℃；
 *   · 温漂模块（gyro_tempcal）本身 30 s 才采一个标定点，
 *     对温度的时效性要求极低；
 *   · 于是"批内共用同一温度"在物理上是**正确**的，不是近似偷懒。
 *
 * 收益：主循环**完全不需要为温度发 SPI**，SPI 占用真正归零。
 * 读温度失败时不致命 —— 沿用上一次的值（温度变化本来就慢）。
 */

/** @brief 运行状态快照（只读，供日志 / GUI 展示）。 */
typedef struct {
    bool running;             /**< 任务是否在跑 */
    bool fifo_ok;             /**< FIFO 是否配置成功 */
    uint32_t published;       /**< 累计发布的帧数 */
    uint32_t overrun_count;   /**< FIFO 溢出次数（>0 表示读得太慢） */
    uint32_t read_error_count;/**< SPI 读错误次数 */
    uint32_t batch_count;     /**< 累计批读次数（≈ SPI 事务组数） */
    uint16_t last_level_words;/**< 最近一次看到的 FIFO 字数 */
    uint16_t max_level_words; /**< 历史最高 FIFO 字数（逼近 4095 就是危险） */
    int64_t last_publish_us;  /**< 最近一次发布的时刻 */
    /* ── M8-1 增量1（只读诊断，热路径仅更新极值）── */
    uint32_t batch_max_us;       /* 单次「锁内整轮排空」最大耗时 */
    uint32_t lock_wait_max_us;   /* imu_source_lock_bus 最大等待（成功获取） */
    uint32_t lock_hold_max_us;   /* 总线锁最大持有时长（最外层 take→give） */
    uint32_t lock_fail_count;    /* lock_bus 获取失败累计（全部调用者，M8-1.1 起另有分项） */
    /* ── M8-1.1 取证（FIFO 首帧竞态专项）：调用者分项锁统计与全链路计数 ── */
    uint32_t lock_stats[4][4];   /* [caller][0=尝试 1=成功 2=失败 3=等待max µs]
                                    caller: 0=unknown 1=fifo_task 2=sensor_display 3=init */
    uint32_t int1_isr_count;     /* INT1 ISR 进入次数（硬件水印是否发生） */
    uint32_t notify_no_task;     /* ISR 通知时任务句柄尚为 NULL（通知丢失窗口） */
    uint32_t fifo_wake_notify;   /* 由 INT1 通知唤醒 */
    uint32_t fifo_wake_timeout;  /* 由 1s 超时兜底唤醒 */
    uint32_t fifo_rounds;        /* 完成的排空轮数（走到轮尾） */
    uint32_t fifo_status_ok;     /* FIFO_STATUS 读取成功次数 */
    uint32_t fifo_level_ok;      /* FIFO_LEVEL 读取成功次数 */
    uint32_t fifo_empty_poll;    /* 获取锁后水位无完整帧（empty 轮） */
    uint32_t fifo_frames_read;   /* FIFO 读出的帧数累计 */
    int32_t  first_publish_delay_us; /* 首帧发布距 init 完成（<0 = 尚未发布） */
    uint16_t fifo_last_status_raw;   /* 最近一次 FIFO_STATUS 原始值 */
    uint16_t fifo_last_level_raw;    /* 最近一次 FIFO_LEVEL 原始值 */
    /* ── M8-1.3 / M8-1.3.1 取证：OVR 语义去重 + 通知合并 + 独立新鲜度 ── */
    uint32_t ovr_poll_hit;      /* 采样到 OVR=1 的次数（前后两快照合计，可能重复命中同一事件） */
    uint32_t ovr_rise_count;    /* 采样到的 OVR 位 0→1 转换次数（非真实独立物理溢出事件数，仅作上界） */
    uint32_t fifo_full_seen;    /* FIFO_FULL 位被观察到的次数（前后两快照合计，未去重） */
    uint32_t notify_merged;     /* ulTaskNotifyTake 合并的通知数（返回值-1 累计） */
    uint16_t ovr_last_status2;  /* 出现 OVR 上升沿时的 STATUS2 原始值 */
    uint16_t ovr_last_diff;     /* 出现 OVR 上升沿时的 DIFF_FIFO 原始值 */
    uint32_t post_status_error; /* 排空后 lsm6ds3_fifo_status 失败次数（M8-1.3.1） */
    uint32_t level_before_max;  /* 排空前水位峰值（字） */
    uint32_t post_level_gt_pre; /* 排空后 level_after > 排空前 level 的轮数（仅此含义，非「无水位失配」判据） */
    uint32_t frame_pair_total;  /* 相邻已发布帧原始六字对比总数（独立新鲜度取证） */
    uint32_t frame_pair_identical; /* 六字完全相同的相邻帧数（FIFO 空读重复样本指标） */
    /* ── M8-1.4 ── */
    uint32_t seq_errors;        /* 读侧序号一致性校验失败/重试次数（应恒 0；按已提交 seq 选槽位 + out.seq 核对） */
    uint32_t task_stack_hwm_bytes; /* FIFO 采样任务栈历史最低剩余（字节，uxTaskGetStackHighWaterMark） */
} imu_source_status_t;

/* ══════════════════════════════════════════════════════════════════════════
   API
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 取 LSM6DS3 总线互斥量（**任何**访问该 device 的代码都必须先持锁）。
 *
 * ══ 为什么必须有这把锁（实机踩过的大坑）══
 *
 * LSM6DS3 驱动**内部没有互斥量**，每次读寄存器都直接 `spi_device_transmit()`。
 * 而本模块引入了一个**新的并发访问者**（FIFO 任务），于是出现这样的窗口：
 *
 *     t0  主循环启动，imu_source_init() 成功，FIFO 任务开始跑 SPI
 *     t0+ 主循环的 s_imu_fifo_ready 还是 false（要等首帧产出才置位）
 *         ⇒ 主循环这一拍仍走"直读回退"路径，也发 SPI
 *     ⇒ 两个任务同时用同一个 spi_device_t 句柄 ⇒ 事务结果错配
 *     ⇒ `assert(ret_trans == trans_desc)` 在 spi_master.c 触发 ⇒ panic ⇒ 重启
 *
 * 实测现象：每 1~5 s 重启一次，backtrace 指向
 *   panic_abort ← __assert_func ← spi_device_transmit ← lsm6ds3_read_regs
 *   ← lsm6ds3_read_all ← sensor_display_task
 * 极具迷惑性：看起来像"主循环自己崩了"，实际是**两个访问者撞车**。
 *
 * ══ 使用约定 ══
 *
 * 凡是碰 `lsm6ds3_t*` 的代码（包括直读回退路径、开机标定、任何诊断代码）
 * 都必须包在 lock/unlock 之间。FIFO 任务内部已自行加锁，无需外部再加。
 *
 * 用**递归互斥量**：允许同一任务多次 lock（例如未来在持锁区内调用
 * 本模块的 API）。锁失败（超时/未初始化）时返回 false，调用方应**跳过本次
 * 访问**而不是硬访问 —— 宁可丢一拍数据，也不要撞车。
 *
 * @param timeout_ms 等待上限；传 0 表示不等待（拿不到立即返回 false）
 * @return true = 已持锁（必须配对调用 imu_source_unlock_bus）
 *         false = 未持锁（**不要**调用 unlock）
 */
bool imu_source_lock_bus(uint32_t timeout_ms);

/* M8-1.1 取证：带调用者标签的锁获取（统计分项）。caller:
 * 0=unknown 1=fifo_task 2=sensor_display 3=init。行为与 lock_bus 完全一致。 */
#define IMU_LOCK_CALLER_UNKNOWN 0u
#define IMU_LOCK_CALLER_FIFO    1u
#define IMU_LOCK_CALLER_SENSOR  2u
#define IMU_LOCK_CALLER_INIT    3u
bool imu_source_lock_bus_ex(uint32_t timeout_ms, uint8_t caller);

/** @brief 释放总线锁。只能与成功的 imu_source_lock_bus() 配对调用。 */
void imu_source_unlock_bus(void);

/**
 * @brief 初始化并启动 FIFO 采样任务。
 *
 * 做的事：配置传感器 ODR + FIFO 水印 + INT1 路由 → 建任务 → 开始批采。
 *
 * ⚠️ **本函数不配置 GPIO / 不注册 ISR** —— 那是应用层（main.c）的职责，
 *    因为 GPIO 的 ISR service 是全局资源，应由应用统一安装一次。
 *    调用方必须先完成 GPIO46 的输入配置 + `gpio_isr_handler_add()`，
 *    且 ISR 内应调用 `imu_source_notify_from_isr()`。
 *
 * @param dev 已初始化的 LSM6DS3 句柄（本模块只借用，不负责生命周期）
 * @return ESP_OK 成功；其它为驱动错误（调用方应回退到直读路径）
 */
esp_err_t imu_source_init(lsm6ds3_t *dev);

/**
 * @brief 取**最新**一帧样本（无锁、无阻塞、纯内存操作）。
 *
 * 语义：不消费、不排队，永远给"当前最新的那一帧"。
 * 因此连续两次调用若中间没有新数据，会返回同一帧（`*fresh=false`）。
 *
 * ⚠️ 这个"取最新而非取最旧"的语义是刻意的：
 *    主循环要的是"**此刻**的姿态"，而不是"历史队列里的下一帧"。
 *    姿态解算的 dt 用实测时间差，所以偶尔跨帧完全无害；
 *    反而若严格逐帧消费，一旦主循环偶尔落后就会永远追不上。
 *
 * @param out   输出样本（不可为 NULL）
 * @param fresh 输出"这一帧是否比上次调用更新"（可为 NULL）
 * @return ESP_OK 取到数据；ESP_ERR_INVALID_STATE 尚未产生任何数据（或本轮 4 次
 *         一致性重试全部失败）；ESP_ERR_INVALID_ARG out 为 NULL
 *
 * @note 序号为 uint32_t：约 104 帧/s 连续运行 ~478 天回绕到 0 时，该拍会被当作
 *       「尚无数据」跳过，下一次发布后恢复；64 槽位整除 2^32，回绕处槽位映射不错位。
 *       此为长期边界记录，暂不改用 64 位原子计数器。
 */
esp_err_t imu_source_get_latest(imu_sample_t *out, bool *fresh);

/**
 * @brief 取状态快照（无锁，可从任何上下文调用）。
 */
imu_source_status_t imu_source_get_status(void);

/**
 * @brief ISR 侧调用：通知采样任务"INT1 已触发"。
 *
 * 必须由应用层的 GPIO ISR 调用（IRAM 安全）。
 * 内部用 `vTaskNotifyGiveFromISR`，无阻塞、无动态分配。
 *
 * @param higher_priority_task_woken 透传 FreeRTOS 的唤醒标志
 */
void imu_source_notify_from_isr(int *higher_priority_task_woken);

#ifdef __cplusplus
}
#endif
