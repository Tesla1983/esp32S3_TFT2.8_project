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

# M8-1.3 INT1 中断风暴修复与 RCA 边界（2027-01-01）

> M8-1.3.1 复审更正：本节旧标题「INT1 自激排空循环」与旧 RCA 表述
> 「两个缺陷完整解释所有异常」**过度断言，已作废**。保留修复与实测数据，
> 因果链边界按下方及 M8-1.3.1 节执行。

## 已确认的代码缺陷与修复效果

1. **排空前二次读 FIFO_STATUS（成立）**：原流程先 `lsm6ds3_fifo_status()`
   查 OVR，再调 `lsm6ds3_fifo_level()`（内部又读一次 FIFO_STATUS），然后才读
   FIFO 数据。驱动启用 `TAP_CFG1.LIR=1`，读状态即清中断锁存；水位仍 ≥ 水印时
   INT1 可能立刻重新置位。修复后 `int1_isr` 从 ~20k/s 降到 ~2/s，与该机制高度吻合。
2. **排空后使用旧 `level` 判断（成立，但非无限循环）**：2e5a643 已有
   `IMU_SOURCE_MAX_DRAIN_ROUNDS=2u` 上限，第二轮会重新读取新水位；旧值只造成
   **几乎每轮唤醒都多做一次无谓的第二轮状态探测**（多一次 LIR 锁存清除与总线
   开销）、`rounds` 虚高，不能单独解释 34,468 帧/s。修复后改为读排空后的新水位。

## 未完全证明的部分：`pub=41,361,385`

- `ring_publish()` 每帧 `s_published++`，`s_fifo_frames_read += n` 也来自同一批
  请求帧数 `n`，因此 **`Δpub == Δframes` 不是两套独立计数对硬件真实数据量的交叉验证**。
- ST 数据手册规定：FIFO 空后继续读 `FIFO_DATA_OUT` 会返回最后一个样本；
  多字节连续读具有专门的循环读取行为。旧版高频探测下存在「重复发布旧样本」的
  可能性，但没有抓取旧版每批 `level_before/请求帧数/level_after` 与原始六字，
  故 **41,361,385 的完整因果链尚未证明**，不得仅凭修复前后对照下结论。
- 当前固件的独立验证见 M8-1.3.1 节（精确计时窗口 + 批内六字新鲜度）。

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
| `frames=pub` | ~34,468 /s（成因未完全证明） | **5825 / ~57s ≈ 102 /s**（≈104 Hz 实际 ODR ✓） |
| `ovf` / `ovr_rise` | 22 / 20 min（旧 `ovf`=OVR 位命中次数） | **0 / 0** |

日志 `.workbuddy/log_m813_check.txt`；5 分钟稳态复核
`.workbuddy/log_m813_5m.txt`：`int1_isr=595`（≈2.0/s 精确理论值）、
`wake=n595/t0 merged=0`、`rounds=0`、`frames=pub=30871`（≈103 帧/s）、
`ovf=ovr_rise=full=err=0`、TWDT=0。M8-1 中断风暴异常已闭环；旧 `pub` 异常留待
独立取证结论（见下节）。

---

# M8-1.3.1 复审修正与独立取证（2027-01-01）

## 审计清单落地

1. **排空后状态读失败不再沿用旧水位（P1 真实代码缺陷）**：新增 `post_status_ok`
   标志；`lsm6ds3_fifo_status()` 失败时 `s_post_status_error++` 且 `s_read_error++`，
   直接退出本轮排空，禁止用旧 `level` 误判还有积压。
2. **双快照 OVR/FULL 统一观测与去重**：排空前/排空后两个状态快照都过
   `fifo_observe_status()`，由 `s_ovr_prev` 去重。`ovr_poll_hit` = 采样到 OVR=1
   的次数；`ovr_rise_count` 严格定义为**采样到的 OVR 位 0→1 转换次数**，不是
   ST 定义的「真实独立物理溢出事件数」，仅作上界参考。
3. **注释更正**：`imu_source.c` 函数头与 `level_after` 段注释明确区分「最早
   `goto drain` 无出口紧循环」与「2e5a643 有 2 轮上限的额外探测轮次」。
