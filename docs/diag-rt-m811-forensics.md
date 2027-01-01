# M8-1.1 FIFO 首帧启动竞态：取证固件与冷启动对照结果

- 日期：2027-01-01；基线固件加取证计数（只统计、不改 FIFO 行为）
- 实验 A（原行为）连续 3 次冷启动 ×45s：**boot1/boot3 FIFO 正常、boot2 复现故障**（1/3 复现率）

## 故障签名（boot2，与正常 boot1/3 对照）

| 计数器 | boot1/boot3（正常） | boot2（故障） | 结论 |
|---|---|---|---|
| `int1_isr` | 72~85（持续增长） | **0**（全程） | **INT1 从未触发** |
| `notify_lost` | 0 | 0 | 审计「机制 A」（s_task==NULL 通知丢失窗口）**排除** |
| `wake=n/t` | n>0/t0（INT1 通知唤醒） | **n0/t41**（全靠 1s 超时兜底） | 任务只靠轮询活着 |
| `st_ok/lvl_ok` | 正常增长 | 33/33（每秒成功访问芯片） | 总线锁与 SPI 访问正常 |
| `empty_poll` / `frames` | 少量 empty / 帧持续增长 | **empty=33 / frames=0** | **FIFO 水位恒 0——硬件 FIFO 没有灌数** |
| `st_raw` | 0x1000 | 0x1000（WATERMARK 位锁存） | watermark 事件曾在芯片侧发生 |
| `first_pub` | ~467ms | **-1（永不）** | 首帧永不产出 |
| `lock fifo/sensor` | sensor 仅 10 次尝试（首帧后切 FIFO 路径） | **sensor 760/760**（直读兜底整场活跃） | 主循环整场 20Hz 直读、FIFO 任务饿死 |
| lock_fail | 0 | 4 | 锁不是主要矛盾（审计机制 B 让路影响有限） |

## 结论

1. **审计「机制 A」（notify 丢失窗口）被数据排除**（notify_lost=0）。
2. **审计「机制 B」（锁失败后等新边沿）影响有限**（boot2 lock_fail 仅 4 次）。
3. **真实故障点在芯片侧**：init 报告成功（寄存器写序列完成）但 **FIFO 硬件未开始灌数**
   （DIFF 恒 0），而 WATERMARK 状态位曾锁存——同一 `lsm6ds3_fifo_start` 序列在不同
   boot 有时未生效。与 `read_all()` 无关（审计已核实其不触碰 FIFO 寄存器）。
4. 主循环直读兜底是**正确的防御行为**（姿态不冻结），不是原因。

## 下一步（驱动级验证，而非猜修）

- `lsm6ds3_fifo_start` 末尾**读回校验**：FIFO_CTRL5（模式/ODR）、FIFO_CTRL1-3（水印）、
  INT1_CTRL、TAP_CFG1(LIR)——写后即读，不一致即重试/报错（怀疑写事务在 SPI 时序上
  偶发未生效，或 CTRL 寄存器写后需要等待 ODR 时钟域切换）。
- 复现时增加寄存器快照取证（复现 boot 里把 FIFO_CTRL1-5/INT1_CTRL 原始值打进 DIAG_RT）。
- 修复判据不变：连续 N 次冷启动 `published` 以 ~100/s 增长。
- 实验B（关闭首帧等待期直读兜底）暂不需要——数据已证明瓶颈在芯片 FIFO 未灌数，而非总线竞争。

---

# M8-1.2 fifo_start 读回校验 + 逐级自愈（2027-01-01）

## 修复内容（components/LSM6DS3）

`lsm6ds3_fifo_start` 重构为三道闸 + 6 次逐级升级重试：

1. **写序列**（原逻辑，内含 configure_custom 的 SWRESET）；
2. **寄存器读回校验**：FIFO_CTRL1/2（水印）、CTRL5（模式+ODR）、TAP_CFG1.LIR、
   INT1_CTRL.FTH 逐字节比对，失败返回 ESP_ERR_INVALID_RESPONSE；
3. **灌数确认**：轮询 FIFO 水位 200ms（100Hz ODR 首字约 20ms）。
   任一闸失败则 BYPASS（+5ms 稳定）重试。升级阶梯：
   - attempt >=2：传感器断电周期（CTRL1_XL/CTRL2_G=0，50ms；>=4 加长到 200ms）；
   - attempt >=3：CTRL3_C BOOT 位（重启内存内容，+10ms）。
   6 次仍失败返回 ESP_ERR_INVALID_RESPONSE，调用方回退直读（实测 20Hz 正常）。
   每次失败均打印分阶段 forensic dump（CTRL1-5/INT1/TAP1/STATUS1+2）。

## 关键取证结论

