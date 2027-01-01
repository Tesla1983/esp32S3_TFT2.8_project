/**
 * @file imu_source.c
 * @brief IMU FIFO 采样源实现（详见 imu_source.h 的设计说明）。
 *
 * 结构：
 *   §1 内部状态
 *   §2 无锁环形缓冲（单写单读）
 *   §3 FIFO 批采循环
 *   §4 对外 API
 */
#include "imu_source.h"

#include <string.h>

#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

/* ⚠️ 必须显式包含：FIFO 相关的位掩码（LSM6DS3_FIFO_STATUS_*）、
   decimation 编码（LSM6DS3_FIFO_DEC_*）、FIFO 模式（LSM6DS3_FIFO_MODE_*）
   都定义在这里；lsm6ds3.h 只引用它们、不导出它们。 */
#include "lsm6ds3_reg.h"

static const char *TAG = "IMUSRC";

/* ══════════════════════════════════════════════════════════════════════════
   §1 内部状态
   ══════════════════════════════════════════════════════════════════════════ */

static lsm6ds3_t *s_dev = NULL;
static TaskHandle_t s_task = NULL;
static bool s_running = false;
static bool s_fifo_ok = false;

/* ══════════════════════════════════════════════════════════════════════════
   §1b 总线互斥量（保护 LSM6DS3 这一个 spi_device_t）

   为什么需要：LSM6DS3 驱动内部**没有**互斥量，而本模块给它引入了
   第二个并发访问者（FIFO 任务）。若不加锁，主循环的直读回退路径
   与 FIFO 任务会同时调 spi_device_transmit() 同一个句柄 ⇒ 事务错配
   ⇒ spi_master.c 的 `assert(ret_trans == trans_desc)` 触发 panic。
   （完整成因见 imu_source.h 的 imu_source_lock_bus 注释。）

   递归（xSemaphoreCreateRecursiveMutex）：允许同一任务重入，
   避免将来"持锁区内再调本模块 API"时自锁死。
   ══════════════════════════════════════════════════════════════════════════ */

static SemaphoreHandle_t s_bus_mutex = NULL;

/* ── M8-1 增量1：总线锁等待/持有 极值（只读诊断，热路径只更新极值）────────
   递归互斥：等待=入口→最外层获取成功；持有=最外层获取→深度归零。
   获取失败（含 timeout=0 让路）计入 lock_fail_count。 */
static volatile uint32_t s_lock_wait_max_us = 0;
static volatile uint32_t s_lock_hold_max_us = 0;
static volatile uint32_t s_lock_fail_count = 0;
static volatile uint32_t s_lock_depth = 0;
static volatile int64_t  s_lock_acquired_us = 0;
/* ── M8-1.1 取证：调用者分项锁统计 + FIFO 全链路计数（只增计数，热路径安全）── */
#define IMU_LS_N 4u
static volatile uint32_t s_lock_stats[IMU_LS_N][4]; /* [caller][try/ok/fail/wait_max] */
static volatile uint32_t s_int1_isr_count = 0;
static volatile uint32_t s_notify_no_task = 0;
static volatile uint32_t s_fifo_wake_notify = 0;
static volatile uint32_t s_fifo_wake_timeout = 0;
static volatile uint32_t s_fifo_rounds = 0;
static volatile uint32_t s_fifo_status_ok = 0;
static volatile uint32_t s_fifo_level_ok = 0;
static volatile uint32_t s_fifo_empty_poll = 0;
static volatile uint32_t s_fifo_frames_read = 0;
static volatile int64_t  s_first_publish_us = -1;  /* 首帧发布时刻，-1=未发布 */
static volatile int64_t  s_init_done_us = -1;      /* init 完成时刻 */
static volatile uint16_t s_fifo_last_status_raw = 0;
static volatile uint16_t s_fifo_last_level_raw = 0;

bool imu_source_lock_bus(uint32_t timeout_ms) {
    return imu_source_lock_bus_ex(timeout_ms, IMU_LOCK_CALLER_UNKNOWN);
}

bool imu_source_lock_bus_ex(uint32_t timeout_ms, uint8_t caller) {
    if (caller >= IMU_LS_N) caller = IMU_LOCK_CALLER_UNKNOWN;
    s_lock_stats[caller][0]++;
    if (s_bus_mutex == NULL) {
        s_lock_stats[caller][2]++;
        s_lock_fail_count++;
        return false;
    }
    const int64_t t0 = esp_timer_get_time();
    bool ok = xSemaphoreTakeRecursive(s_bus_mutex,
                                      pdMS_TO_TICKS(timeout_ms)) == pdTRUE;
    if (!ok) {
        s_lock_fail_count++;
        s_lock_stats[caller][2]++;
        return false;
    }
    const int64_t t1 = esp_timer_get_time();
    const uint32_t wait = (uint32_t)((t1 - t0) / 1u); /* µs */
    if (wait > s_lock_wait_max_us) s_lock_wait_max_us = wait;
    if (wait > s_lock_stats[caller][3]) s_lock_stats[caller][3] = wait;
    s_lock_stats[caller][1]++;
    if (s_lock_depth == 0u) s_lock_acquired_us = t1; /* 最外层获取时刻 */
    s_lock_depth++;
    return true;
}

