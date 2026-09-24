/**
 * @file gyro_tempcal.c
 * @brief 「零偏 - 温度」线性模型的实现。算法与设计理由见 gyro_tempcal.h。
 *
 * 结构：
 *   §1  内部状态与互斥
 *   §2  静止判定与算术小工具
 *   §3  NVS 读写
 *   §4  最小二乘拟合
 *   §5  采集会话状态机（由 feed() 驱动）
 *   §6  对外 API
 */

#include "gyro_tempcal.h"

#include <math.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "GYROCAL";

/* ══════════════════════════════════════════════════════════════════════════
   §1 内部状态
   ══════════════════════════════════════════════════════════════════════════ */

/** 模块级互斥：保护「模型 + 采集状态」的一致性。
    锁粒度刻意放粗（整个 feed/apply/status 各持一次），因为：
      · 调用方只有 sensor 主循环一个写者，竞争几乎为零；
      · 而 apply() 在每拍（20 Hz）被调用，必须保证它拿到的模型是自洽的
        （不能出现"三轴系数更新了一半"的中间状态）。
    持锁时间上限：feed() 里最长的一段是拟合 + 落盘（仅在结算点发生，
    每次开机至多一次），其余路径都是几十条浮点运算。 */
static SemaphoreHandle_t s_lock = NULL;

/** 是否已成功初始化（幂等标记）。 */
static bool s_inited = false;
/** 初始化是否失败（失败后永久停用，apply() 为空操作）。 */
static bool s_disabled = false;

/** 当前生效的模型。 */
static gyro_tempcal_model_t s_model;
/** 模型来源。 */
static gyro_tempcal_src_t s_source = GYRO_TEMPCAL_SRC_NONE;
/** 模型是否可用（决定 apply() 是否真的扣）。 */
static bool s_model_valid = false;

/** 采集会话是否进行中。 */
static bool s_session_active = false;

/** —— 采样平均窗口累加器（当前这一个点）—— */
static float s_win_temp_sum = 0.0f;
static float s_win_gyro_sum[3] = {0.0f, 0.0f, 0.0f};
static uint32_t s_win_frames = 0u;   /**< 本窗口已累加的有效帧数 */
static float s_win_temp_min = 0.0f;  /**< 本窗口温度极值，用于判热瞬态 */
static float s_win_temp_max = 0.0f;
static int64_t s_win_start_us = 0;   /**< 本窗口起点（esp_timer） */

/** 本窗口的姿态参考角与漂移极值（判"绕水平轴缓慢转动"）。 */
static float s_win_roll_ref = 0.0f;
static float s_win_pitch_ref = 0.0f;
static bool s_win_att_ref_valid = false;
static float s_win_att_drift_max = 0.0f;

/** 上一次**结算**标定点的时刻（决定下一个点的启动时机）。 */
static int64_t s_last_point_us = 0;

/**
 * @brief 本会话的**起点**时刻（esp_timer）。
 *
 * 用途：会话超时判据（见头文件 GYRO_TEMPCAL_SESSION_TIMEOUT_MS）。
 * 存在理由：热平衡状态下温度永远跨不满 GYRO_TEMPCAL_MIN_SPAN_C，
 * 若没有时间上限，会话会无限重来、永不出模型。
 *
 * ⚠️ 与 s_last_point_us 语义**不同**：这个只在
 *    gyro_tempcal_start_session() 里写入一次，不随采点推进。
 *
 * ⚠️ **绝不能在 reset_accumulators() 内重置它**！
 *    reset_accumulators() 有两个调用场景：
 *      · 开新会话（start_session）—— 应该重新计时 ✔
 *      · 一轮拟合失败后重开（try_commit 的失败分支）—— **不能**重新计时 ✘
 *    若在函数内统一重置，则"每失败一轮超时就归零" ⇒ 稳态下会话永不超时，
 *    超时判据形同虚设，又回到"永不出模型"。
 *    所以本变量的写入点被刻意放在 start_session() 里、reset 之外。
 */
static int64_t s_session_start_us = 0;

/** —— 已采纳的标定点序列（本会话）—— */
static float s_pt_temp[GYRO_TEMPCAL_POINTS_PER_COMBO];
static float s_pt_bias[GYRO_TEMPCAL_POINTS_PER_COMBO][3];
static uint8_t s_points = 0u;

/** —— 统计（供 status）—— */
static uint8_t s_combos_done = 0u;
static uint8_t s_combos_failed = 0u;
static uint32_t s_model_seq = 0u;   /**< 跨开机累计的拟合序号 */
static float s_last_temp_c = 0.0f;  /**< 最近一次喂进的温度 */
static float s_cur_bias[3] = {0.0f, 0.0f, 0.0f}; /**< 当前施加的修正量 */

/* ══════════════════════════════════════════════════════════════════════════
   §2 小工具
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 微秒单调时基（esp_timer_get_time 的封装）。
 *
 * 用 64 位 µs 而非 tick 计数的理由：本模块要判 30 s / 1 s 两级时间窗，
 * `CONFIG_FREERTOS_HZ = 100` 时 tick 分辨率只有 10 ms，且 32 位 tick 计数
 * 约 497 天回绕（本项目要跑 72 h soak，不该引入这种隐性边界）。
 */
