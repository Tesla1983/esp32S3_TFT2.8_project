# errlog 批量注入短测（「积累 → 上报 → 排空」压力路径）

> **状态：✅ 已执行完毕并通过（2026-09-25 09:35–09:52），随后已还原。**
> 实测结论见 `docs/robustness-assessment.md` §七·七 第三项。下方推演表中
> **「串口回吐行数」一项已被实测订正**（原推演 ≈500 偏低，实测 **1486**）—— 见 §四末尾「实测订正」。
> 前置条件见 §五第 0 步 —— **少一条都不能开**。
> 关联代码：`main/errlog.c`（环）/ `main/mqtt_report.c`（上报）/ `tools/soak_check.py`（判据）
> 定位：**一次性的专门短测**，跑完必须还原。绝不在长跑 / 回归基线上打开注入开关。

---

## 一、为什么必须做（这条路径长跑验证不到）

`errlog` 的全部价值在**写入路径**上，而正常运行时**一条错误都不会发生**：

| 证据 | 数值 |
|---|---|
| 72 h 长测（P0-3） | E 级 **0** 条 |
| 本次 8 h 长跑前 48 分钟 | 环 `写=0`，`head=0/16384`，`待上报=0`，`被覆盖=0` |
| 串口侧唯一那条 E | `E (2490000) mqtt_client: No PING_RESP, disconnected` —— 第三方组件的，**没进环**（未埋点） |

⇒ 空环只能证明「环是空的」，**证明不了「环满了会怎样」**。而下面这些分支
**只在环满（`overwritten > 0`）时才被激活**：

1. `errlog_ack()` 的「只前进」判据 (`pos > s_ack && pos <= head`) 撞上**已被覆盖**的游标；
2. `el_clamp_cursor()` 把游标校正到窗口起点并 `s_overwritten++` 记账（`errlog.c:182`）；
3. `errlog_peek()` 在残段上逐字节前扫（环轮回必然留残段）；
4. MQTT 侧 `pending` 在"进得比出得快"时的单调性，以及**停止注入后能否走空**。

⚠️ **这条测试的定位不是"容量够不够"**。`errlog.h` 已明确：容量按实测错误率有数量级余量，
**不要靠加大容量来提升留存**（错误率高到能冲掉 109 条时，该修的是故障本身）。
本测试要回答的是：**超容量时系统会怎样** —— 是否记账、是否不崩、停止注入后能否**自愈排空**。

---

## 二、注入点为什么选在 `mqtt_report.c`（而不是 errlog.c / 新任务）

| 方案 | 结论 |
|---|---|
| `errlog.c` 内部起定时注入 | ❌ 违反红线「**不新增常驻任务**」（`errlog.h` 顶部） |
| 新建一个注入任务 | ❌ 同上；且多一个任务就多一份栈/优先级要审 |
| 挂在 `usb` 任务（那里有 `errlog_pump()`） | ⚠️ 可行，但注入速率与上报速率不在同一处，比值不可控 |
| **挂在 `mqtt_report_task` 的 1 s 节拍里** | ✅ **选它** |

选它的三条理由：
1. **不新增任务** ⇒ 不触碰 `errlog.h` 红线；
2. 上报能力 = **1 条/拍**（`MQTT_TICK_MS=1000` + 一次只允许一条在飞）⇒ 把注入放同一拍，
   **「注入速率 ÷ 上报速率」就是可控可算的净积压速率**；
3. 关掉后代码整体消失（`#if`）⇒ 与未注入版**源码逐字节等价**（§七有证明方法）。

---

## 三、精确补丁（3 处，全在 `main/mqtt_report.c`）

### 补丁 A — 宏块（插在 `#define MQTT_TICK_MS 1000` 之后）

**锚点（old）**
```c
/** 上报任务节拍（ms）。 */
#define MQTT_TICK_MS 1000
```