void imu_source_unlock_bus(void) {
    if (s_bus_mutex != NULL) {
        if (s_lock_depth > 0u) {
            s_lock_depth--;
            if (s_lock_depth == 0u) {
                const uint32_t hold =
                    (uint32_t)((esp_timer_get_time() - s_lock_acquired_us) / 1u);
                if (hold > s_lock_hold_max_us) s_lock_hold_max_us = hold;
            }
        }
        (void)xSemaphoreGiveRecursive(s_bus_mutex);
    }
}

/* ══════════════════════════════════════════════════════════════════════════
   §2 无锁环形缓冲（单写单读）

   并发约定（关键，改动前务必先读）：
     · 只有 FIFO 任务写（s_ring[s_write_idx]），只有主循环读；
     · s_write_seq 是**唯一的同步原语**：
         写者：写槽位（含 seq）→ 释放屏障 → s_write_seq++
         读者：读 s_write_seq（快照）→ 以 (seq-1)%N 选槽位读数据体
               → 再读 s_write_seq 校验未变且 out.seq == 快照（M8-1.4.1）
     · 用 volatile 阻止编译器把"数据写"重排到"seq++"之后。
       （xtensa 是弱内存序，理论上还需内存屏障；但 ESP-IDF 的
        __atomic_* 内建已隐含屏障语义，且编译器不会跨 volatile 访问重排
        对同一对象的操作 —— 这里的访问模式已足够安全。）
   ══════════════════════════════════════════════════════════════════════════ */

static imu_sample_t s_ring[IMU_SOURCE_RING_FRAMES];
static volatile uint32_t s_write_seq = 0u; /* 已发布的帧数（单调递增） */
static uint32_t s_write_idx = 0u;          /* 写者私有：下一个写入槽位 */

/* ── 统计：多数由写者（FIFO 任务）更新；例外 s_seq_errors 由读者
   imu_source_get_latest() 更新。均为观测用单字读写，不做原子打包。 ── */
static uint32_t s_published = 0u;
static uint32_t s_overrun = 0u;      /* 兼容旧字段：OVR 位被观察到次数 */
static uint32_t s_ovr_rise = 0u;     /* M8-1.3：OVR 上升沿次数 */
static bool s_ovr_prev = false;      /* 上一次状态采样时 OVR 位 */
static uint32_t s_ovr_full_seen = 0u;
static uint32_t s_notify_merged = 0u;
static uint16_t s_ovr_last_status2 = 0u;
static uint16_t s_ovr_last_diff = 0u;
static uint32_t s_read_error = 0u;
static uint32_t s_batch_count = 0u;
static volatile uint32_t s_batch_max_us = 0u; /* M8-1：单轮排空最大耗时 */
static uint16_t s_last_level = 0u;
static uint16_t s_max_level = 0u;
static int64_t s_last_publish_us = 0;
/* ── M8-1.3.1 独立取证：排空后状态错误 + 批次水位/样本新鲜度 ── */
static uint32_t s_post_status_error = 0u;   /* 排空后 lsm6ds3_fifo_status 失败次数 */
static uint32_t s_level_before_max = 0u;    /* 排空前水位峰值（字） */
static uint32_t s_post_level_gt_pre = 0u;   /* 排空后 level_after > 排空前 level 的轮数（仅此含义，非完整水位一致性判据） */
static uint32_t s_frame_pair_total = 0u;    /* 批内相邻原始帧对比总数（独立新鲜度取证） */
static uint32_t s_frame_pair_identical = 0u;/* 六字完全相同的相邻帧数（FIFO 空读重复样本指标） */
static uint32_t s_seq_errors = 0u;          /* M8-1.4.1：读侧序号一致性校验失败/重试次数（应恒 0） */

/** 最近一次成功读到的芯片温度（℃）—— 温度读失败时沿用此值。
    由 FIFO 任务写、主循环只读单个 float（原子性由 32 位对齐写保证）。 */
static float s_last_temp_c = 25.0f;

/** 读者私有：上次取到的 seq，用于判定 fresh。仅主循环一个读者。 */
static uint32_t s_reader_last_seq = 0u;

/**
 * @brief 发布一帧（仅由 FIFO 任务调用）。
 *
 * 顺序不可调换：先写数据体，最后递增 seq。
 * 若调换，读者可能看到"seq 已增但数据还是旧的" ⇒ 拿到撕裂帧。
 */
static void ring_publish(imu_sample_t *s) {
    /* M8-1.4：把全局发布序号写入样本自身（首帧 1，后续严格 +1）。
       M8-1.4.1：删除写者侧自检（next_seq 与 s_published 同源，恒等无验证意义）；
       真正的跨生产者/消费者一致性校验在 imu_source_get_latest() 读侧：
       按 s_write_seq 选槽位并核对 out->seq == seq_snapshot，不一致计入 seq_errors。 */
    const uint32_t next_seq = s_published + 1u;
    s->seq = next_seq;

    s_ring[s_write_idx] = *s;
    s_write_idx = (uint32_t)((s_write_idx + 1u) % IMU_SOURCE_RING_FRAMES);

    s_published++;
    s_last_publish_us = s->timestamp_us;

    /* 释放屏障：保证上面的数据体写入（含 seq）对读者可见后，序号才递增。
       用 __atomic_store_n 而非裸赋值，避免编译器重排。 */
    __atomic_store_n(&s_write_seq, s_published, __ATOMIC_RELEASE);
}