static int64_t now_us(void) { return esp_timer_get_time(); }

/** 三轴向量模长。 */
static float vec_mag3(const float v[3]) {
    return sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

/**
 * @brief 判"当前这一帧是否处于静止且姿态合理"。
 *
 * 两条独立判据（理由见 gyro_tempcal.h「样本合法性判据」）：
 *   · 角速度幅值 —— 直接判"没在转"；
 *   · 加速度模长落在 1 g 附近 —— 排除自由落体 / 大线加速度 /
 *     摆放过于倾斜（此时重力在水平面的投影会污染零偏方向）。
 */
static bool frame_is_still(const float gyro_dps[3], float accel_mag_g) {
    if (vec_mag3(gyro_dps) > GYRO_TEMPCAL_MAX_STILL_DPS) {
        return false;
    }
    if (fabsf(accel_mag_g - 1.0f) > GYRO_TEMPCAL_ACCEL_TOL_G) {
        return false;
    }
    return true;
}

/* ══════════════════════════════════════════════════════════════════════════
   §3 NVS
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 确保 NVS 已初始化。
 *
 * 本项目把 `nvs_flash_init()` 放在了 `wifi_init()` 里（历史原因）。
 * 本模块无法假设自己一定晚于 wifi_task 执行，所以这里对
 * `ESP_ERR_NVS_NOT_INITIALIZED` 做一次幂等的补救。
 * `nvs_flash_init()` 本身幂等（重复调用返回 ESP_OK），所以不担心重复。
 */
static esp_err_t ensure_nvs_ready(void) {
    esp_err_t ret = nvs_flash_init();

    /* 这两个错误码表示分区里没有可用的 NVS 页 / 版本升级：
       需要擦除重建。这里**不**做擦除 —— 擦除会丢掉 WiFi 的凭据
       （同一个 nvs 分区）。让 wifi_init() 去做那件事更合适。
       本模块只上报失败并停用持久化能力。 */
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES ||
        ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_LOGW(TAG, "NVS 需要擦除重建(%s)，本模块跳过持久化",
                 esp_err_to_name(ret));
        return ret;
    }

    return ret;
}

/** 从 NVS 读回模型。成功时填充 s_model / s_source / s_model_valid。 */
static esp_err_t load_model_from_nvs(void) {
    nvs_handle_t h = 0;
    esp_err_t ret = nvs_open(GYRO_TEMPCAL_NVS_NAMESPACE, NVS_READONLY, &h);

    if (ret != ESP_OK) {
        /* NOT_FOUND 是正常情况（第一次开机）。其余错误也只告警不致命。 */
        if (ret != ESP_ERR_NVS_NOT_FOUND) {
            ESP_LOGW(TAG, "nvs_open 失败(%s)，本次无历史模型",
                     esp_err_to_name(ret));
        }
        return ret;
    }

    gyro_tempcal_model_t tmp;
    size_t len = sizeof(tmp);
    memset(&tmp, 0, sizeof(tmp));
    ret = nvs_get_blob(h, GYRO_TEMPCAL_NVS_KEY, &tmp, &len);
    nvs_close(h);

    if (ret == ESP_ERR_NVS_NOT_FOUND) {
        return ret; /* 键不存在：第一次开机，正常 */
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "nvs_get_blob 失败(%s)，忽略历史模型",
                 esp_err_to_name(ret));
        return ret;
    }
    if (len != sizeof(tmp) || tmp.version != GYRO_TEMPCAL_MODEL_VERSION) {
        /* 版本不匹配：拒绝使用。不是错误 —— 直接当作"没有模型"，
           下次拟合会覆盖。这条日志会明确告诉现场"为什么没用上旧模型"。 */
        ESP_LOGW(TAG, "NVS 中的模型版本/长度不匹配(len=%u ver=%u 期望 %u/%u)，丢弃",
                 (unsigned)len, (unsigned)tmp.version,
                 (unsigned)sizeof(tmp), (unsigned)GYRO_TEMPCAL_MODEL_VERSION);
        return ESP_ERR_INVALID_VERSION;
    }

    s_model = tmp;
    s_source = GYRO_TEMPCAL_SRC_NVS;
    s_model_valid = true;
    s_model_seq = tmp.seq;

    ESP_LOGI(TAG,
             "已从 NVS 载入温漂模型(seq=%u, 参考温度 %.1fC, 跨度 %.1fC, n=%u)",
             (unsigned)tmp.seq, tmp.ref_temp_c, tmp.span_c,
             (unsigned)tmp.points_used);
    for (int i = 0; i < 3; i++) {
        ESP_LOGI(TAG, "  %c: bias_ref=%+.3f dps, 斜率=%+.4f dps/C",
                 (char)('X' + i), tmp.axis[i].bias_ref_dps,
                 tmp.axis[i].slope_dps_per_c);
    }

    return ESP_OK;
}