**替换为（new）**
```c
/** 上报任务节拍（ms）。 */
#define MQTT_TICK_MS 1000

/* ══════════════════════════════════════════════════════════════════════════
   批量注入自检（**默认 0**；方案与判据见 docs/errlog-burst-drill.md）
   ══════════════════════════════════════════════════════════════════════════ */

/** 🔴 注入自检开关（默认 0）。与 `errlog.h` 的 `APP_ERRLOG_SELFTEST`、
 *  `lcd.h` 的 `APP_LCD_FAIL_DRILL` 同款约定：只允许临时打开做一次专门短测。
 *
 *  **为什么需要它**：正常运行时一条错误都不产生（72 h 实测 E 级 0 条；8 h
 *  长跑环 `写=0`）⇒ 16 KB 错误环**永远是空的**。空环只能证明"环是空的"，
 *  证明不了"环满了会怎样" —— 而环满（`overwritten > 0`）恰恰是本模块最需要
 *  验证的边界：`errlog_ack()` 的「只前进」撞上被覆盖游标、`el_clamp_cursor()`
 *  的丢失记账、MQTT 侧 `pending` 的单调性，这些分支**只在环满时被激活**。
 *
 *  ⚠️ 与 `APP_ERRLOG_SELFTEST` 的分工（**不要混用**）：
 *    · `APP_ERRLOG_SELFTEST`（errlog.h）= 开机写 **1 条** ⇒ 验证"写入 → 入环 →
 *      `errlog_pump()` 回吐"这条链路是**通的**（一个点）。
 *    · 本开关 = 持续批量注入 ⇒ 验证"积累到环满 → 逐条上报 → 排空"（一整条线）。
 *
 *  **代价（务必清楚）**：注入记录会占满错误环并覆盖真实错误 ⇒ **只允许在
 *  专门的短测里打开**，绝不在长跑 / 回归基线上开。 */
#define APP_ERRLOG_BURST_DRILL 0

#if APP_ERRLOG_BURST_DRILL
/** 每拍注入条数。**必须 > 1**：等于 1 时与上报速率相同 ⇒ 环里恒不积压，
 *  永远压不到覆盖路径。取 5 ⇒ 净积压 4 条/拍。 */
#define DRILL_PER_TICK 5u
/** 注入持续拍数（= 秒，因节拍为 1 s）。300 × 5 = 1500 条，远超环容量
 *  （16 KB ÷ ≈73 B/条 ≈ 224 条）⇒ 必然进入持续覆盖。之后**自动停止注入**，
 *  让后续拍数专门观察排空。 */
#define DRILL_TICKS 300u
#endif
```

### 补丁 B — 文件级变量（插在 `s_topic_status` 声明之后）

**锚点（old）**
```c
static char s_topic_errlog[MQTT_TOPIC_MAX];
static char s_topic_status[MQTT_TOPIC_MAX];
```

**替换为（new）**
```c
static char s_topic_errlog[MQTT_TOPIC_MAX];
static char s_topic_status[MQTT_TOPIC_MAX];

#if APP_ERRLOG_BURST_DRILL
/** 注入自检已走过的拍数（仅注入版存在；达到 DRILL_TICKS 即停止注入）。 */
static uint32_t s_drill_tick = 0;
#endif
```

### 补丁 C — 循环内注入（插在主循环尾部 `vTaskDelay` 之前）

**锚点（old）**
```c
      } else if (errlog_peek(&s_rec)) {
        const size_t n = build_errlog_json(&s_rec);
        if (n > 0) {
          (void)publish_and_track(s_topic_errlog, n, false, s_rec.pos, now_ms);
        }
        /* n == 0：正文放不进 JSON 缓冲（理论上不会，正文上限 320）。
           不 ack ⇒ 下一拍重试；若持续失败，`failed` 计数会暴露。 */
      }
    }

    vTaskDelay(pdMS_TO_TICKS(MQTT_TICK_MS));
```