/* ══════════════════════════════════════════════════════════════════════════
   §3 FIFO 批采循环
   ══════════════════════════════════════════════════════════════════════════ */

/** 每帧的 16-bit 字数：陀螺 3 + 加速度 3。 */
#define IMU_SOURCE_WORDS_PER_FRAME 6u

/**
 * @brief 把一批 FIFO 原始字解成样本并发布。
 *
 * @param words     原始字缓冲（长度 = frames * 6）
 * @param frames    帧数
 * @param temp_c    本批对应的芯片温度（℃）—— 见下方说明
 *
 * ══ 关于温度（重要设计决策）══
 *
 * LSM6DS3 的硬件 FIFO **只有加速度和陀螺两个通道，不含温度**
 * （温度在 OUT_TEMP_L 独立寄存器里，要单独发事务读）。
 *
 * 于是有个选择：温度从哪来？三条路都不理想：
 *   a) 让主循环每拍读 → 又回到"主循环发 SPI"的老问题，与本次改造目标冲突；
 *   b) FIFO 里插温度帧 → 硬件不支持；
 *   c) 本任务在每次批读时**顺带读一次温度**，附加给该批所有帧。
 *
 * 选 (c)，依据是**温度是慢变量**：
 *   · 芯片热惯性以分钟计，500 ms（一个水印周期）内的温度变化 < 0.01 ℃；
 *   · 而温漂模块本身 30 s 才采一个标定点，对温度的时效性要求极低；
 *   · 代价只有 2 次/s 的一次 2 字节读（与批读合并可省一次 CS，代价可忽略）。
 *
 * 所以"该批所有帧共用同一个温度"在物理上是**正确**的，不是偷懒。
 */
static void publish_batch(const int16_t *words, uint16_t frames, float temp_c) {
    /* M8-1.3.1 独立新鲜度取证：与上一帧原始六字逐字比较。
     * 传感器静止时量化后仍可能出现偶发同值帧，故只作统计不触发控制流；
     * 若 FIFO 空读重复返回最后一个样本，identical/total 会趋近 100%。 */
    static int16_t s_prev_raw[IMU_SOURCE_WORDS_PER_FRAME];
    static bool s_have_prev_raw = false;
    for (uint16_t f = 0u; f < frames; f++) {
        const int16_t *w = &words[(size_t)f * IMU_SOURCE_WORDS_PER_FRAME];
        if (s_have_prev_raw) {
            bool same = true;
            for (uint16_t k = 0u; k < IMU_SOURCE_WORDS_PER_FRAME; k++) {
                if (w[k] != s_prev_raw[k]) { same = false; break; }
            }
            s_frame_pair_total++;
            if (same) s_frame_pair_identical++;
        }
        memcpy(s_prev_raw, w, sizeof(s_prev_raw));
        s_have_prev_raw = true;

        /* FIFO 内每帧的硬件排列顺序（与既有注释一致）：
             G_X G_Y G_Z A_X A_Y A_Z */
        lsm6ds3_raw_xyz_t gyro_raw = {.x = w[0], .y = w[1], .z = w[2]};
        lsm6ds3_raw_xyz_t accel_raw = {.x = w[3], .y = w[4], .z = w[5]};

        imu_sample_t s;
        memset(&s, 0, sizeof(s));

        lsm6ds3_accel_t a;
        lsm6ds3_gyro_t g;
        lsm6ds3_accel_from_raw(s_dev, &accel_raw, &a);
        lsm6ds3_gyro_from_raw(s_dev, &gyro_raw, &g);
        /* 与改动前的 read_all 路径一致地扣驱动零偏。
           温漂模型（gyro_tempcal）仍在主循环里叠加，不在此处。 */
        lsm6ds3_gyro_apply_bias(s_dev, &g);

        s.accel_g[0] = a.x_g;
        s.accel_g[1] = a.y_g;
        s.accel_g[2] = a.z_g;
        s.gyro_dps[0] = g.x_dps;
        s.gyro_dps[1] = g.y_dps;
        s.gyro_dps[2] = g.z_dps;
        s.chip_temp_c = temp_c;
        s.timestamp_us = esp_timer_get_time();

        ring_publish(&s);
    }
}

/**
 * @brief 观测一次 FIFO_STATUS2 快照中的 OVR / FULL 位（M8-1.3.1）。
 *
 * 排空前与排空后两个快照都经此函数统一处理，OVR 通过 s_ovr_prev 去重：
 *   · s_overrun / ovr_poll_hit = 采样到 OVR=1 的次数（同一事件可重复命中）；
 *   · s_ovr_rise / ovr_rise_count = **采样到的 OVR 位 0→1 转换次数**，
 *     并非 ST 数据手册定义的"真实独立物理溢出事件数"（同一物理溢出若
 *     跨越两次快照且中间被清位，仍可能被计为两次上升沿，只能作上界参考）。
 * ST 定义：OVR=1 表示 FIFO 已满并至少覆盖过一个旧样本；FULL=1 表示
 * 下一组数据写入将使 FIFO 变满。
 */