/** 把模型写入 NVS。失败只告警 —— 本次运行不受影响，只影响下次开机。 */
static esp_err_t store_model_to_nvs(const gyro_tempcal_model_t *m) {
    nvs_handle_t h = 0;
    esp_err_t ret = nvs_open(GYRO_TEMPCAL_NVS_NAMESPACE, NVS_READWRITE, &h);

    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "nvs_open(RW) 失败(%s)，模型未落盘", esp_err_to_name(ret));
        return ret;
    }

    ret = nvs_set_blob(h, GYRO_TEMPCAL_NVS_KEY, m, sizeof(*m));
    if (ret == ESP_OK) {
        ret = nvs_commit(h);
    }

    nvs_close(h);

    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "模型落盘失败(%s)，本次运行仍使用内存中的模型",
                 esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "温漂模型已落盘(seq=%u)", (unsigned)m->seq);
    }

    return ret;
}

/* ══════════════════════════════════════════════════════════════════════════
   §4 最小二乘拟合
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 对本会话已采集的点做三轴一阶最小二乘拟合。
 *
 * 闭式解（不需要矩阵库）：
 *     k  = Σ(Ti - T̄)(bi - b̄) / Σ(Ti - T̄)²
 *     b0 = b̄ - k * (T̄ - T_ref)      （T_ref 取 T̄ 最接近的那个点，
 *                                    这样 b0 与 ref_temp 落在一起，
 *                                    数值上最稳、也最有物理意义）
 *
 * @param out 拟合结果；失败时不写入
 * @return ESP_OK 成功；ESP_ERR_INVALID_STATE 跨度不足；
 *         ESP_ERR_INVALID_RESPONSE 系数超出物理合理范围
 */
static esp_err_t fit_model(gyro_tempcal_model_t *out) {
    if (s_points < 2u) {
        return ESP_ERR_INVALID_STATE;
    }

    const float n = (float)s_points;

    /* —— 温度均值与跨度 —— */
    float t_mean = 0.0f;
    float t_min = s_pt_temp[0];
    float t_max = s_pt_temp[0];

    for (uint8_t i = 0u; i < s_points; i++) {
        t_mean += s_pt_temp[i];
        if (s_pt_temp[i] < t_min) {
            t_min = s_pt_temp[i];
        }
        if (s_pt_temp[i] > t_max) {
            t_max = s_pt_temp[i];
        }
    }
    t_mean /= n;

    const float span = t_max - t_min;

    /* 跨度不足：Σ(Ti-T̄)² 太小，斜率会被噪声主导。
       这不是错误，是"这个温度窗口不够好" —— 静默丢弃、重新开一轮。 */
    if (span < GYRO_TEMPCAL_MIN_SPAN_C) {
#if GYRO_TEMPCAL_STEADY_FALLBACK
        /* 开了稳态回退时，本判据的失败是**预期路径**而非异常：
           紧接着 try_commit() 就会调 fit_model_steady() 成功建立模型。
           所以降到 DEBUG，避免现场日志出现"丢弃、重新开始"这种
           看起来像故障、实际即将成功误导性信息。 */
        ESP_LOGD(TAG, "温度跨度 %.1fC < %.1fC，常规一阶拟合不可行，转稳态回退",
                 span, GYRO_TEMPCAL_MIN_SPAN_C);
#else
        ESP_LOGI(TAG, "本会话温度跨度 %.1fC < %.1fC，本轮样本丢弃、重新开始",
                 span, GYRO_TEMPCAL_MIN_SPAN_C);
#endif
        return ESP_ERR_INVALID_STATE;
    }

    /* —— 分母：温度离差平方和（三轴共用）—— */
    float sxx = 0.0f;
    for (uint8_t i = 0u; i < s_points; i++) {
        const float dt = s_pt_temp[i] - t_mean;
        sxx += dt * dt;
    }

    if (sxx <= 0.0f) { /* 理论上被上面的 span 检查挡住，这里只是兜底 */
        return ESP_ERR_INVALID_STATE;
    }

    gyro_tempcal_model_t m;
    memset(&m, 0, sizeof(m));
    m.version = GYRO_TEMPCAL_MODEL_VERSION;
    m.ref_temp_c = t_mean;
    m.points_used = s_points;
    m.span_c = span;
    m.seq = s_model_seq + 1u;

    for (int ax = 0; ax < 3; ax++) {
        /* —— 每轴各自的零偏均值与协方差 —— */
        float b_mean = 0.0f;
        for (uint8_t i = 0u; i < s_points; i++) {
            b_mean += s_pt_bias[i][ax];
        }
        b_mean /= n;

        float sxy = 0.0f;
        for (uint8_t i = 0u; i < s_points; i++) {
            sxy += (s_pt_temp[i] - t_mean) * (s_pt_bias[i][ax] - b_mean);
        }

        const float slope = sxy / sxx;

        /* ── 合理性判据 ①：斜率（拦"部分点被扰动"）──
           手册最差 ±0.15 dps/℃；超过 GYRO_TEMPCAL_MAX_ABS_SLOPE_DPS_PER_C
           说明样本被运动污染或跨度不足，宁可不用模型。 */
        if (fabsf(slope) > GYRO_TEMPCAL_MAX_ABS_SLOPE_DPS_PER_C) {
            ESP_LOGW(TAG,
                     "轴 %c 拟合斜率 %+.4f dps/C 超出合理上限 %.2f，整体拒绝",
                     (char)('X' + ax), slope,
                     GYRO_TEMPCAL_MAX_ABS_SLOPE_DPS_PER_C);
            return ESP_ERR_INVALID_RESPONSE;
        }

        const float bias_ref = b_mean - slope * (t_mean - m.ref_temp_c);

        /* ── 合理性判据 ②：截距（拦"所有点被同一常数抬高"）──
           ⚠️ 这条**不是冗余**：设备在缓慢匀速转动（或转动方向恰好垂轴）时，
              每个点的零偏被同一常数抬高 ⇒ 斜率逐位不变、判据 ① 永不触发，
              但截距被污染。而截距误差是恒定注入 yaw、不随时间衰减的：
              1 dps = 每分钟 60° 航向漂移，比斜率误差危害更直接。
              阈值与驱动的零偏限幅对齐（见头文件说明）。 */
        if (fabsf(bias_ref) > GYRO_TEMPCAL_MAX_ABS_BIAS_DPS) {
            ESP_LOGW(TAG,
                     "轴 %c 参考零偏 %+.3f dps 超出合理上限 %.2f（疑似标定期间"
                     "设备在缓慢转动），整体拒绝",
                     (char)('X' + ax), bias_ref,
                     GYRO_TEMPCAL_MAX_ABS_BIAS_DPS);
            return ESP_ERR_INVALID_RESPONSE;
        }

        m.axis[ax].slope_dps_per_c = slope;
        m.axis[ax].bias_ref_dps = bias_ref;
    }

    *out = m;
    return ESP_OK;
}

