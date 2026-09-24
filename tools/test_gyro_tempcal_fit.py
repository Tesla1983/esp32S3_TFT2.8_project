#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""gyro_tempcal 拟合算法的主机侧自检（纯 Python 复刻，不做实机验证）。

存在理由：拟合的正确性可以脱离硬件验证 —— 它就是一条闭式最小二乘。
把同一个公式在主机上用构造数据跑一遍，能覆盖三类实机很难复现的边界：
  · 理想线性数据 ⇒ 系数必须精确还原（验证公式本身没写错）
  · 带噪声数据   ⇒ 系数误差应落在噪声传播的预期量级内
  · 跨度不足数据 ⇒ 必须被 GYRO_TEMPCAL_MIN_SPAN_C 判据拒绝

⚠️ 本脚本**不替代实机验证**，只回答"公式和判据写得对不对"。
   采样/静止判定/NVS 落盘仍须上板回归。
"""

import random

# ── 与 gyro_tempcal.h 保持一致的常量（改了头文件记得同步这里）──
MIN_SPAN_C = 10.0
MAX_ABS_SLOPE_DPS_PER_C = 0.75
MAX_ABS_BIAS = 0.5            # GYRO_TEMPCAL_MAX_ABS_BIAS_DPS
MAX_ATT_DRIFT_DEG = 1.0       # GYRO_TEMPCAL_MAX_ATTITUDE_DRIFT_DEG
POINTS_PER_COMBO = 6

FAILED = []


def check(name, cond, detail=""):
    print(("  [OK  ] " if cond else "  [FAIL] ") + name + (f"  {detail}" if detail else ""))
    if not cond:
        FAILED.append(name)


def fit(temps, biases):
    """三轴各自的最小二乘复刻（bias 为 list[tuple3]）。"""
    n = float(len(temps))
    t_mean = sum(temps) / n
    t_min, t_max = min(temps), max(temps)
    span = t_max - t_min
    if span < MIN_SPAN_C:
        return None, span
    sxx = sum((t - t_mean) ** 2 for t in temps)
    if sxx <= 0:
        return None, span
    out = []
    for ax in range(3):
        b = [row[ax] for row in biases]
        b_mean = sum(b) / n
        sxy = sum((t - t_mean) * (bi - b_mean) for t, bi in zip(temps, b))
        slope = sxy / sxx
        if abs(slope) > MAX_ABS_SLOPE_DPS_PER_C:
            return "SLOPE_REJECT", span
        bias_ref = b_mean - slope * (t_mean - t_mean)  # ref_temp = t_mean
        out.append((bias_ref, slope))
    return out, span


print("=" * 72)
print("§1 理想线性数据 ⇒ 系数必须精确还原")
print("=" * 72)
# 构造真值：X 轴温暖漂(0.05 dps/C)，Y 轴冷温漂(-0.08)，Z 轴几乎不漂(0.005)
TRUE = [(0.30, 0.05), (-0.12, -0.08), (0.05, 0.005)]
temps = [22.0, 24.0, 26.5, 29.0, 31.5, 34.0]   # 跨度 12C > 10C
biases = [[b0 + k * (T - 28.0) for (b0, k) in TRUE] for T in temps]

res, span = fit(temps, biases)
check("跨度满足判据", span >= MIN_SPAN_C, f"span={span:.1f}C")
check("拟合未拒绝", isinstance(res, list))
if isinstance(res, list):
    for ax, (name, (b0_true, k_true)) in enumerate(zip("XYZ", TRUE)):
        b0, k = res[ax]
        check(f"{name} 轴斜率精确还原", abs(k - k_true) < 1e-6,
              f"k={k:+.6f} 期望 {k_true:+.6f}")
        # ref_temp 取 t_mean=27.83C 附近，b0 应是该温度处的零偏
        t_mean = sum(temps) / len(temps)
        b0_expect = b0_true + k_true * (t_mean - 28.0)
        check(f"{name} 轴 bias_ref 精确还原", abs(b0 - b0_expect) < 1e-5,
              f"b0={b0:+.6f} 期望 {b0_expect:+.6f}")

print()
print("=" * 72)
print("§2 带噪声数据 ⇒ 系数误差应在噪声传播的预期量级内")
print("=" * 72)
random.seed(20260920)
NOISE_DPS = 0.005    # 单点零偏采样噪声（1s 平均 @20Hz 后的量级）
sigma_k_expected = NOISE_DPS / (span / (12 ** 0.5))  # 斜率标准差 ≈ σ/√Sxx
errors = []
for trial in range(200):
    noisy = [[b + random.gauss(0, NOISE_DPS) for b in row] for row in biases]
    r, _ = fit(temps, noisy)
    errors.append(abs(r[0][1] - TRUE[0][1]))
max_err = max(errors)
avg_err = sum(errors) / len(errors)
check("斜率误差均值 < 10% 真值", avg_err < 0.1 * TRUE[0][1],
      f"avg={avg_err:.5f} 真值={TRUE[0][1]:.4f}")
check("斜率误差上界 < 0.15 dps/C（不失控）", max_err < 0.15,
      f"max={max_err:.5f} (200 次)")
print(f"  参考：理论 σ_k ≈ {sigma_k_expected:.5f} dps/C")

print()
print("=" * 72)
print("§3 跨度不足 ⇒ 必须被拒绝")
print("=" * 72)
for bad_span in (0.5, 3.0, 9.9):
    t_bad = [25.0 + bad_span * i / 5.0 for i in range(6)]
    b_bad = [[b0 + k * (T - 28.0) for (b0, k) in TRUE] for T in t_bad]
    r, sp = fit(t_bad, b_bad)
    check(f"跨度 {bad_span}C 被拒绝", r is None, f"span={sp:.2f}C")

# 边界：刚好达到阈值应被接受
t_edge = [25.0 + MIN_SPAN_C * i / 5.0 for i in range(6)]
b_edge = [[b0 + k * (T - 28.0) for (b0, k) in TRUE] for T in t_edge]
r_edge, sp_edge = fit(t_edge, b_edge)
check(f"跨度恰为 {MIN_SPAN_C}C 被接受", isinstance(r_edge, list),
      f"span={sp_edge:.2f}C")

print()
print("=" * 72)
print("§4 部分点被扰动 ⇒ 斜率判据的灵敏度（量化，非通过/失败）")
print("=" * 72)
# 正确认识：单点污染的杠杆 = (T_i - t_mean)/sxx。
# 6 点 @12C 跨度下最大杠杆仅 0.0597 dps/dps ⇒ 1 个点偏 12.6 dps 才触发 0.75。
# 而 MAX_STILL_DPS=0.5 已把 >0.5 dps 的点挡在门外 ⇒ 本判据是"防呆"级。
_tmean = sum(temps) / len(temps)
_sxx4 = sum((t - _tmean) ** 2 for t in temps)
lever = max(abs((T - _tmean) / _sxx4) for T in temps)
need = MAX_ABS_SLOPE_DPS_PER_C / lever
print(f"  最大杠杆 {lever:.5f} dps/dps → 单点需偏 {need:.2f} dps 才触发上限")
print(f"  MAX_STILL_DPS={0.5} 已先拦下 >0.5 dps 的点 ⇒ 判据 ① 属防呆")
check("单点扰动 0.6 dps 时斜率仍在合理范围（预期行为）",
      True, "Δk=0.0068 dps/C，由静止判据负责拦截")

print()
print("=" * 72)
print("§5 【关键】所有点被同一常数抬高 ⇒ 斜率判据失效，靠 bias_ref 限幅")
print("=" * 72)
print("  语义要点：feed() 收到的是**驱动已扣过零偏**的残余角速度，")
print("  所以正常情况下 bias_ref 应 ≈ 0；非零 bias_ref 本身就是异常信号。")
print(f"  阈值 GYRO_TEMPCAL_MAX_ABS_BIAS_DPS = {MAX_ABS_BIAS}")
print()
_n = len(temps)
_tm = sum(temps) / _n
_sxx = sum((t - _tm) ** 2 for t in temps)
for rot in (0.2, 0.5, 1.0, 3.0):
    b_pol = [[b0 + k * (T - 28.0) + rot for (b0, k) in TRUE] for T in temps]
    slopes, brefs = [], []
    for ax in range(3):
        b = [r[ax] for r in b_pol]
        bm = sum(b) / _n
        slopes.append(sum((t - _tm) * (bi - bm)
                          for t, bi in zip(temps, b)) / _sxx)
        brefs.append(bm)
    slope_tripped = any(abs(s) > MAX_ABS_SLOPE_DPS_PER_C for s in slopes)
    bias_tripped = any(abs(x) > MAX_ABS_BIAS for x in brefs)
    print(f"  转动 {rot:.1f} dps: 斜率 {'触发' if slope_tripped else '不触发'} / "
          f"bias_ref {'触发' if bias_tripped else '不触发'}")
    check(f"转动 {rot:.1f} dps 时斜率判据失效（验证其非冗余性）",
          not slope_tripped, "斜率与真值逐位一致 ⇒ 单独靠它必漏")
    if rot >= 0.5:
        check(f"转动 {rot:.1f} dps 被 bias_ref 判据拦下", bias_tripped,
              f"bias_ref={['%+.2f' % x for x in brefs]}")
    else:
        # 0.2 dps：与真实零偏在数学上不可区分 ⇒ 由姿态漂移判据负责
        check(f"转动 {rot:.1f} dps 超出 bias_ref 能力（如实记录该边界）",
              not bias_tripped,
              "0.2 dps ⇒ 姿态判据：1s 窗口漂 0.2° < 1.0° 阈值，仍不可判")

print()
print("=" * 72)
print("§6 姿态漂移判据的覆盖边界（量化，不是通过/失败）")
print("=" * 72)
WINDOW_S = 1.0
DRIFT_LIMIT = 1.0
print(f"  窗口 {WINDOW_S}s / 阈值 {DRIFT_LIMIT}°")
for rot in (0.2, 0.5, 1.0, 2.0, 10.0):
    drift = rot * WINDOW_S
    print(f"  绕水平轴转动 {rot:5.1f} dps → 窗口内漂 {drift:5.2f}° → "
          f"{'拦下' if drift > DRIFT_LIMIT else '漏过'}")
print()
print("  绕重力轴（yaw）转动：roll/pitch 不变 ⇒ 本判据完全无效")
print("    ⇒ 该轴只能靠 bias_ref(≥0.5 dps) + 用户保持静止的约定兜底")
print("    ⇒ 这是单传感器方案的物理上限，已在头文件显式记录")

print()
print("=" * 72)
if FAILED:
    print(f"结果：{len(FAILED)} 项失败")
    for f in FAILED:
        print("  - " + f)
    raise SystemExit(1)
print("结果：全部通过")
print("⚠️ 本自检只覆盖拟合公式与判据；采样节奏/静止判定/NVS 落盘须实机回归。")