**替换为（new）**
```c
      } else if (errlog_peek(&s_rec)) {
        const size_t n = build_errlog_json(&s_rec);
        if (n > 0) {
          (void)publish_and_track(s_topic_errlog, n, false, s_rec.pos, now_ms);
        }
        /* n == 0：正文放不进 JSON 缓冲（理论上不会，正文上限 320）。
           不 ack ⇒ 下一拍重试；若持续失败，`failed` 计数会暴露。 */
      }
    }

#if APP_ERRLOG_BURST_DRILL
    /* 批量注入：前 DRILL_TICKS 拍每拍写入 DRILL_PER_TICK 条 E 级记录，达到
       拍数即**停止**，让后面的拍专门观察排空（`待上报` 归零、`已上报` 继续
       增长）—— 「积累」与「排空」必须在时间上分开，否则无法从计数趋势区分
       "排不动"与"还在进"。正文刻意带 `DRILL` 标记：① 事后对账时可剔除；
       ② 串口侧可用 soak_check 的 `--exclude-mark DRILL` 把它从 E/W 判据里
       排除，使"真实 E/W"仍可独立判读。 */
    if (s_drill_tick < DRILL_TICKS) {
      if ((s_drill_tick % 60u) == 0u) {
        ESP_LOGW(TAG, "[注入自检] 第 %u/%u 拍（每拍 %u 条；上报能力 1 条/拍）",
                 (unsigned)s_drill_tick, (unsigned)DRILL_TICKS,
                 (unsigned)DRILL_PER_TICK);
      }
      for (uint32_t i = 0; i < DRILL_PER_TICK; ++i) {
        (void)errlog_add('E', "DRILL", "注入自检 t=%u/%u i=%u（刻意注入，非故障）",
                         (unsigned)s_drill_tick, (unsigned)DRILL_TICKS, (unsigned)i);
      }
      s_drill_tick++;
    }
#endif

    vTaskDelay(pdMS_TO_TICKS(MQTT_TICK_MS));
```

打开注入 = 把补丁 A 里的 `#define APP_ERRLOG_BURST_DRILL 0` 改成 `1`（**唯一一处**）。

---

## 四、数值推演（为什么是 5 条/拍 × 300 拍）

**单条注入记录长度**（`EL_REC_HEAD(10) + "DRILL: 注入自检 t=300/300 i=4（刻意注入，非故障）"`）：

| 片段 | 字节 |
|---|---|
| `DRILL: ` | 7 |
| `注入自检 `（4 汉字 + 空格） | 13 |
| `t=300/300 ` | 10 |
| `i=4` | 3 |
| `（刻意注入，非故障）`（10 全角字符 × 3） | 30 |
| 记录头 | 10 |
| **合计** | **≈ 73 B/条** |

**环容量**：`ERRLOG_CAPACITY = 16384 B ÷ 73 B ≈ **224 条**`

**净积压速率**：注入 5 条/拍 − 上报 1 条/拍 = **4 条/秒**
⇒ 环从空到满约 **56 秒**，之后进入**持续覆盖**。

**时间轴**

| 阶段 | 时长 | 发生什么 |
|---|---|---|
| 充满 | 0–56 s | 环由空到满；这期间上报的是最早写入的记录（顺序正常） |
| 持续覆盖 | 56–300 s | `head` 每拍 +5 条、`ack` 每拍 +1 条 ⇒ 游标落后于窗口起点 ⇒ **每拍 `el_clamp_cursor` 记一次覆盖** |
| 注入停止 | 300 s | `s_drill_tick` 达 300 ⇒ 不再写环 |
| **排空** | 300–524 s | `ack` 继续以 1 条/秒推进 ⇒ 约 224 秒把环走空 ⇒ `待上报` **归零** |

**总需时 ≈ 9 分钟** ⇒ 采集 **900 秒（15 分钟）**，落在 10–30 分钟区间内且留余量。

**预期读数（量级，不是精确值）**

| 指标 | 预期 | 说明 |
|---|---|---|
| `write`（`写`）峰值 | ≈ **1500** | = 300 × 5 |
| `被覆盖` | **> 0**（数百级） | 这是**事件次数**（每次游标被校正记一次），不是被覆盖的条数 ⇒ 不要拿它减 `写` |
| `待上报` 峰值 | **> 0** | 环满时 ≈ 224 |
| `待上报` **末值** | **== 0** | **排空判据**（`--expect-drain`） |
| `已上报` 末值 | ≈ **500 上下** | 注入期 ~300 + 排空期 ~224 |
| 串口回吐的 `[errlog]` 行（含 `DRILL`） | ⚠️ **原推演 ≈500 已被实测证伪 → 实测 1486** | 见下方「实测订正」 |
| `丢` | 0 | 注入在单任务内串行调用，锁不竞争 |

**实测订正（2026-09-25 首跑，务必按此判读，勿按上表旧值）**