/* ══════════════════════════════════════════════════════════════════════════
   §5 采集会话状态机
   ══════════════════════════════════════════════════════════════════════════ */

/**
 * @brief 清空已采集的点与窗口累加器，准备重开一轮。
 *
 * ⚠️ **本函数刻意不碰 s_session_start_us**（会话超时计时起点）。
 *    原因见 s_session_start_us 的声明注释：本函数既被"开新会话"调用，
 *    也被"拟合失败后重开一轮"调用；若在此重置计时，稳态下每失败一轮
 *    超时就归零 ⇒ 会话永不超时 ⇒ 又回到"永远凑不满跨度、永不出模型"。
 *    计时起点只在 gyro_tempcal_start_session() 里单独设置。
 */
static void reset_accumulators(void) {
    s_points = 0u;
    s_win_frames = 0u;
    s_win_temp_sum = 0.0f;
    s_win_gyro_sum[0] = 0.0f;
    s_win_gyro_sum[1] = 0.0f;
    s_win_gyro_sum[2] = 0.0f;
    s_win_att_ref_valid = false;
    s_win_att_drift_max = 0.0f;
    s_win_start_us = now_us();
}

/** 清空**当前窗口**的累加器（不动已采纳的点序列）——用于"窗口被污染作废"。 */
static void reset_window(void) {
    s_win_frames = 0u;
    s_win_temp_sum = 0.0f;
    s_win_gyro_sum[0] = 0.0f;
    s_win_gyro_sum[1] = 0.0f;
    s_win_gyro_sum[2] = 0.0f;
    s_win_att_ref_valid = false;
    s_win_att_drift_max = 0.0f;
}

/** 两角之差取最短弧（防 ±180 边界跳变）。 */
static float angle_diff_deg(float a, float b) {
    float d = a - b;

    while (d >= 180.0f) {
        d -= 360.0f;
    }
    while (d < -180.0f) {
        d += 360.0f;
    }

    return d;
}

/**
 * @brief 结算一个标定点（把窗口平均值压入点序列）。
 *
 * 在压入前做两道合法性检查：
 *   ① 窗口内温度变化是否过剧烈（GYRO_TEMPCAL_MAX_DT_PER_POINT_C）；
 *   ② 窗口内姿态漂移是否超限（GYRO_TEMPCAL_MAX_ATTITUDE_DRIFT_DEG）
 *      —— 拦住"绕水平轴缓慢匀速转动"，那是 bias_ref 限幅看不见的区间。
 *
 * @return true  = 点被采纳（s_points 已 +1），或窗口已满；
 *         false = 窗口被拒（未采纳），调用方**不应**推进采点间隔计时。
 *
 * ⚠️ 为什么要返回 bool（实机回归发现的缺陷）：
 *    早期版本是 void，调用方无条件推进 s_last_point_us，导致
 *    "窗口被拒 ⇒ 这个点白扔了 ⇒ 还要再等一整个 30 s 间隔"，
 *    实测有效采点周期从设计的 31 s 恶化到 **62 s**。
 *    两个缺陷叠加（周期翻倍 + 热板跨度不足）会让会话永远凑不出模型。
 */