4. **ODR 口径核实（M8-1.3.2 复审更正）**：`LSM6DS3_ODR_FIFO_100HZ=0x20`
   ⇒ `ODR_FIFO=0100`。ST 对**原版 LSM6DS3** 的两份文档本身就不一致：
   - 原版数据手册 DocID026899 Rev 8 Table 35：0100 = **104 Hz**；
   - 原版 AN4650 DocID027415 Rev 1 Table 62：0100 = **100 Hz**；
   - LSM6DS3TR-C 数据手册 DocID030071 Rev 3 Table 41 同为 0100 = 104 Hz。
   「104 Hz 仅属 TR-C」的审计判断不成立；板测 103.78 帧/s 与原版手册
   Table 35 的 104 Hz 档一致，与 AN4650 的 100 Hz 口径相差 +3.8%，
   该差异必须如实说明而非隐去。传感器 ODR（CTRL1_XL/CTRL2_G）= 104 Hz
   是另一套编码，不可与 FIFO ODR 混用。50 帧水印理论通知率
   104/50 ≈ 2.08 次/s（100 Hz 口径为 2.00 次/s）。

## 独立取证（不再把 `pub==frames` 当交叉验证）

DIAG_RT 新增 `t_us`（`esp_timer_get_time()` 绝对 µs，用于精确窗口）、
`post_err`、`lvl_gt_pre`（原 `lvl_mis`，仅表示「排空后水位 > 排空前水位的
次数」，**不是**完整水位一致性判据）、`lvl_bmax`、`dup=identical/total`
（相邻已发布帧原始六字逐字比较，识别典型 FIFO 空读重复样本特征）。

5 分钟稳态窗口（ELF `954c1625…`，日志 `.workbuddy/log_m8131_5m.txt`）：

| 指标 | 值 | 判读 |
|---|---|---|
| 精确窗口 | `t_us` 963,198 → 298,438,156 ⇒ **297.475 s** | 非整数分钟估算 |
| `Δpub` | 30,872 ⇒ **103.78 帧/s** | 原版手册 104 Hz 档的 99.8%；较 AN4650 的 100 Hz 高 3.8% |
| `dup`（原始六字相邻比较） | **0 / 30,871** | 本窗口未发现相邻六字完全相同帧，未观察到典型 FIFO 空读重复样本特征（不等同于证明全部样本时刻互异） |
| `int1_isr` / `wake` | 595 / `n595 t0` | 2.000 次/s（104 Hz 口径 2.08、100 Hz 口径 2.00，1s 节拍量化） |
| `rounds` / `merged` / `lvl_gt_pre` / `post_err` | 全 0 | 无额外排空、无通知合并、无后水位大于前水位、无后状态读错 |
| `lvl_bmax` / `ovf` / `ovr_rise` / `full` / `err` | 390 字 / 全 0 | 远低于 4095 字 FIFO 容量，无溢出 |

**RCA 边界结论**：当前固件在 297.475 s 精确窗口内以约 103.78 帧/s 发布，
原始六字相邻比较未见重复样本特征；FIFO 速率按 ST 手册口径记为 104 Hz
（AN4650 作 100 Hz 列报，差异原因未在芯片文档中说明）。旧版
`pub=41,361,385` 的成因仍标注为「未完全证明」（已确认 ISR 风暴与额外
状态探测，但缺少旧版批级原始样本证据）。

---

# M8-1.3.2 同窗口计数器核对：ΔISR 与 Δpub 的关系（2027-01-01）

数据源：`.workbuddy/log_m8131_5m.txt` 的同一文件首末两行 `DIAG_RT`
（计数器上电归零，首行 `t_us=963198` 时全部为 0，末行 `t_us=298438156`）。

| 计数器 | 起始 | 结束 | 增量 | 计算 |
|---|---|---|---|---|
| `t_us` | 963,198 | 298,438,156 | 297,474,958 µs = **297.474958 s** | — |
| `int1_isr` | 0 | 595 | **595** | 2.0002 次/s |
| `wake_n` / `wake_t` | 0 / 0 | 595 / 0 | **595** / 0 | 与 ISR 一一对应，无合并 |
| `fifo_frames_read` | 0 | 30,872 | **30,872** | 103.7802 帧/s |
| `pub` | 0 | 30,872 | **30,872** | 与 `frames` 同源（非独立验证） |
| `st_ok` / `lvl_ok` | 0 / 0 | 1,190 / 1,190 | **1,190** = 2×595 | 每次唤醒恰好 1 次排空前 + 1 次排空后状态读 |
| `rounds` / `empty` | 0 | 0 | 0 | 每次唤醒恰好 1 轮排空，无额外轮 |

**关系式核对**：