| 指标 | 原推演 | **实测** | 机理 |
|---|---|---|---|
| 串口回吐注入行 | ≈ 500 | **1486** | `errlog_pump()` 的 **dump 游标跑在 usb 任务的 10 ms 周期**，远快于 MQTT 的 1 条/秒 ⇒ 它在记录被覆盖前几乎读走了全部（1486/1500）。**这正是"两游标相互独立"设计想要的效果**，不是丢数据 |
| `被覆盖` | 数百级 | **490** | 符合推演量级 |
| `待上报` 峰 | ≈ 224 | **224** | 与环容量推演**精确吻合** |
| 内部堆历史最低 | 不变 | 下探 **1480 B**（65415→63935）后**恒定 830 s** | 一次性（启动后 72.5 s 内 MQTT 首次高频 publish 的分配），**非泄漏** |

🔴 **判读纪律（最容易误读的一处，已按实测改写）**：`写 = 1500`、串口回吐 **1486**、
`已上报` **517**、服务器收到 **524** —— 这四个数**两两不同都是正常的**，因为它们是**三条独立通道**：

- 串口通道 = `errlog_pump()` 的 **dump 游标**（10 ms 周期）⇒ 几乎追上写入速度（1486）；
- MQTT 通道 = **ack 游标**（1 条/秒）⇒ 只来得及走 517 条；
- 服务器 = 网络侧收到的条数（524，比 ack 多 7 条：末尾几条 broker 已收到而 PUBACK 未及计入）。

🔴 **判读纪律（最容易误读的一处）**：`写 ≈ 1500` 但串口/服务器只看到 ≈ 500 条 ——
**这不是丢数据，是环的容量契约在起作用**：被覆盖的那约 1000 条，`dump` 游标与 `ack`
游标都会被 `el_clamp_cursor()` 校正到窗口起点，**它们取不回来了**，而 `被覆盖` 计数
正是这次丢失的**显式记账**（不静默）。要验证的恰恰是"能不能记账 + 能不能排空"。

---

## 五、执行步骤（机械照做）

### 步骤 0 — 前置门禁（**不满足即不得执行**）

```bash
bash ~/.workbuddy/hooks/comtool-soak-switch.sh status
```

- **输出显示门闩存在** ⇒ 长跑尚未收尾或用户未关 ⇒ **立即停止**：只交付日志分析结论，
  明确写出"因长测门闩未关闭，注入短测未执行"。**不得尝试绕过**（该文件按设计
  只允许用户本人在 agent 之外操作，hook 会拒绝 agent 的写/删）。
- **输出显示门闩不存在** ⇒ COM3 可用 ⇒ 继续。同时确认长跑采集进程已退出：
  `log_soak8h.txt` 的 mtime 不再增长、文件末尾有 `=== [capture] DONE at …`。

### 步骤 1 — 备份长跑冻结版（**先做，1.7 MB**）

```bash
mkdir -p .workbuddy/keep_710b9bb5a
cp build/esp32S3_TFT2.8_project.bin  .workbuddy/keep_710b9bb5a/
cp build/bootloader/bootloader.bin   .workbuddy/keep_710b9bb5a/
cp build/partition_table/partition-table.bin .workbuddy/keep_710b9bb5a/
cp build/flasher_args.json           .workbuddy/keep_710b9bb5a/
```

依据：`build/esp32S3_TFT2.8_project.bin` 实测 **1 729 392 B**（= `0x1a6380`），
与长跑日志里的 `ELF file SHA256: 710b9bb5a…` 同源 ⇒ 这份就是长跑冻结版。
留着它，§七给了"万一要恢复完全相同身份"的后路。

### 步骤 2 — 打补丁并打开开关

按 §三 应用补丁 A / B / C，并把 `APP_ERRLOG_BURST_DRILL` 置 **1**。
改完自检：`git diff --stat main/` 应恰好 1 个文件、三段改动。

### 步骤 3 — 编译（必须删 `sdkconfig`？**本批不需要**）

本次**没有动 `sdkconfig.defaults`**（注入开关是 C 宏，不是 Kconfig）⇒
**不要删 `sdkconfig`**，直接构建即可：

```bash
python .workbuddy/run_idf.py build
```

构建成功后**记录注入版的 ELF SHA256**（构建输出末尾的 `ELF file SHA256` 行）。

### 步骤 4 — 烧录

```bash
python .workbuddy/run_idf.py -p COM3 app-flash
```

### 步骤 5 — 采集 15 分钟（脚本自带 RTS 复位）

```bash
python .workbuddy/soak_capture.py 900 drill
```

⇒ 落盘 `.workbuddy/log_drill.txt`（若该文件已存在且非空，脚本会拒跑 ⇒ 先改名/删除）。
标签必须用 `drill`（**不要复用 `soak8h`**，否则会覆盖长跑日志）。