static void fifo_observe_status(uint8_t s2, uint16_t level) {
    if (s2 & LSM6DS3_FIFO_STATUS_OVERRUN_FLAG) {
        s_overrun++;
        const bool rise = !s_ovr_prev;
        s_ovr_prev = true;
        if (rise) {
            s_ovr_rise++;
            s_ovr_last_status2 = s2;
            s_ovr_last_diff = level;
            ESP_LOGW(TAG,
                     "FIFO 溢出位上升沿 %lu 次（OVR=1 观察 %lu 次）"
                     " ST2=0x%02X DIFF=%u",
                     (unsigned long)s_ovr_rise, (unsigned long)s_overrun,
                     (unsigned)s2, (unsigned)level);
        }
    } else {
        s_ovr_prev = false;
    }
    if (s2 & LSM6DS3_FIFO_STATUS_FULL_FLAG) s_ovr_full_seen++;
}

/**
 * @brief FIFO 采样任务主体。
 *
 * ⚠️⚠️ 关于 drain 循环的**硬性上限**（实机踩过的大坑，改动前务必读完）：
 *
 * 当前配置：本任务优先级 2（IMU_SOURCE_TASK_PRIO），**低于**主循环
 * sensor_display_task 的 3，且与之同核（APP_CPU）。依靠硬件 FIFO 容量
 * （4095 字 ≈ 6.8 s）与 INT1 通知吸收短时调度延迟；正因为优先级更低，
 * 即使本任务出现不阻塞循环也不会饿死主循环与 idle 任务（TWDT 不因此触发）。
 * 【历史】早期版本曾用优先级 4（高于主循环）：那时任务内任何不阻塞循环
 * 都会直接饿死主循环与 idle 任务——下面的 goto drain 缺陷正是因此导致
 * 设备每 1~5 s 被 TWDT 重启；该缺陷现已由两道闸门封死，优先级也已调低。
 *
 * 早期版本在排空后写的是：
 *     if (remaining == 0 && 再查水位 > 0) goto drain;
 * 这个判断在稳态下**几乎恒真** —— FIFO 在 CONTINUOUS 模式以 100 Hz 灌数据，
 * 而任务读一批只需几百微秒，读完残留水位必然 > 0（新帧又进来了）。
 * 于是形成**没有出口的紧循环**：读 → 查 → 读 → 查 …… 永不回到
 * ulTaskNotifyTake，CPU1 的 idle 任务 5 s 拿不到时间片
 * ⇒ TWDT 触发 ⇒ esp_restart()。
 *
 * 实测现象：设备每 1~5 s 重启一次，**且没有 Guru Meditation 输出**
 * （TWDT 走的是 esp_restart，不是 panic handler），
 * 表现极具迷惑性；而主循环因拿不到 CPU，IMU 采样率始终停在
 * 直读路径的 19~21 Hz，`s_imu_fifo_ready` 永远置不上。
 *
 * 现在用两道闸门封死：
 *   ① **迭代上限** IMU_SOURCE_MAX_DRAIN_ROUNDS：一轮唤醒最多排空几次；
 *   ② **水位门槛**：只有水位仍 ≥ 水印（说明又攒够一整批）才继续排，
 *      不足一批就直接回去等中断 —— 那点零头留给下一次通知，不追。
 * 满足任一退出条件即 `break`，回到 ulTaskNotifyTake 让出 CPU。
 *
 * 区分两段历史（勿混为一谈）：
 *   · 上面的 `goto drain` 是**最早**的无出口紧循环，由迭代上限彻底封死；
 *   · 2e5a643 版本虽有 IMU_SOURCE_MAX_DRAIN_ROUNDS=2 上限，但排空后用
 *     **排空前旧 level** 判断续轮，因此几乎每轮都会多做一次无谓的第二轮
 *     状态探测（多一次 LIR 锁存清除），并非无限循环；M8-1.3 改为读
 *     排空后的新水位，才消除这一额外探测。
 */