- **读回校验在故障 boot 中全部通过**：寄存器逐位正确
  （CTRL5=0x26、INT1=0x08、TAP1=0x01、水印 0x12C=300），
  故障点确凿是「FIFO 引擎不灌数」（ST2=0x10 WATERMARK 锁存、DIFF16 恒 0），
  而非寄存器未生效；且传感器本体同时在出数（直读路径 20Hz 正常）。
- **SWRESET 不可恢复**：故障 boot 内含 SWRESET 的重试连续失败；
  BOOT 位阶梯可救回一部分（实测约 1/3 的故障 boot 被救回）。
- **新故障类（M8-1.2 新发现）：WHO_AM_I=0x40**。20+ 次热复位实验累积后出现，
  连续 6 次 boot 三种 SPI 模式一致读出 0x40（历史日志从未出现），
  **USB 断电重启后消失**——芯片存在需要真正断电才能恢复的状态，
  驱动自愈无法覆盖。生产判读：0x40 类故障属硬件级，走 errlog 告警即可。

## 回归（ELF 933f34d5，断电后 10 次冷启动）

- 10/10 引导完成，WHO_AM_I 全部 0x69（0x40 不复现）；
- FIFO 9/10 成功：尝试 1 成功 x8、BOOT 阶梯（尝试 3）救回 x1、
  硬失败 x1（fbp2：ST2=0x10 锁存签名，安全回退直读）；
- 健康 boot first_pub 66~455ms、err=0 ovf=0、无 panic。
- 修复前基线：故障率 1/3 且零恢复；修复后：故障 boot 大部分自愈，
  残余硬失败有安全兜底。

---

# M8-1.2.2 原版 LSM6DS3 BOOT 状态与单一来源修正（2027-01-01）

## 审计驱动修正（29cf381 之上）

1. **P1 BOOT 完成判据改用原版 LSM6DS3 正式状态位**：芯片 WHO_AM_I=0x69 是原版
   LSM6DS3（AN4650），不是 TR-C（0x6A / AN5130）。新增宏
   `LSM6DS3_STATUS_EV_BOOT=0x08`（STATUS_REG 0x1E bit3），以 1ms 粒度轮询
   EV_BOOT 的 1→0 跳变作硬件完成证据；未观察到运行状态/超时/SPI 失败一律
   返回错误并终止恢复，**禁止无完成证据进入 SW_RESET**（旧版读 CTRL3_C.BOOT
   自清不是正式状态位，19 次记录不作为完成证据）。
2. **P1 显式高性能模式**：新增 `LSM6DS3_CTRL6_XL_HM_MODE=0x08`，BOOT 流程明确
   清除该位（0=高性能），不依赖上电默认。
3. **P2 延时向上取整**：`fifo_delay_ms()` 从向下取整改为 ceil，100Hz tick 下
   15ms 实际 >=20ms（旧版只等 10ms）。
4. **P2 完整帧确认**：`fifo_start_wait_filling()` 从水位 >0 改为 >=frame_words
   （双通道 6 字完整六轴帧），300ms 窗口。
5. **单一来源**：`lsm6ds3_configure_custom()` 改为调用 `lsm6ds3_build_ctrl12()`
   取写入编码与灵敏度，消除读回期望与写入编码两份映射重复。
6. **持锁优化 + WHO 取证**：中间恢复轮次只打精简 forensic，最终失败打全量；
   `sensor_app.c` 失败时输出 WHO 三次重试原始序列+SPI 返回码+阶段。

## 测试分类口径（纠正 M8-1.2.1 报告）

- 连续 30 次密集复位属**压力测试**，不是「30 次真实冷启动可靠性」：
  24/27 进入 FIFO 初始化成功（尝试 1 x21、阶梯 3/4/6 各救回 x1）、
  3 次 FIFO 硬失败、3/30 WHO_AM_I 异常（0x40 一次且下轮自愈、0xFF 连续两次）。
  0x40 首帧采样不稳是既有已知硬件现象（sensor_app.c 注释，3 次 50ms 重试缓解）。
- 真实冷启动统计需与压力测试分开，见后续实测记录。

## 30 次真实冷启动（断电后静置节奏，M8-1.2.2 版 ELF 7237e1ee…）

日志 `.workbuddy/log_fz1..30.txt`，每次 10s + 2s 间隔（非密集复位压力）：

- **30/30 引导完成，WHO_AM_I 全部 0x69**（断电后 0xFF 彻底消失）；
- **30/30 进入 FIFO 路径并成功**：尝试 1 直接成功 ×28、尝试 3 救回 ×2；
- 两次尝试 3 均记录到 `BOOT 前 STATUS_REG=0x00` 与
  `BOOT 完成证据：EV_BOOT 1→0` —— 原版 LSM6DS3 正式状态位链路实证有效；