### 步骤 6 — 判据

```bash
python tools/soak_check.py --log .workbuddy/log_drill.txt \
    --exclude-mark DRILL --expect-overwritten --expect-drain
```

三个参数各自的必要性（**少一个结论就是错的**）：
- `--exclude-mark DRILL`：把注入行从 E/W 与崩溃判据里剔除，并单独统计注入行数；
- `--expect-overwritten`：环被灌满**正是本次目的** ⇒ 把「被覆盖 == 0」由失败降级为说明。
  不加它，工具会对一次**成功**的压力测试报 ❌（长跑阈值在两处含义相反）；
- `--expect-drain`：要求 `待上报` 末值为 0 —— **这才是"排空"的判据**。

### 步骤 7 — 服务器侧对账（订阅端已就位）

```bash
# 服务器：lhins-h438e5tx
cat /var/lib/mqtt-archive/archive.log | grep -c 'errlog'   # 条数应与设备侧 `已上报` 增量同量级
```

🔴 对账时扣掉两类非本批事件：人工探针 `…/selftest {"probe":"archive-link-check"}`（1 条）
与 retained 基线通告。

### 步骤 8 — 还原（**必做，无论成败**）

1. 把 `APP_ERRLOG_BURST_DRILL` 改回 **0**；
2. **源码等价性证明**：`git diff --stat main/` 必须**为空**（对照 §七）；
3. 重新编译 + 烧录：
   ```bash
   python .workbuddy/run_idf.py build
   python .workbuddy/run_idf.py -p COM3 app-flash
   ```
4. 记录还原后的 ELF SHA256 并**更新基线**（它必然 ≠ `710b9bb5a`，原因见 §七）；
5. 快速回归：采集 60 s，确认无 E 级、`errlog 写=0`（注入应已完全消失）、
   服务器 `…/status` 收到一条新的上线通告。

---

## 六、判据汇总

| # | 判据 | 通过条件 |
|---|---|---|
| 1 | 注入真的发生了 | `写` 峰值 ≥ **1400**（= 300×5 的 93%） |
| 2 | 压到了覆盖边界 | `被覆盖` **> 0** |
| 3 | 环内积压被观测到 | `待上报` 峰值 **> 0** |
| 4 | **排空** | `待上报` **末值 == 0** |
| 5 | 上报量级自洽（**2026-09-25 首跑后订正口径**） | `已上报` 末值 ≈ **服务器 `…/errlog` 条数**（误差 < 10%）。🔴 **不要拿 `已上报` 去比串口回吐行数**：dump 游标（10 ms）比 ack 游标（1 条/秒）快得多 ⇒ 串口天然多得多（实测 517 vs 1486），两者不同是**设计使然**，不是丢数据 |
| 6 | 无阻塞阀突破 | `在飞` 峰值 ≤ 1；`失败` 不增长 |
| 7 | 真实 E/W 未被注入掩盖 | 排除 `DRILL` 后，**项目自身 TAG** 的 E 级 == 0 |
| 8 | 无崩溃 / 无栈溢出 | 10 类崩溃模式全 0；全部已登记任务栈余量 ≥ 512 B |
| 9 | 无泄漏 | 内部堆「历史最低」不下探；PSRAM 最大空闲块不下降 |
| 10 | 服务器侧独立副本 | `…/errlog` 条数与设备侧 `已上报` 增量同量级 |

---

## 七、还原后的固件身份（**必须如实说明的一件事**）

**结论：还原后的 ELF SHA256 会 ≠ `710b9bb5a`。源码是等价的，产物不是逐字节相同的。**

依据（实测，非推测）：
- `sdkconfig:672` 明确 `# CONFIG_APP_REPRODUCIBLE_BUILD is not set` ⇒ 构建**不可复现**；
- `esp_app_desc_t` 内嵌编译时刻（`date`/`time`），两次不同时刻构建的 ELF 必然不同
  ⇒ 其 `app_elf_sha256` 必然不同。这也正是项目纪律"`__DATE__`/`__TIME__` 与
  `App version: <sha>-dirty` 都不可信、固件身份只认 `app_init` 的 ELF SHA256"的由来。

**所以"还原成功"的判据不是 SHA 相等，而是两条：**