static void imu_source_task(void *arg) {
    (void)arg;

    ESP_LOGI(TAG, "FIFO 采样任务启动 (核心 %d, 优先级 %d)", xPortGetCoreID(),
             (int)IMU_SOURCE_TASK_PRIO);

    /* 栈上缓冲：60 帧 × 6 字 × 2 B = 720 B，安全。
       static 而非 stack 会引入并发风险，故用栈。 */
    int16_t words[IMU_SOURCE_MAX_BURST_FRAMES * IMU_SOURCE_WORDS_PER_FRAME];

    while (1) {
        /* 等 INT1 通知；超时兜底见头文件说明。
         * M8-1.3：ulTaskNotifyTake(pdTRUE) 返回被清除的通知累计数，
         * >1 说明期间发生了通知合并，单独记录以区分真实中断频率。 */
        uint32_t notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(IMU_SOURCE_WAIT_TIMEOUT_MS));
        if (notified > 0u) {
            s_fifo_wake_notify++;
            if (notified > 1u) s_notify_merged += notified - 1u;
        } else {
            s_fifo_wake_timeout++;
        }

        /* 闸门 ①：每轮唤醒最多排空这么多批，防止任何情况下的紧循环。 */
        for (uint32_t round = 0u; round < IMU_SOURCE_MAX_DRAIN_ROUNDS; round++) {
            /* ⚠️ 整轮排空都持有总线锁：这一轮里的 status/level/temperature/
               read_frames 是**一组**必须原子完成的寄存器操作（水位读到多少、
               就读走多少）。若中间被别人插入一次 SPI，水位判断会失真。
               锁的等待上限取 0（不等待）：拿不到说明主循环正在用总线，
               那就本轮直接退出、等下次通知 —— 绝不阻塞排队，
               否则 FIFO 任务反而会把主循环的 SPI 访问挤在后面。
               温度是慢变量，漏读一轮毫无影响；姿态数据下一批还有。 */
            if (!imu_source_lock_bus_ex(0u, IMU_LOCK_CALLER_FIFO)) {
                break;
            }
            const int64_t batch_t0 = esp_timer_get_time(); /* M8-1：整轮排空耗时 */

            /* ── 单次状态读取（M8-1.3 P1）──
               从同一次 FIFO_STATUS1/2 事务提取 OVR/FULL 与 DIFF_FIFO，
               不再在排空前调用 lsm6ds3_fifo_level() 二次读状态：
               驱动启用 TAP_CFG1.LIR=1，读 FIFO_STATUS 会清中断锁存，
               水位仍 ≥ 水印时二次读取可能令 INT1 反复重新置位，形成 ISR 风暴。 */
            uint16_t status = 0u;
            if (lsm6ds3_fifo_status(s_dev, &status) != ESP_OK) {
                s_read_error++;
                imu_source_unlock_bus();
                break;
            }
            s_fifo_status_ok++;
            s_fifo_last_status_raw = status;
            const uint8_t s2 = (uint8_t)((status >> 8) & 0xFFu);
            uint16_t level = (uint16_t)((((status >> 8) & LSM6DS3_FIFO_STATUS2_LEVEL_MASK) << 8) |
                                        (status & LSM6DS3_FIFO_STATUS1_LEVEL_MASK));
            s_fifo_level_ok++;
            s_fifo_last_level_raw = level;
            s_last_level = level;
            if (level > s_max_level) {
                s_max_level = level;
            }
            if (level > s_level_before_max) s_level_before_max = level;

            /* CONTINUOUS 模式自动覆盖最旧数据，不重配 FIFO；只记录并继续读。 */
            fifo_observe_status(s2, level);

            /* 只取完整帧，零头留在 FIFO 里等下一批（避免帧错位）。 */
            uint16_t frames = (uint16_t)(level / IMU_SOURCE_WORDS_PER_FRAME);
            if (frames == 0u) {
                /* 没有完整帧：说明这一轮已经排空，回去等下一次通知。 */
                s_fifo_empty_poll++;
                imu_source_unlock_bus();
                break;
            }

            /* ── 读一次芯片温度 ──
               LSM6DS3 的 FIFO 不含温度通道（只有 G/A 两通道），
               故温度必须单独读。好在温度是**慢变量**（热惯性以分钟计），
               一个水印周期（500 ms）内的变化 < 0.01 ℃，
               所以"每批读一次、批内所有帧共用"，在物理上完全正确。
               这样仍保持主循环零 SPI。
               读失败不致命：温度是慢变量，用上一次的值即可。 */
            float temp_c = s_last_temp_c;
            {
                float t = 0.0f;
                if (lsm6ds3_read_temperature(s_dev, &t) == ESP_OK) {
                    temp_c = t;
                    s_last_temp_c = t;
                }
            }

            /* ── 分批读出并发布 ── */
            uint16_t remaining = frames;
            bool read_failed = false;

            while (remaining > 0u) {
                uint16_t n = remaining;
                if (n > IMU_SOURCE_MAX_BURST_FRAMES) {
                    n = IMU_SOURCE_MAX_BURST_FRAMES;
                }

                if (lsm6ds3_fifo_read_frames(s_dev, words,
                                             IMU_SOURCE_WORDS_PER_FRAME,
                                             n) != ESP_OK) {
                    s_read_error++;
                    read_failed = true;
                    break;
                }

                publish_batch(words, n, temp_c);
                s_batch_count++;
                s_fifo_frames_read += n;
                if (s_first_publish_us < 0) s_first_publish_us = esp_timer_get_time();
                remaining = (uint16_t)(remaining - n);
            }

            /* ── 排空后新水位（M8-1.3 / M8-1.3.1 P1）──
               仍在总线锁内重新读一次 FIFO_STATUS 取得真实剩余水位，
               禁止用排空前的旧 level 决定是否继续下一轮。
               2e5a643 旧版受 IMU_SOURCE_MAX_DRAIN_ROUNDS=2 限制，
               旧 level 判断只造成无谓的第二轮状态探测（额外清 LIR 锁存），
               不是无限循环；M8-1.3 消除该额外探测。
               M8-1.3.1：排空后状态读失败必须计 s_read_error 并退出本轮，
               绝不能沿用旧 level 误判还有积压（post_status_ok 标志）。 */
            uint16_t level_after = 0u;
            bool post_status_ok = false;
            if (!read_failed) {
                uint16_t status_after = 0u;
                if (lsm6ds3_fifo_status(s_dev, &status_after) == ESP_OK) {
                    post_status_ok = true;
                    s_fifo_status_ok++;
                    s_fifo_last_status_raw = status_after;
                    level_after = (uint16_t)((((status_after >> 8) & LSM6DS3_FIFO_STATUS2_LEVEL_MASK) << 8) |
                                             (status_after & LSM6DS3_FIFO_STATUS1_LEVEL_MASK));
                    s_fifo_level_ok++;
                    s_fifo_last_level_raw = level_after;
                    s_last_level = level_after;
                    if (level_after > s_max_level) s_max_level = level_after;
                    if (level_after > level) s_post_level_gt_pre++;
                    /* 两个快照统一 OVR/FULL 观测，由 s_ovr_prev 去重，
                       避免排空后溢出被漏计或同一事件重复计数。 */
                    fifo_observe_status((uint8_t)((status_after >> 8) & 0xFFu), level_after);
                } else {
                    s_post_status_error++;
                    s_read_error++;
                    read_failed = true;
                }
            }
            imu_source_unlock_bus();
            {
                const uint32_t batch_us =
                    (uint32_t)((esp_timer_get_time() - batch_t0) / 1u);
                if (batch_us > s_batch_max_us) s_batch_max_us = batch_us;
            }

            if (read_failed || !post_status_ok) {
                break;
            }

            /* 闸门 ②：只有排空后的新水位仍 ≥ 水印才继续排（M8-1.3 修正）。 */
            if (level_after < IMU_SOURCE_WATERMARK_FRAMES * IMU_SOURCE_WORDS_PER_FRAME) {
                break;
            }
            s_fifo_rounds++; /* 真实后续积压才计入额外排空轮 */
        }
    }
}