- 首帧 `first_pub` ≈ 25 ms（完整 6 字帧确认口径），`err=0` 全程；
- 4/30 出现 1–3 次启动瞬态 `ovf`（均在尝试 1 成功的 boot，消费任务尚未跟上，
  后续持续发布），属长测需留意的轻微瞬态，不影响姿态连续性。

结论：静置真实冷启动 30/30 零降级；密集复位压力下仍有 ~10% WHO_AM_I 接口
失联与 ~11% FIFO 硬失败，二者属硬件级，已安全降级。

## 20 分钟长测：启动瞬态 ovf 是否累积（2027-01-01）

日志 `.workbuddy/log_soak_ovf20m.txt`（1200s，M8-1.2.2 版主固件）：

- **ovf 从 0 线性增长到 22（约 1.1 次/分钟）** ⇒ 不是仅启动瞬态，而是
  稳态下周期性 FIFO 溢出（CONTINUOUS 模式覆盖最旧数据，属告警非致命）；
- `err=0` 全程、`pub` 持续增长至 41,361,385、`notify_lost=916` 恒定不增长、
  `lock_fail=9` 恒定；心跳 `hb_sensor_attitude=23940`（20Hz × 1200s 完美）、
  主循环 20Hz 稳定、无 E 级错误、无重启；
- 伴随现象（留作后续专项）：`int1_isr` 在 1200s 内累计 ~24M（~20k/s）、
  `rounds` ~375k（~312/s），而传感器 ODR 仅 104Hz ⇒ 存在高频 ISR/排空循环，
  可能是 OVR 周期性触发的相关因素。当前姿态数据连续、无功能退化，
  故仅记录为新 P2 观察项，不在本轮改动 imu_source 排空策略。

---

# M8-1.3 根因定位与修复：INT1 自激排空循环（2027-01-01）

## 审计假设与实证 RCA

审计指出两个代码缺陷，实板数据证实二者叠加即完整解释三大异常：

1. **排空前二次读 FIFO_STATUS**：原流程先 `lsm6ds3_fifo_status()` 查 OVR，
   再调 `lsm6ds3_fifo_level()`（内部又读一次 FIFO_STATUS），然后才读 FIFO 数据。
   驱动启用 `TAP_CFG1.LIR=1`，读状态即清中断锁存；水位仍 ≥ 水印时 INT1 立刻
   重新置位 ⇒ 重复上升沿 ⇒ ISR 风暴。
2. **排空后使用旧 `level` 判断**：`frames = level/6` 读走全部数据后，
   `if (level < 水印) break` 用的仍是排空前旧值（如 300），恒不成立 ⇒
   反复进入下一轮排空，形成「ISR↔排空」自激循环。

三项异常全部由此解释：`int1_isr≈20k/s`（预期 2/s）、`rounds≈312/s`、
`pub≈34,468 帧/s`（100 Hz ODR 下物理不可能；`Δpub == Δframes == 41,361,385`
确认不是抄录错，而是固件真的重复发布了不可能数量的帧）。`ovf=22` 是周期
性真实溢出，但旧计数只统计 OVR 位被观察到次数，未做上升沿去重。

## 修复（M8-1.3）

- `imu_source.c`：排空前只用**一次** `lsm6ds3_fifo_status()` 提取 OVR/FULL 与
  `level`；排空后在**同一把总线锁内**重读状态取得 `level_after`，仅当新水位
  仍 ≥ 水印才进入下一轮，`s_fifo_rounds` 只计入真实后续积压轮次。
- OVR 语义拆分：`ovr_poll_hit`（旧 `ovf`）、`ovr_rise_count`（0→1 上升沿）、
  `fifo_full_seen`、首次上升沿 `STATUS2/DIFF` 快照；`notify_merged` 记录
  `ulTaskNotifyTake` 合并的通知数。DIAG_RT 追加这五项。

## 实测对照

| 指标 | 修复前（20 min 长测） | 修复后（60 s 核验） |
|---|---|---|
| `int1_isr` | ~20,000 /s | **114 / 60s ≈ 1.9 /s**（理论 100/50=2/s ✓） |
| `wake` / `merged` | 718 /s | **n114/t0，merged=0**（一中断一唤醒） |
| `rounds` | ~312 /s | **0** |
| `frames=pub` | ~34,468 /s | **5825 / ~57s ≈ 102 /s**（≈100 Hz ODR ✓） |
| `ovf` / `ovr_rise` | 22 / 20 min | **0 / 0** |

日志 `.workbuddy/log_m813_check.txt`；5 分钟稳态复核
`.workbuddy/log_m813_5m.txt`：`int1_isr=595`（≈2.0/s 精确理论值）、
`wake=n595/t0 merged=0`、`rounds=0`、`frames=pub=30871`（≈103 帧/s）、
`ovf=ovr_rise=full=err=0`、TWDT=0。M8-1 长测异常已闭环。