static bool settle_point(void) {
    if (s_win_frames == 0u) {
        return false; /* 整窗都不静止：这个点作废 */
    }

    const float t_avg = s_win_temp_sum / (float)s_win_frames;

    if ((s_win_temp_max - s_win_temp_min) > GYRO_TEMPCAL_MAX_DT_PER_POINT_C) {
        ESP_LOGD(TAG, "窗口内温度变化 %.2fC 过大，点作废",
                 s_win_temp_max - s_win_temp_min);
        return false;
    }

    /* 姿态稳定性：见头文件对本判据覆盖范围的说明（含已知盲区）。 */
    if (s_win_att_ref_valid &&
        s_win_att_drift_max > GYRO_TEMPCAL_MAX_ATTITUDE_DRIFT_DEG) {
        ESP_LOGW(TAG,
                 "窗口内姿态漂移 %.2f° > %.2f°（疑似缓慢转动），点作废",
                 s_win_att_drift_max, GYRO_TEMPCAL_MAX_ATTITUDE_DRIFT_DEG);
        return false;
    }

    if (s_points >= GYRO_TEMPCAL_POINTS_PER_COMBO) {
        /* 已满：正常流程会在满之前就触发拟合，走到这里说明是边界竞态。
           返回 true（语义="窗口已处理"）而非 false —— 若返回 false，
           调用方不推进间隔计时，下个 tick 又会进来又被拒，形成
           20 Hz 空转。虽然紧随其后的 try_commit() 会立刻改变状态，
           但没必要留这个隐患。 */
        return true;
    }

    s_pt_temp[s_points] = t_avg;
    for (int ax = 0; ax < 3; ax++) {
        s_pt_bias[s_points][ax] = s_win_gyro_sum[ax] / (float)s_win_frames;
    }
    s_points++;

    ESP_LOGI(TAG, "标定点 %u/%u: T=%.1fC  bias=(%+.3f %+.3f %+.3f) dps (窗内 %u 帧)",
             (unsigned)s_points, (unsigned)GYRO_TEMPCAL_POINTS_PER_COMBO,
             t_avg, s_pt_bias[s_points - 1u][0], s_pt_bias[s_points - 1u][1],
             s_pt_bias[s_points - 1u][2], (unsigned)s_win_frames);
    return true;
}

/**
 * @brief 稳态回退拟合：温度无变化时只标定 bias_ref（斜率置 0）。
 *
 * 触发场景与理由见 gyro_tempcal.h 的 GYRO_TEMPCAL_STEADY_FALLBACK。
 * 质量关改用**点间一致性**（因为没有斜率这个独立自由度可交叉验证）：
 * 每轴取所有点的均值作 bias_ref，并检查各点相对均值的最大偏离
 * 是否在 GYRO_TEMPCAL_STEADY_MAX_SPREAD_DPS 之内。
 *
 * @return ESP_OK 通过；ESP_ERR_INVALID_STATE 点间离散度过大（工况不稳）
 */
static esp_err_t fit_model_steady(gyro_tempcal_model_t *out) {
    if (s_points < GYRO_TEMPCAL_MIN_POINTS_FOR_STEADY) {
        return ESP_ERR_INVALID_STATE;
    }

    gyro_tempcal_model_t m;
    memset(&m, 0, sizeof(m));
    m.version = GYRO_TEMPCAL_MODEL_VERSION;
    m.points_used = s_points;
    m.seq = s_model_seq + 1u;

    /* 参考温度取所有点的均值（跨度小，取哪个点都差不多；均值最稳）。 */
    float t_mean = 0.0f;
    float t_min = s_pt_temp[0];
    float t_max = s_pt_temp[0];

    for (uint8_t i = 0u; i < s_points; i++) {
        t_mean += s_pt_temp[i];
        if (s_pt_temp[i] < t_min) {
            t_min = s_pt_temp[i];
        }
        if (s_pt_temp[i] > t_max) {
            t_max = s_pt_temp[i];
        }
    }
    t_mean /= (float)s_points;
    m.ref_temp_c = t_mean;
    m.span_c = t_max - t_min;

    for (int ax = 0; ax < 3; ax++) {
        float b_mean = 0.0f;

        for (uint8_t i = 0u; i < s_points; i++) {
            b_mean += s_pt_bias[i][ax];
        }
        b_mean /= (float)s_points;

        /* ── 质量关 ①：绝对量级 ──
           ⚠️ 这一关在稳态路径下**尤其关键**，因为它和"点间一致性"
           是两个正交的失效模式，后者拦不住前者：
             · 一致性判据拦"点在抖"（离散度大）；
             · 但设备**匀速缓慢转动**时，各点零偏被**同一常数**抬高
               ⇒ 离散度很小（判据 ① 通过），而 b_mean 已被污染成
               那个转动速度 ⇒ 会把真实角速度当成永久零偏扣掉，
               1 dps = 每分钟 60° 的恒定航向漂移。
           常规路径由 fit_model() 的同类判据守门，稳态路径必须自己补上。
           语义依据见头文件 MAX_ABS_BIAS_DPS：feed() 收到的是驱动已扣过
           零偏的残余，静止时理应 ≈ 0，故非零本身即异常信号。 */
        if (fabsf(b_mean) > GYRO_TEMPCAL_MAX_ABS_BIAS_DPS) {
            ESP_LOGW(TAG,
                     "稳态回退被拒：轴 %c 平均零偏 %+.3f dps 超出合理上限 "
                     "%.2f（疑似标定期间设备在缓慢转动）",
                     (char)('X' + ax), b_mean,
                     GYRO_TEMPCAL_MAX_ABS_BIAS_DPS);
            return ESP_ERR_INVALID_RESPONSE;
        }

        /* 质量关 ②：点间一致性。没有斜率可查，就用离散度兜底。 */
        float spread = 0.0f;

        for (uint8_t i = 0u; i < s_points; i++) {
            const float d = fabsf(s_pt_bias[i][ax] - b_mean);

            if (d > spread) {
                spread = d;
            }
        }

        if (spread > GYRO_TEMPCAL_STEADY_MAX_SPREAD_DPS) {
            ESP_LOGW(TAG,
                     "稳态回退被拒：轴 %c 点间离散 %.3f dps > %.2f（工况不稳）",
                     (char)('X' + ax), spread,
                     GYRO_TEMPCAL_STEADY_MAX_SPREAD_DPS);
            return ESP_ERR_INVALID_STATE;
        }

        /* 斜率置 0：温度不变时该项恒为 0，取任何值都不影响输出；
           等将来采到有温差的样本再覆盖成真斜率。 */
        m.axis[ax].slope_dps_per_c = 0.0f;
        m.axis[ax].bias_ref_dps = b_mean;

        ESP_LOGI(TAG, "  稳态回退 轴 %c: bias_ref=%+.3f dps (离散 %.3f)",
                 (char)('X' + ax), b_mean, spread);
    }

    *out = m;
    return ESP_OK;
}