- Δpub / ΔISR = 30,872 / 595 = **51.886 帧/ISR**，不是 50；多出 30,872 − 29,750 = **1,122 帧**。
- `st_ok=1190=2×595` 且 `rounds=empty=0` ⇒ 每次唤醒只有一轮、一轮恰好读走排空后的全部完整帧。
- 机制解释：FTH 水印是**电平阈值**（300 字 = 50 帧）。INT1 在水位 ≥ 300 字时触发并通知任务；
  任务（优先级 2，低于主循环优先级 3，且主循环单拍工作 `work_max_plain` 可达数十毫秒）
  从通知到真正读取状态之间存在唤醒/调度延迟，期间 FIFO 继续以约 104 帧/s 灌数，
  因此排空时读到的 `level_before` 平均约 51.9 帧（≈311 字），一轮把当时全部完整帧读走。
  1,122 帧 ÷ 595 次 ≈ 1.886 帧/次，折合约 **18.17 ms 等效水印响应滞后**——由水印以上的
  额外帧数和实测帧率推算，**并非** ISR 到任务读取状态的直接时间戳测量（其中还可能含
  中断响应、任务调度及其他延迟）。
- `lvl_bmax=390` 字（65 帧）与偶发最大约 +15 帧的前置延迟一致（≤约 144 ms）。
- 稳态吞吐守恒：Δframes=Δpub=30,872，`ovf=0`、`empty=0` ⇒ **FIFO 采集链路未观察到
  溢出丢帧**；消费者（主循环约 20Hz、`imu_source_get_latest()` 取最新样本、64 帧环形
  缓冲允许旧帧被覆盖）按设计不保证逐帧消费全部发布数据，故「无丢帧」仅限采集阶段。
  51.9 帧/ISR 是电平水印 + 调度延迟的预期行为，不是重复计数或采集丢帧。
- 也因此 595 次/297.5 s 的 2.000 次/s 并不与 103.78 帧/s 矛盾：每次 ISR 实际清空的是
  ≥50 帧（均值 51.9 帧），不是固定 50 帧。104 Hz 与 100 Hz 文档口径的差异（3.8%）与
  该 3.8% 的每中断多帧比例（51.9/50）在数值上接近但机制不同，前者是芯片时钟/标称口径问题，
  后者是软件调度延迟水池效应，两者不能相互印证或抵消。

---

## M8-1.3.2 封存（2027-01-01）

**状态：正式封存，冻结改动。** 依据末轮审计结论（M8-1.3 中断风暴修复、M8-1.3.1
失败保护与双快照、M8-1.3.2 ODR 文档处理、dup 新鲜度统计、同窗口计数器核对均认可）。

- 代码基线：`e68f5fa`（`imu_source.c` / `imu_source.h` / `diag.c` / `lsm6ds3_reg.h`）；
  证据分析文档基线：`a34ab78`；正式封存记录：`34edc87`；封存后措辞微调：本次文档提交。
- 主固件：ELF SHA256 `3b2f0359802ce2ced43b809d9fe9e7b752e79c9d94156ac886a0b585d2aa8fd4`
  （M8-1.3.2 版，已烧录）。
- 验收证据：5 分钟稳态 `.workbuddy/log_m8131_5m.txt`（297.474958 s 精确窗口：
  Δpub=Δframes=30,872 → 103.7802 帧/s；ΔISR=Δwake=595；dup=0/30,871；
  `ovf/err/post_err/merged/rounds/lvl_gt_pre=0`；`lvl_bmax=390` 字）；
  60 s 复核 `.workbuddy/log_m8132.txt`（新 DIAG 标签 `lvl_gt_pre`，指标全绿）。
- 已闭环：INT1 中断风暴（~20k/s → ~2/s）、排空后状态读失败沿用旧水位、
  双快照 OVR/FULL 口径、ODR 100/104Hz 双文档口径并列标注、同窗口 51.886 帧/ISR
  的**量化解释**（电平水印 + 平均 ~18.2 ms 等效水印响应滞后，非直接时间戳测量；
  FIFO 采集链路未观察到溢出丢帧，消费者按设计取最新样本，不保证逐帧消费全部发布数据）。
- 明确不在封存范围（保持「未完全证明」，不阻塞封存）：旧版 `pub=41,361,385` 的
  完整因果链；FIFO 实芯片 100 vs 104Hz 的 ST 文档矛盾（已并列记录，不再据此推导结论）。
- 后续如需改动 `imu_source` 排空/状态观测逻辑，视作新里程碑，不得以本轮封存为由跳过回归。

---