```bash
git diff --stat main/          # ① 必须为空 ⇒ 源码与长跑冻结版逐字节等价
git status --short             # ② 工作区干净
```

加上第三条：还原版与注入版**行为差异只应存在于注入开关**（对 `main/` 做逐文件 diff 即可看出）。

**若确实需要"完全相同的身份"**（例如要让某条外部记录继续对得上 `710b9bb5a`）：
用步骤 1 的备份直烧，绕开构建系统：

```bash
# offsets 取自 build/flasher_args.json（实测）：
#   0x0 bootloader.bin / 0x8000 partition-table.bin / 0x10000 app.bin
# flash 参数：dio / 16MB / 80m
python -m esptool --chip esp32s3 -p COM3 -b 460800 --before default_reset --after hard_reset \
  write_flash --flash_mode dio --flash_size 16MB --flash_freq 80m \
  0x0     .workbuddy/keep_710b9bb5a/bootloader.bin \
  0x8000  .workbuddy/keep_710b9bb5a/partition-table.bin \
  0x10000 .workbuddy/keep_710b9bb5a/esp32S3_TFT2.8_project.bin
```

⚠️ 这是**绕过统一构建入口**的例外路径，仅在确有需要时使用；写错 offset 的后果是设备
无法启动（但可重新 `run_idf.py -p COM3 flash` 救回）。**默认走 §五步骤 8 的重编重烧。**

---

## 八、已知取舍与边界（不做的与做不到的）

- ~~**不验证"断电/断网后的批量补发"**~~ ✅ **已由 §九 的变体演练覆盖（2026-09-25）**：
  原说明正确 —— 本测试（§一~§八）是设备**在线**时的"积累→上报→排空"，不含断链。
  「**环内有积压 × 链路断开 → 重连补发 → 排空**」已作为**变体**单独执行，方法/时序/判据/结果见 **§九**。
- **不覆盖 `esp-mqtt` 客户端任务的栈**：该任务无公开句柄 API ⇒ 登记不进 diag
  （`mqtt_report.c` 里已注明覆盖边界）。本测试会让它高频跑 publish，若它栈不足，
  表现会在 `mqtt_client` 组件的日志里，**不在** soak_check 的栈判据里。
  ⚠️ 特别地，§九 新增的断连埋点**就是在该任务上下文里调用 `errlog_add()`** ——
  它的栈安全由 §九 的判据 8 间接覆盖（无崩溃），但**仍不在** diag 的栈水位判据里。
- **注入期间的真实错误会被覆盖掉**：这是刻意的（要压容量边界）。所以注入短测
  **绝不能**与长跑/回归基线合并，也**不能**在测试期间判断"真实错误率"。
- **`被覆盖` 不是条数**：它是"游标被校正"的**事件**计数（`errlog.c` 的 `el_clamp_cursor()`
  与 `errlog_ack()` 两处各自增）⇒ 不要用 `写 − 已上报 = 被覆盖` 去对账（本次实测：
  写 1501 − 已上报 364 = 1137，而 `被覆盖` 只有 183）。
- ~~**完成后顺手可做的一项改进（不在本批）**~~ ✅ **已完成并实测（2026-09-25）**：
  `MQTT_EVENT_DISCONNECTED` 分支原先只打 `ESP_LOGW`、**没有 `errlog_add`** ⇒ 断连在错误档案里零留痕
  （8 h 长跑实测：串口有 `W MQTT: 与 broker 断开`，而环 `写=0`）⇒ **「环里没有错误」≠「没有错误」**。
  现已补上，并且**必须带边沿过滤**（否则每 5 s 一条、4 h 约 2880 条会淹掉 16 KB 环）——
  源码依据、过滤判据与实测证据（22 次事件 → 1 条环记录）见 **§九 的判据 7**。

---

## 九、变体演练：叠加「链路断开」（2026-09-25 已执行并通过）

### 9.1 目标与前置

补齐「至少一次投递」最后一块：**环内有积压 × 链路断开 → 重连补发 → 排空**。
§一~§八 的本体演练里链路**全程正常**（只验了"链路正常时的积压→排空"）；
8 h 长跑则验的是"**环为空**时的断连自愈"。**两者的交集从未成立过**，本变体补的正是它。

前置与本体相同（见 §五步骤 0），**另加一条**：服务器侧需能对该设备源 IP 的 1883 端口做拦截（见 9.2）。

