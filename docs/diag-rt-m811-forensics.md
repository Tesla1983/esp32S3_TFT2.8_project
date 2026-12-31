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