# M8-1.4 数据新鲜度与异常降级（2027-01-01）

审计新发现（P1 新鲜度 + 3 项 P2 + P3 注释）经代码核实全部属实，作为新里程碑实施
（不重开已封存的 M8-1.3.2 排空逻辑，不触碰 M7.1.6.2 计时框架）。

## P1：FIFO 停止发布后旧样本仍被当新样本

原主循环 `imu_source_get_latest(&smp, NULL)` 的 `ESP_OK` 只表示环形缓冲曾有数据；
FIFO 停发后 `s_write_seq` 不为 0，旧帧被无限复用并继续 `imu_frame_cnt++`、
`heartbeat_feed(HB_SENSOR_ATTITUDE)`，L3 假活告警永远不会触发。

**关键设计约束（实证）**：FIFO 按 50 帧水印**突发发布**（~2 次/s，每批 ~50 帧），
主循环 50 ms 取一次；`fresh` 只在新发布后的第一拍为真、两次突发之间为假。因此
若直接照搬「`get_latest(...) == ESP_OK && fresh` 才处理」，姿态更新会从 20 Hz 掉到 ~2 Hz。

**实现（`main/sensor_app.c`）**：

- 新增 `IMU_SAMPLE_STALE_US = 1500 ms`（覆盖 1 个水印周期 ~500ms + 1s INT1 超时兜底 + 抖动）：
  仅当 `now - smp.timestamp_us ≤ 1500ms` 才把最新样本当当前帧使用（零阶保持不变）；
  超过阈值记录一次 E 级「IMU FIFO 样本超龄…暂停姿态更新」并不再计入 `imu_frame_cnt`，
  恢复时记录 W 级「IMU FIFO 样本恢复更新」。
- `HB_SENSOR_ATTITUDE` 在 FIFO 路径下**只在 `fresh==true`（有新发布）时喂**；
  直读/启动期（`s_imu_fifo_ready==false`）仍每拍喂。FIFO 停发后由 `heartbeat_report`
  按既有 2 s 预算报假活（实测告警延迟 2.0~3.0 s，含 1 Hz 汇报周期）。
- `s_imu_fifo_ready==true` 后，超龄不再落入直读 SPI 兜底（新增条件 `&& !s_imu_fifo_ready`），
  防止直读成功掩盖 FIFO 采集停滞；启动阶段/初始化失败时的直读回退保持不变。
- 注：`smp.timestamp_us` 是软件发布时刻，非硬件采样时间戳；仅用于「多久没有新发布」。

## P2 其余三项 + P3

1. **`imu_sample_t.seq` 未赋值**：`ring_publish()` 现在把发布序号写入样本
   （首帧 1、后续严格 +1，与 `s_published`/`s_write_seq` 一致），并内置自检计数
   `seq_errors`（任何不连续计入），经 DIAG_RT `seq_err=` 输出。
2. **FIFO 开启后任务创建失败未回滚**：`imu_source_init()` 任务创建失败分支现回滚硬件：
   持总线锁清 `INT1_CTRL.FTH` 路由 → `lsm6ds3_fifo_disable()` 切 BYPASS →
   `s_fifo_ok=false`、`s_running=false`；取锁失败记录 ERROR 并返回 `ESP_ERR_NO_MEM`。
3. **FIFO 任务栈水位监控**：`imu_source_status_t` 新增 `task_stack_hwm_bytes`
   （`uxTaskGetStackHighWaterMark(s_task) * sizeof(StackType_t)`），经 DIAG_RT
   `imu_hwm=` 输出（字节，历史最低剩余），不新增任务。
4. **过期注释**：`imu_source_task()` 函数头「优先级 4 高于主循环」更正为当前实际
   「优先级 2 低于主循环 3，靠硬件 FIFO 容量与通知吸收短时延迟」，并标注历史背景。

## 板测验收（ELF `2da381f520176925b536adf092567be79bc1698322f25040209ec4911abd4255`）

- **正常运行 60 s**（`.workbuddy/log_m814_norm.txt`）：IMU 20 Hz 持续；
  `dup=0/5704`、`ovf=0 err=0`、`seq_err=0`、`imu_hwm=1672 B`（4096 B 栈余量 40.8%）；
  心跳 `hb_sensor_attitude` 稳定 ~2 次/s（fresh 喂狗节拍），无假活告警。