/**
 * @brief 点数已满 ⇒ 尝试拟合并落盘。返回是否成功。
 *
 * 失败（跨度不足 / 系数不合理）时**重开一轮**：清空点数、静默继续采集。
 * 已有模型（来自 NVS）不受影响，继续生效。
 */
static bool try_commit(void) {
    s_combos_done++;

    gyro_tempcal_model_t m;

    esp_err_t fit_ret = fit_model(&m);

    /* ── 跨度不足 ⇒ 尝试稳态回退 ──
       实测场景：板子已热（长期通电），温度跨度只有 0.3℃，永远到不了 10℃。
       此时斜率本就无法辨识（且不需要，因为 T 不变），真正有价值的是
       bias_ref。回退路径用"点间一致性"替代"斜率合理性"做质量关。
       见 gyro_tempcal.h 的 GYRO_TEMPCAL_STEADY_FALLBACK。 */
    if (fit_ret != ESP_OK) {
#if GYRO_TEMPCAL_STEADY_FALLBACK
        const esp_err_t steady_ret = fit_model_steady(&m);

        if (steady_ret == ESP_OK) {
            ESP_LOGI(TAG,
                     "温漂模型以【稳态回退】建立(seq=%u)：温度跨度仅 %.1fC，"
                     "斜率暂置 0，仅标定当前温度零偏",
                     (unsigned)m.seq, m.span_c);
            fit_ret = ESP_OK;
        } else {
            s_combos_failed++;
            reset_accumulators();
            return false;
        }
#else
        s_combos_failed++;
        reset_accumulators();
        return false;
#endif
    }

    /* 先更新内存（本次运行立即受益），再落盘（下次开机受益）。
       即使落盘失败也不回滚内存 —— 落盘失败只影响下次开机。 */
    s_model = m;
    s_model_valid = true;
    s_source = GYRO_TEMPCAL_SRC_SESSION;
    s_model_seq = m.seq;

    ESP_LOGI(TAG,
             "温漂模型拟合成功(seq=%u, 参考温度 %.1fC, 跨度 %.1fC, n=%u)",
             (unsigned)m.seq, m.ref_temp_c, m.span_c, (unsigned)m.points_used);
    for (int i = 0; i < 3; i++) {
        ESP_LOGI(TAG, "  %c: bias_ref=%+.3f dps, 斜率=%+.4f dps/C",
                 (char)('X' + i), m.axis[i].bias_ref_dps,
                 m.axis[i].slope_dps_per_c);
    }

    (void)store_model_to_nvs(&m);

    /* 拟合成功即会话结束：开机只标一次，之后的温度变化由模型外推覆盖。 */
    s_session_active = false;
    reset_accumulators();

    return true;
}

/* ══════════════════════════════════════════════════════════════════════════
   §6 对外 API
   ══════════════════════════════════════════════════════════════════════════ */

esp_err_t gyro_tempcal_init(void) {
    if (s_lock != NULL) {
        return ESP_OK; /* 幂等 */
    }

    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        ESP_LOGE(TAG, "建互斥量失败，模块停用");
        s_disabled = true;
        return ESP_ERR_NO_MEM;
    }

    if (ensure_nvs_ready() == ESP_OK) {
        (void)load_model_from_nvs(); /* 失败/无模型都不是错误 */
    }

    s_inited = true;
    s_win_start_us = now_us();
    s_last_point_us = now_us();

    if (!s_model_valid) {
        ESP_LOGI(TAG, "初始化完成：暂无温漂模型，等待本次开机的自动标定");
    }

    return ESP_OK;
}