/* ══════════════════════════════════════════════════════════════════════════
   §4 对外 API
   ══════════════════════════════════════════════════════════════════════════ */

esp_err_t imu_source_init(lsm6ds3_t *dev) {
    if (dev == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_running) {
        return ESP_OK; /* 幂等 */
    }

    s_dev = dev;

    /* ── 建总线互斥量（必须在任何 SPI 访问之前）──
       见 §1b 的成因说明。创建放在这里而不是静态初始化，是因为
       ESP-IDF 的 xSemaphoreCreateRecursiveMutex() 需要堆已就绪，
       不能在文件作用域做。 */
    if (s_bus_mutex == NULL) {
        s_bus_mutex = xSemaphoreCreateRecursiveMutex();
        if (s_bus_mutex == NULL) {
            ESP_LOGE(TAG, "总线互斥量创建失败：不复用总线，放弃 FIFO 源");
            return ESP_ERR_NO_MEM;
        }
    }

    /* ⚠️ 下面的 lsm6ds3_fifo_start() 会写一串寄存器（ODR/量程/FIFO_CTRL/
       INT1_CTRL），全部是 SPI 事务。此刻主循环**可能已经在跑**（它是
       先于本函数启动的 sensor_display_task 里的局部分支），
       所以这一段必须持锁 —— 否则就是当前 panic 的成因：
       两个任务同时调 spi_device_transmit() 同一个 spi_device_t。 */
    if (!imu_source_lock_bus(IMU_SOURCE_LOCK_TIMEOUT_MS)) {
        ESP_LOGE(TAG, "取总线锁超时（初始化）：放弃 FIFO 源");
        return ESP_ERR_TIMEOUT;
    }

    /* ── 配置传感器 + FIFO + INT1 水印路由 ──
       lsm6ds3_fifo_start() 内部会：
         1) 用 cfg.sensor 重设 ODR / 量程；
         2) 写 FIFO_CTRL1..5（水印、模式、decimation）；
         3) 把 FTH（水印到达）事件路由到 INT1。 */
    lsm6ds3_fifo_start_config_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    lsm6ds3_config_defaults(&cfg.sensor);

    cfg.sensor.gyro_enabled = true;
    cfg.sensor.accel_enabled = true;
    /* 两者 ODR 必须一致（驱动会校验），FIFO 才能按 6 字/帧 固定排列
       —— 见 lsm6ds3_fifo_config_t 的说明。 */
    /* ⚠️ 两个 ODR 是**独立寄存器域**，合法档位集合不同：
         · 传感器 ODR（CTRL1_XL/CTRL2_G）：13/26/52/104/208/416/833/1660
         · FIFO ODR（FIFO_CTRL5）：        10/25/50/100/200/400/800
       混用会得到 ESP_ERR_INVALID_ARG 并让整个 FIFO 启动失败。
       详见 imu_source.h 中 IMU_SOURCE_SENSOR_ODR_HZ 的注释。 */
    cfg.sensor.gyro_odr_hz = IMU_SOURCE_SENSOR_ODR_HZ;
    cfg.sensor.accel_odr_hz = IMU_SOURCE_SENSOR_ODR_HZ;

    /* decimation = 1 ⇒ 每个样本都进 FIFO（不抽稀）。 */
    cfg.gyro_decimation = LSM6DS3_FIFO_DEC_1;
    cfg.accel_decimation = LSM6DS3_FIFO_DEC_1;

    /* ⚠️ watermark_frames 的单位是**帧**，驱动内部会乘 6 换算成
       FIFO_CTRL1/2 需要的水印"字数"。不要在这里自己乘。 */
    cfg.watermark_frames = IMU_SOURCE_WATERMARK_FRAMES;

    cfg.fifo_odr_hz = IMU_SOURCE_FIFO_ODR_HZ;
    /* CONTINUOUS：满了就覆盖最旧的，不停止写入。
       选它是因为本任务是"取最新帧"语义，旧帧本就要丢；
       若用 FIFO 模式（满即停），一旦读慢就会永久卡死不再更新。 */
    cfg.fifo_mode = LSM6DS3_FIFO_MODE_CONTINUOUS;

    esp_err_t ret = lsm6ds3_fifo_start(dev, &cfg);

    /* 初始化期寄存器访问到此结束 —— 立刻放锁。
       后面的建任务不碰 SPI，不需要在锁内。 */
    imu_source_unlock_bus();

    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "FIFO 启动失败(%s)：调用方应回退到直读路径",
                 esp_err_to_name(ret));
        return ret;
    }
    s_fifo_ok = true;

    ESP_LOGI(TAG,
             "FIFO 已开启：传感器 %u Hz / FIFO %u Hz、水印 %u 帧(%.0f ms)、"
             "每帧 %u 字、预期 SPI 事务 %.1f 次/s"
             "（改动前主循环每拍一次小事务 = 20 次/s）",
             (unsigned)IMU_SOURCE_SENSOR_ODR_HZ,
             (unsigned)IMU_SOURCE_FIFO_ODR_HZ,
             (unsigned)IMU_SOURCE_WATERMARK_FRAMES,
             1000.0f * (float)IMU_SOURCE_WATERMARK_FRAMES /
                 (float)IMU_SOURCE_FIFO_ODR_HZ,
             (unsigned)IMU_SOURCE_WORDS_PER_FRAME,
             (float)IMU_SOURCE_FIFO_ODR_HZ /
                 (float)IMU_SOURCE_WATERMARK_FRAMES);

    /* ── 建任务 ──
       绑定 APP_CPU_NUM：与 sensor_display_task 同核。
       同核的理由：两者共享 SPI 总线（LCD 也在这条总线上），
       同核下串行化由 FreeRTOS 调度器免费提供，不必再引入互斥量；
       跨核则要依赖 SPI 驱动内部的锁，反而多一层抖动。

       ⚠️ 优先级必须**低于** sensor_display_task（见 IMU_SOURCE_TASK_PRIO
       的注释）：低于主循环 ⇒ 即使本任务出 bug 也不会饿死主循环与 idle，
       TWDT 不会因此触发。同核 + 低优先级 = 两层保护。 */
    const BaseType_t ok =
        xTaskCreatePinnedToCore(imu_source_task, "imu_source",
                                IMU_SOURCE_TASK_STACK, NULL,
                                IMU_SOURCE_TASK_PRIO, &s_task, APP_CPU_NUM);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "任务创建失败：回滚 FIFO 与 INT1 FTH 路由");
        s_task = NULL;
        s_running = false;
        s_fifo_ok = false;
        /* M8-1.4：采集任务没建起来，硬件侧不能留在「FIFO 连续灌数 + FTH 中断使能」
           状态（否则主循环回退直读后 FIFO 仍持续灌数/锁存中断）。
           尽力而为回滚：先清 INT1_CTRL.FTH 路由，再切 FIFO BYPASS。 */
        if (imu_source_lock_bus(IMU_SOURCE_LOCK_TIMEOUT_MS)) {
            esp_err_t e = lsm6ds3_reg_modify(dev, LSM6DS3_REG_INT1_CTRL,
                                             LSM6DS3_INT_CTRL_FTH, 0u);
            if (e != ESP_OK) {
                ESP_LOGE(TAG, "回滚：清 INT1_CTRL.FTH 失败(%s)", esp_err_to_name(e));
            }
            e = lsm6ds3_fifo_disable(dev);
            if (e != ESP_OK) {
                ESP_LOGE(TAG, "回滚：FIFO 切 BYPASS 失败(%s)", esp_err_to_name(e));
            }
            imu_source_unlock_bus();
        } else {
            ESP_LOGE(TAG, "回滚：取总线锁超时，FIFO/INT1 可能仍开启");
        }
        return ESP_ERR_NO_MEM;
    }

    s_running = true;
    s_init_done_us = esp_timer_get_time(); /* M8-1.1：首帧延迟的计时零点 */
    return ESP_OK;
}