### 9.2 断连怎么制造 —— 推荐用 `nftables` 按源 IP 封端口

**先排除两种常见做法**：
- ❌ **拔网线 / 关 AP**：设备侧不可控，且同时打断 WiFi 与 MQTT，混入不必要变量。
- ❌ **`systemctl stop mosquitto`**：会连带断开 archive 订阅端，且 retained 语义受 broker 持久化配置影响 ——
  引入的额外变量比要验证的还多。

**推荐做法（本次实测）**：服务器侧新建**独立** `nftables` table，只拦"该设备源 IP → 1883"：

```bash
# 0) 取设备源 IP（现查，不要写死 —— 设备是 DHCP）
ss -tn state established '( sport = :1883 )' | grep -v 127.0.0.1
#    → Peer Address 即设备公网出口 IP

# 1) 加规则（REJECT + tcp-reset ⇒ 设备立即感知断连，而非等 keepalive 超时）
nft add table inet devdrill
nft add chain inet devdrill input '{ type filter hook input priority -10; policy accept ; }'
nft add rule inet devdrill input ip saddr <设备IP> tcp dport 1883 reject with tcp reset

# 2) 解除（可完全回滚，无残留）
nft delete table inet devdrill
```

**为什么这样最干净**：broker 与 archive 订阅服务**完全不被动到**（实测 `mosquitto NRestarts=0`、
`mqtt-archive.service NRestarts=0`、本地订阅连接全程未断）⇒ retained 与订阅侧零扰动；
独立 table + `policy accept` ⇒ 不匹配的流量不受影响；`delete table` 即彻底清除。

**时序自动化**：把上面包成脚本，用 `setsid` 脱离 TAT 通道后台执行，与本地采集**同时启动**：

```bash
cat > /root/devdrill.sh <<'EOS'
#!/bin/bash
sleep 120                                     # T1：让环先灌满
nft add table inet devdrill
nft add chain inet devdrill input '{ type filter hook input priority -10; policy accept ; }'
nft add rule inet devdrill input ip saddr __DEV_IP__ tcp dport 1883 reject with tcp reset
echo "$(date -Is) RULE ADDED" >> /tmp/devdrill.log
sleep 120                                     # T2：断连窗口长度
nft delete table inet devdrill
echo "$(date -Is) RULE REMOVED" >> /tmp/devdrill.log
EOS
chmod +x /root/devdrill.sh && setsid /root/devdrill.sh </dev/null >/dev/null 2>&1 &
```
⚠️ `setsid` + 重定向必须都要（TAT 通道会在主命令返回后回收进程组；实测加 `setsid` 后子进程存活）。
⚠️ 执行前先 **dry-run**：建表→加规则→立即删，确认语法与"`nft list ruleset` 归零"。

### 9.3 时序（本次实际，设备开机为 t=0）

```
t=0       烧录完成、设备启动（采集与之一同开始）
t=0~303   APP_ERRLOG_BURST_DRILL=1 注入 1500 条（每拍 5 条）；t≈45 环满，之后持续覆盖
t=120.6   规则生效 → 设备下一次 publish 被 RST → 立即断连  ← T1=120 s
t=239.0   规则删除 → 5 s 后重连成功                        ← T2=120 s（窗口 118.4 s）
t=246.5   已连上 broker，补发开始（1 条/秒）
t≈303     注入停止（DRILL_TICKS=300 用尽）
t≈525     待上报 归零 ⇒ 排空完成
t=900     采集结束
```
**T1 取值依据**：环满发生在 t≈45 s（净积压 4 条/秒 ÷ 224 容量 ≈ 56 s）⇒ T1=120 s 留了 2.6 倍余量，
确保"断连开始时环已满"。**T2 取值依据**：需 ≥ 2×keepalive(60 s) 才能让重连退避充分展开，
又不至于挤压后面的排空时间（排空需 ≈222 s，本次留了 ≈600 s）。

### 9.4 判据（10 条）