esp_err_t gyro_tempcal_start_session(void) {
    if (s_disabled || s_lock == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (s_session_active) {
        xSemaphoreGive(s_lock);
        return ESP_OK; /* 幂等 */
    }

    s_session_active = true;
    reset_accumulators();
    s_last_point_us = now_us();
    /* 会话超时的计时起点。⚠️ 必须在这里、而不是 reset_accumulators() 里设置：
       后者也被"拟合失败后重开一轮"复用，在那里重置会让会话无限续命。 */
    s_session_start_us = s_last_point_us;

    ESP_LOGI(TAG,
             "自动标定会话开始：目标 %u 点、跨度 ≥ %.1fC、采点间隔 %u s、"
             "会话上限 %u min；期间请保持设备静止（已有模型则继续生效）",
             (unsigned)GYRO_TEMPCAL_POINTS_PER_COMBO, GYRO_TEMPCAL_MIN_SPAN_C,
             (unsigned)(GYRO_TEMPCAL_SAMPLE_INTERVAL_MS / 1000u),
             (unsigned)(GYRO_TEMPCAL_SESSION_TIMEOUT_MS / 60000u));

    xSemaphoreGive(s_lock);
    return ESP_OK;
}

bool gyro_tempcal_feed(float temp_c, const float gyro_dps[3],
                       float accel_mag_g, float roll_deg, float pitch_deg) {
    if (s_disabled || s_lock == NULL || /* 未初始化 */ !s_inited) {
        return false;
    }
    if (gyro_dps == NULL) {
        return false;
    }

    const int64_t t = now_us();
    bool committed = false;

    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        /* 拿不到锁（与 apply()/status 抢）⇒ 本帧丢弃。丢一帧对
           30 s 采样节奏毫无影响，绝不等待。 */
        return false;
    }

    s_last_temp_c = temp_c;

    if (s_session_active) {
        const bool still = frame_is_still(gyro_dps, accel_mag_g);

        /* 采点间隔未到：不累加，只等。这样"每隔 30 s 取 1 s 窗口"
           的时间结构才成立（否则窗口会连成一片，温度全部挤在一起）。 */
        const bool interval_elapsed =
            (t - s_last_point_us) >=
            (int64_t)GYRO_TEMPCAL_SAMPLE_INTERVAL_MS * 1000;

        if (still && interval_elapsed) {
            /* 窗口起点：第一次有静止帧时开窗 */
            if (s_win_frames == 0u) {
                s_win_start_us = t;
                s_win_temp_min = temp_c;
                s_win_temp_max = temp_c;
                s_win_att_ref_valid = false;
                s_win_att_drift_max = 0.0f;
            }

            s_win_temp_sum += temp_c;
            s_win_gyro_sum[0] += gyro_dps[0];
            s_win_gyro_sum[1] += gyro_dps[1];
            s_win_gyro_sum[2] += gyro_dps[2];
            s_win_frames++;

            if (temp_c < s_win_temp_min) {
                s_win_temp_min = temp_c;
            }
            if (temp_c > s_win_temp_max) {
                s_win_temp_max = temp_c;
            }

            /* ── 姿态稳定性跟踪 ──
               以**窗口第一帧**的姿态为参考，累计窗口内的最大偏离。
               判据理由见头文件：绕水平轴的缓慢转动会让 roll/pitch
               持续漂移，而陀螺的瞬时读数可能仍在静止阈值之下。
               调用方传 NAN 表示本帧不提供姿态 ⇒ 跳过该判据。 */
            if (!isnan(roll_deg) && !isnan(pitch_deg)) {
                if (!s_win_att_ref_valid) {
                    s_win_roll_ref = roll_deg;
                    s_win_pitch_ref = pitch_deg;
                    s_win_att_ref_valid = true;
                } else {
                    const float dr = fabsf(angle_diff_deg(roll_deg,
                                                          s_win_roll_ref));
                    const float dp = fabsf(angle_diff_deg(pitch_deg,
                                                          s_win_pitch_ref));
                    const float d = (dr > dp) ? dr : dp;

                    if (d > s_win_att_drift_max) {
                        s_win_att_drift_max = d;
                    }
                }
            }

            /* 窗口够长 ⇒ 结算一个点 */
            if ((t - s_win_start_us) >=
                (int64_t)GYRO_TEMPCAL_AVERAGE_MS * 1000) {
                const bool adopted = settle_point();

                reset_window();

                /* ⚠️ 只在点被**采纳**时才推进间隔计时（实机回归修正）。
                   被拒（窗口内温变过大 / 姿态漂移超限）时保持
                   s_last_point_us 不动 ⇒ 下一个静止帧立即重试，
                   而不是白等一整个 30 s。
                   修正前实测有效周期 62 s（≈2×设计值 31 s）。 */
                if (adopted) {
                    s_last_point_us = t;

                    if (s_points >= GYRO_TEMPCAL_POINTS_PER_COMBO) {
                        committed = try_commit();
                    }
                }
            }
        } else if (!still) {
            /* 不静止：把已开但未满的窗口作废（这一小段被运动污染了） */
            if (s_win_frames > 0u) {
                reset_window();
            }
        }

        /* ── 会话超时 ⇒ 按稳态路径收尾 ──
           放在窗口处理**之后**判：让本拍刚结算的点先入列，
           超时时刻采集到的数据不会被浪费。

           走 try_commit() ⇒ fit_model() 跨度判据必失败 ⇒
           自动落到 GYRO_TEMPCAL_STEADY_FALLBACK 分支。
           这正是设计意图：稳态下斜率本就不可辨识（也不需要），
           但 bias_ref 有实打实的价值（实测能消掉 −0.1 dps ≈ 6°/min 的漂移）。 */
        if (s_session_active && !committed &&
            (t - s_session_start_us) >=
                (int64_t)GYRO_TEMPCAL_SESSION_TIMEOUT_MS * 1000) {
            if (s_points >= GYRO_TEMPCAL_MIN_POINTS_FOR_STEADY) {
                ESP_LOGW(TAG,
                         "标定会话超时(%u min)，以稳态回退收尾：已采 %u 点",
                         (unsigned)(GYRO_TEMPCAL_SESSION_TIMEOUT_MS / 60000u),
                         (unsigned)s_points);
                committed = try_commit();
            } else {
                ESP_LOGW(TAG,
                         "标定会话超时且点数不足(%u < %u)，本轮放弃，"
                         "等待下次开机重试",
                         (unsigned)s_points,
                         (unsigned)GYRO_TEMPCAL_MIN_POINTS_FOR_STEADY);
                s_combos_failed++;
                s_session_active = false;
                reset_accumulators();
            }
        }
    }

    xSemaphoreGive(s_lock);
    return committed;
}