esp_err_t imu_source_get_latest(imu_sample_t *out, bool *fresh) {
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    /* M8-1.4.1：读者只以已提交的发布序号 s_write_seq 选择槽位，
       不读取写者私有的 s_write_idx。原因：写者先写槽位、更新 s_write_idx、
       递增 s_published，最后才 release store s_write_seq；同核高优先级读者
       （主循环）若在中间抢占，旧逻辑用 s_write_idx 会读到尚未提交的新样本。
       改为 idx = (seq_snapshot - 1) % RING_FRAMES 后，读者只能看到已提交槽位；
       复制后再做双重校验：读取期间 s_write_seq 未变、且槽位内 seq == 快照。
       不一致重试（最多 4 次）并计入 seq_errors，重试耗尽返回 INVALID_STATE。 */
    for (int attempt = 0; attempt < 4; ++attempt) {
        const uint32_t seq_snapshot = __atomic_load_n(&s_write_seq, __ATOMIC_ACQUIRE);
        if (seq_snapshot == 0u) {
            return ESP_ERR_INVALID_STATE; /* 还没有任何数据 */
        }

        const uint32_t idx =
            (uint32_t)((seq_snapshot - 1u) % IMU_SOURCE_RING_FRAMES);
        imu_sample_t tmp = s_ring[idx];

        const uint32_t seq_after = __atomic_load_n(&s_write_seq, __ATOMIC_ACQUIRE);
        if (seq_after != seq_snapshot) {
            /* 复制期间又有新发布（槽位可能被覆盖）⇒ 重试 */
            s_seq_errors++;
            continue;
        }
        if (tmp.seq != seq_snapshot) {
            /* 样本自带序号与已提交序号不一致：读侧一致性校验失败 */
            s_seq_errors++;
            continue;
        }

        *out = tmp;
        if (fresh != NULL) {
            *fresh = (seq_snapshot != s_reader_last_seq);
            s_reader_last_seq = seq_snapshot;
        }
        return ESP_OK;
    }
    return ESP_ERR_INVALID_STATE; /* 重试耗尽：本拍不返回样本 */
}