- **FIFO 停发注入**（临时在采样任务 12~18 s 处 `vTaskDelay` 模拟停摆，验证后已删除补丁并
  重新编译烧录正式 ELF；日志 `.workbuddy/log_m814_stall2.txt`）：
  - `E (16201) MAIN: IMU FIFO 样本超龄（age=1510 ms > 1500 ms）：暂停姿态更新`；
  - 1 Hz 采样率从 20 Hz 依次掉到 12→0 Hz（不再计旧帧）；
  - `E (17651) HEARTBEAT: 【假活告警】hb_sensor_attitude 已停滞 2953 ms（阈值 2000 ms）`；
  - 恢复发布后 `W IMU FIFO 样本恢复更新（age=37 ms）`、`HEARTBEAT 已恢复`、
    健康位恢复 0x00、IMU 回到 20 Hz；全程无 panic/无重启。
- **最终正式固件 40 s 复核**（`.workbuddy/log_m814_final.txt`，ELF 同 `2da381f5…`）：
  `frames=3822`、`dup=0/3821`、`seq_err=0`、`imu_hwm=1668 B`、`ovf=0 err=0`、IMU 20 Hz。
- 旁注：注入版测试第一次 capture 出现一次传感器异常启动（`int1_isr=0`、仅 1 s 超时兜底
  唤醒、数据恒定 `dup=163/163`，持续 ~1 s 发布一次），再次冷启动即恢复正常，与本次
  改动无关（属既有硬件状态偶发，未改变本轮判定）；该次数据亦被本门控记录留档。

## 遗留

- 阈值 1500 ms 为工程取值（覆盖 1s 超时兜底路径）；如需更快检出可另立专项评估。
- 旧版 `pub=41,361,385` 维持「未完全证明」；M8-1.3.2 / M7.1.6.2 封存基线不变
  （本轮新增改动为 M8-1.4，属新里程碑）。

---

# M8-1.4.1 环形缓冲发布序号一致性修正（2027-01-01）

复审指出两处属实的问题并修复（不涉及排空/统计逻辑，不改 M8-1.3.2、M7.1.6.2 封存项）：

## 1. 读者按已提交序号选槽位（同核抢占窗口）

旧 `imu_source_get_latest()` 读 `s_write_seq` 快照后，用写者私有的 `s_write_idx`
求最新槽位。写者 `ring_publish()` 的顺序是「写槽位 → 更新 s_write_idx → s_published++
→ release store s_write_seq」；同核下高优先级的主循环（prio 3）若在写者写完槽位/
更新 s_write_idx 之后、提交 s_write_seq 之前抢占，读者会用新 s_write_idx 读到**尚未提交**
的样本，而 seq 快照仍是旧值、`seq_after == seq_before` 不会重试 —— 与「s_write_seq 是唯一
发布同步标记」的设计注释不符（样本体已写完，故非典型撕裂，但属提前观测未提交数据）。

**修复**：读者只以快照序号选槽位：

```
idx = (seq_snapshot - 1) % IMU_SOURCE_RING_FRAMES
tmp = s_ring[idx];
seq_after = load_acquire(s_write_seq);
if (seq_after != seq_snapshot || tmp.seq != seq_snapshot) → 重试/计数
```

最多重试 4 次（`ESP_ERR_INVALID_STATE` 交由调用方本拍跳过）；读侧一致性失败/重试计入
`seq_errors`（经 `imu_source_status_t.seq_errors` 与 DIAG_RT `seq_err=` 输出）。

## 2. 删除写者侧恒等自检

原 `if (next_seq != s_seq_last_assigned + 1)` 与 `next_seq = s_published + 1`
同源，比较恒真，不具备独立性；已删除。`ring_publish` 只保留 `s->seq = ++序号`
赋值；独立一致性由上述读侧 `out.seq == seq_snapshot` 校验承担。

## 3. 板测

- 主固件 ELF SHA256 `62a3d5807813f11e347398045ed4aeab4df4527917f8f7e1d93f29f3788f9fdf`（已烧录）。
- 40 s 冷启动回归（`.workbuddy/log_m8141.txt`）：IMU 20Hz 稳定；`frames=3719`、
  `dup=0/3718`、`seq_err=0`、`imu_hwm=1676 B`、`ovf=0 err=0`、无超龄/假活告警。

## 4. 验证边界（保持）

- `fresh=true` 仅表示软件发布序号发生变化，不等于传感器物理采样值必然更新；
  `dup>0`（相邻原始六字相同）不作为心跳禁止条件（静止量化也可能重复）。