float gyro_tempcal_apply(float temp_c, float gyro[3]) {
    if (s_disabled || s_lock == NULL || gyro == NULL) {
        return 0.0f;
    }

    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        return 0.0f; /* 拿不到锁：本帧不修正（比等待更安全） */
    }

    float applied = 0.0f;

    if (s_model_valid) {
        const float dt = temp_c - s_model.ref_temp_c;

        for (int ax = 0; ax < 3; ax++) {
            const float b = s_model.axis[ax].bias_ref_dps +
                            s_model.axis[ax].slope_dps_per_c * dt;
            gyro[ax] -= b;
            s_cur_bias[ax] = b;
            applied += fabsf(b);
        }
    } else {
        s_cur_bias[0] = 0.0f;
        s_cur_bias[1] = 0.0f;
        s_cur_bias[2] = 0.0f;
    }

    xSemaphoreGive(s_lock);
    return applied;
}

gyro_tempcal_status_t gyro_tempcal_get_status(void) {
    gyro_tempcal_status_t st;
    memset(&st, 0, sizeof(st));

    if (s_disabled || s_lock == NULL) {
        st.source = GYRO_TEMPCAL_SRC_NONE;
        st.valid = false;
        return st;
    }

    /* 状态读取用 0 超时保底：拿不到就返回"上一次已知值 + 保守标志"，
       绝不因为观测本身而阻塞业务。 */
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {
        st.source = s_source;
        st.valid = s_model_valid;
        st.session_active = s_session_active;
        st.points_collected = s_points;
        st.combos_done = s_combos_done;
        st.combos_failed = s_combos_failed;
        st.last_temp_c = s_last_temp_c;
        st.model = s_model;
        for (int i = 0; i < 3; i++) {
            st.current_bias[i] = s_cur_bias[i];
        }
        return st;
    }

    st.source = s_source;
    st.valid = s_model_valid;
    st.session_active = s_session_active;
    st.points_collected = s_points;
    st.combos_done = s_combos_done;
    st.combos_failed = s_combos_failed;
    st.last_temp_c = s_last_temp_c;
    st.model = s_model;
    for (int i = 0; i < 3; i++) {
        st.current_bias[i] = s_cur_bias[i];
    }

    xSemaphoreGive(s_lock);
    return st;
}

esp_err_t gyro_tempcal_erase_nvs(void) {
    if (s_disabled) {
        return ESP_ERR_INVALID_STATE;
    }

    nvs_handle_t h = 0;
    esp_err_t ret = nvs_open(GYRO_TEMPCAL_NVS_NAMESPACE, NVS_READWRITE, &h);

    if (ret != ESP_OK) {
        return ret;
    }

    ret = nvs_erase_key(h, GYRO_TEMPCAL_NVS_KEY);
    if (ret == ESP_OK) {
        ret = nvs_commit(h);
    } else if (ret == ESP_ERR_NVS_NOT_FOUND) {
        ret = ESP_OK; /* 本来就没有：视为成功 */
    }

    nvs_close(h);

    ESP_LOGI(TAG, "擦除 NVS 模型: %s（内存中的模型继续生效到本次关机）",
             esp_err_to_name(ret));
    return ret;
}