imu_source_status_t imu_source_get_status(void) {
    imu_source_status_t st;
    memset(&st, 0, sizeof(st));

    st.running = s_running;
    st.fifo_ok = s_fifo_ok;
    /* 统计字段多数由写者更新（例外：s_seq_errors 由读者 get_latest 更新），
       读一次即可；这里不做原子打包，因为数值只用于观测，偶尔的撕裂不影响判断。 */
    st.published = __atomic_load_n(&s_published, __ATOMIC_RELAXED);
    st.overrun_count = s_overrun;
    st.read_error_count = s_read_error;
    st.batch_count = s_batch_count;
    st.last_level_words = s_last_level;
    st.max_level_words = s_max_level;
    st.last_publish_us = s_last_publish_us;
    st.batch_max_us = s_batch_max_us;
    st.lock_wait_max_us = s_lock_wait_max_us;
    st.lock_hold_max_us = s_lock_hold_max_us;
    st.lock_fail_count = s_lock_fail_count;
    for (unsigned c = 0u; c < IMU_LS_N; c++)
        for (unsigned k = 0u; k < 4u; k++)
            st.lock_stats[c][k] = s_lock_stats[c][k];
    st.int1_isr_count = s_int1_isr_count;
    st.notify_no_task = s_notify_no_task;
    st.fifo_wake_notify = s_fifo_wake_notify;
    st.fifo_wake_timeout = s_fifo_wake_timeout;
    st.fifo_rounds = s_fifo_rounds;
    st.fifo_status_ok = s_fifo_status_ok;
    st.fifo_level_ok = s_fifo_level_ok;
    st.fifo_empty_poll = s_fifo_empty_poll;
    st.fifo_frames_read = s_fifo_frames_read;
    st.first_publish_delay_us =
        (s_first_publish_us < 0 || s_init_done_us < 0)
            ? -1 : (int32_t)((s_first_publish_us - s_init_done_us) / 1u);
    st.fifo_last_status_raw = s_fifo_last_status_raw;
    st.fifo_last_level_raw = s_fifo_last_level_raw;
    st.ovr_poll_hit = s_overrun;
    st.ovr_rise_count = s_ovr_rise;
    st.fifo_full_seen = s_ovr_full_seen;
    st.notify_merged = s_notify_merged;
    st.ovr_last_status2 = s_ovr_last_status2;
    st.ovr_last_diff = s_ovr_last_diff;
    st.post_status_error = s_post_status_error;
    st.level_before_max = s_level_before_max;
    st.post_level_gt_pre = s_post_level_gt_pre;
    st.frame_pair_total = s_frame_pair_total;
    st.frame_pair_identical = s_frame_pair_identical;
    st.seq_errors = s_seq_errors;
    if (s_task != NULL) {
        st.task_stack_hwm_bytes =
            (uint32_t)uxTaskGetStackHighWaterMark(s_task) * (uint32_t)sizeof(StackType_t);
    }

    return st;
}

void imu_source_notify_from_isr(int *higher_priority_task_woken) {
    s_int1_isr_count++;              /* M8-1.1：硬件水印中断确实发生 */
    if (s_task == NULL) {
        s_notify_no_task++;          /* 通知丢失窗口取证 */
        return;
    }
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(s_task, &woken);
    if (higher_priority_task_woken != NULL) {
        *higher_priority_task_woken = (int)woken;
    }
}