| # | 判据 | 期望 |
|---|---|---|
| 1 | 断连被真实制造 | 串口 `MQTT: 与 broker 断开` 出现多次（间隔 ≈ 重连间隔 5~7.5 s）；`连接` 由 1 → 0 |
| 2 | **断连期间积压保留** | `待上报` 保持高位不回落；`已上报` **停住不动** |
| 3 | **重连后补发启动** | 重连成功后 `已上报` 恢复增长（≈1 条/秒） |
| 4 | **最终排空** | `待上报` 末值 **0**；`写` 与 `head` 恒定不再变 |
| 5 | 投递完整性 | 服务器侧**按 msg 内容去重**后的条数 ≈ 设备 `已上报` |
| 6 | 断连埋点进环 | 环回吐出现 `=== [errlog] W MQTT: 与 broker 断开` |
| 7 | **边沿过滤有效** | `DISCONNECTED` 事件数 ≫ 环内断连记录数（期望环内 = 1） |
| 8 | 无崩溃 / 栈安全 | 崩溃 10 类全 0；`mqtt` 栈余量 ≥ 512 B |
| 9 | 无泄漏 | PSRAM 最大空闲块不下降；内部堆历史最低不下探（或一次性下探后恒定） |
| 10 | 工具判据 | `soak_check.py --expect-sha <注入版SHA8> --exclude-mark DRILL --expect-overwritten --expect-drain` **退出码 0** |

### 9.5 本次实测结果（固件 `c794b6e2`，采集 900 s / 920 KB）

- **判据 10** ⇒ 退出码 **0**（全部通过）。
- 注入 1500 条；**断连窗口 118.4 s**；`DISCONNECTED` 事件 **22 次**。
- 🔴 **环内断连记录 = 1 条**（判据 7）：`=== [errlog] t=119666ms W MQTT: 与 broker 断开（组件将自动重连）`。
- 断连期间 `待上报` 恒 **222**、`已上报` 停在 92；恢复后 1 条/秒续增至 **364** ⇒ `待上报` 末 **0**。
- 服务器侧：**去重 365 条 ↔ 设备 364 条（差 1，0.27%）** ⇒ 投递完整性成立。
- 栈：`mqtt` 最低 **2564 B**；PSRAM 最大块恒 **7424 K**；`丢=0`。
- 判据 7 的**源码依据**：`espressif__mqtt/mqtt_client.c` v1.1.0 中本事件由 `esp_mqtt_abort_connection()`
  **无条件**发出（1005 行），而该函数**在连接/重连失败路径上也被调用**（2035 行、2043 行）
  ⇒ 无条件埋点会在 broker 长期不可达时每 5 s 写一条（≈2880 条/4 h）⇒ 淹掉 16 KB 环。
  **故判据取 `s_connected` 的下降沿**（只记"链路从正常变为异常"），重试次数交给 `s_failed` 计数。

### 9.6 两处边界（必须知悉，不要读成"完全覆盖"）

1. **环满场景下，断连记录可能来不及上报**：本次它写入时环已满（223 条待上报），排空过程中先被后续注入覆盖
   ⇒ 服务器侧 `grep 与 broker 断开` = **0 条**。埋点的价值在**常态（环不满）**下成立；极端场景下能否上报
   取决于"环容量 vs 覆盖速率"，这是固有取舍。
2. **服务器副本出现 42 条重复投递**（原始 407 → 去重 365，≈11.5%）。已排除：archive 服务与 broker 均 `NRestarts=0`、
   订阅连接全程未断（非重订阅/retained 重放；`errlog` 主题 `retain=0`）；设备侧无超时放弃（在飞峰值 1）
   ⇒ 非设备重复 publish。剩余嫌疑是 **broker → subscriber 的 QoS1 重传**（archive 订阅 `-q 1`），
   需 mosquitto 侧日志才能定论。**对系统正确性无影响**（设备 ack 由 PUBACK 驱动，与订阅侧无关）。
   🔴 **但对后续对账有影响** ⇒ **对账必须"按 msg 内容去重"，且用上线通告行号切出本次记录**
   （历史短测的 DRILL 记录会永久留在 `archive.log` 里，且与本次**逐字相同**，靠 `ts`/正文都无法区分）：
   ```bash
   B=$(grep -n 'fw":"<本次SHA8>' /var/lib/mqtt-archive/archive.log | tail -1 | cut -d: -f1)
   awk -v b="$B" 'NR>b && /errlog/' /var/lib/mqtt-archive/archive.log | wc -l            # 本次收到的原始条数
   awk -v b="$B" 'NR>b && /errlog/' /var/lib/mqtt-archive/archive.log      | grep -o '"msg":"[^"]*"' | sort -u | wc -l                                          # 去重后的条数
   ```