- 停发故障路径在 M8-1.4 已用注入验证；「任务仍在发布但硬件数据重复」持续故障未做专项验证。
- Blood 总览 `docs/blood-port-verification.md` 已加注 2027-01-01 当前正式固件基线说明
  （Blood 仍未接入正式固件）。

---

## M8-1.4.1 封存（2027-01-01）

**状态：正式封存，冻结改动**（复审结论：通过；读侧槽位定位、双重校验、边界语义认可）。

- 代码基线：`b59ee8b`（`imu_source.c/.h` 读侧一致性修复）；本轮仅同步 P3 注释与文档，
  未改逻辑（`imu_source.h` 并发模型说明更新为 seq 选槽位 + 双重校验 + 4 次重试；
  `imu_source.c` 统计注释区分写者/读者；`get_latest` 文档补 uint32 回绕长期边界说明）。
- 主固件：ELF SHA256 `014523f9a6c0ae4260aa4e45ab8e8eb17796abf30e2220a94755df096d788945`
  （注释同步版，已烧录；逻辑与 `62a3d580…` 相同）。
- 确定性窗口注入验证（临时补丁已删除并重编，日志 `.workbuddy/log_m8141_inj.txt`）：
  写者在第 100 帧写完槽位/更新索引/递增计数、`s_write_seq` 尚为 99 时延时 100 ms，
  主循环多次调用 `imu_source_get_latest()` 均得到 `seq_snapshot=99 tmp.seq=99`
  （旧已提交样本，未读到未提交的第 100 帧）；写者恢复提交后首次读到
  `seq_snapshot=100 tmp.seq=100`。直接验证 M8-1.4.1 修复的抢占窗口。
- 正式固件 20 s 复核（`.workbuddy/log_m8141_final.txt`）：`frames=1734`、
  `dup=0/1733`、`seq_err=0`、`imu_hwm=1904 B`、`ovf=0 err=0`、IMU 20Hz。
- 长期边界（记录不修）：uint32 序号约 478 天 @104 帧/s 回绕，回绕到 0 的该拍被当作
  「尚无数据」跳过，下一次发布恢复；64 槽位整除 2^32，槽位映射不错位。
- 后续如需修改 `imu_source` 发布/读取逻辑或新增 Blood 集成，视作新里程碑，
  须重跑发布窗口注入与常规板测。（历史表述：封存时 Blood 仍维持独立组件验证；
  当前正式固件已默认接入 Blood 影子旁路，见 `docs/blood-shadow-bypass.md`。）

---

## M8-1.4.1 后续设计红线与语义说明（2027-01-02 审计补充；FIFO 逻辑保持冻结）

1. 🔴 **无锁环形缓冲的单核约束（长期红线）**：`imu_source_task`（生产者，core1 / prio 2）
   与 `sensor_display_task`（`imu_source_get_latest()` 唯一消费者，core1 / prio 3）
   **必须同核固定在 APP_CPU（core1）**。该协议依赖「高优先级读者可抢占低优先级写者、
   但两者不在不同 CPU 上并发访问同一槽位」；高优先级读者通过 `s_write_seq` 已提交序号
   快照 + 双重校验避免读到撕裂帧。将来若确需跨核，必须重新设计槽位访问协议
   （原子/双缓冲/自旋锁），**不能直接沿用当前普通结构体复制方案**。
2. **时间戳语义**：`imu_sample_t.timestamp_us` 是 `ring_publish()` 时的**软件发布时刻**
   （`esp_timer_get_time()`），**不是 LSM6DS3 硬件采样时刻**；`sensor_app.c` 的
   `IMU_SAMPLE_STALE_US=1500 ms` 与 `seq` 新鲜度判据均以软件发布为基准，仅用于判断
   「多久没有新发布」，不得据此推算传感器物理采样抖动或 ODR 精度。硬件 FIFO ODR
   存在 ST 数据手册 Rev8（104 Hz）与 AN4650（100 Hz）文档口径差异，已在 §M8-1.3 并列记录。
3. **uint32 序号回绕自动模型校验**：`tools/test_imu_seq_wrap.py --selftest`
   （已纳入 6 项提交前离线自检与 CI `tool-selftest`）以模型方式检验
   `idx = (seq_snapshot - 1) % 64` 与 `out->seq == seq_snapshot` 双重校验在
   `2^32` 回绕邻域的行为；边界结论仍按封存记录：回绕到 0 的该拍被当作「尚无数据」
   跳过一次，下一拍恢复，64 槽位整除 `2^32` 不错位。该脚本校验的是发布/选取算法模型，
   不替代实板 C 代码回归。
