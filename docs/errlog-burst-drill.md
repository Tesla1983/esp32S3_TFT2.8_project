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

- **不验证"断电/断网后的批量补发"**：本测试是设备在线时的"积累→上报→排空"。
  "断网 30 分钟后重连补发"仍需**断电/断网注入**，与本测试不同，仍未实测
  （见 `docs/robustness-assessment.md` §七·七）。
- **不覆盖 `esp-mqtt` 客户端任务的栈**：该任务无公开句柄 API ⇒ 登记不进 diag
  （`mqtt_report.c` 里已注明覆盖边界）。本测试会让它高频跑 publish，若它栈不足，
  表现会在 `mqtt_client` 组件的日志里，**不在** soak_check 的栈判据里。
- **注入期间的真实错误会被覆盖掉**：这是刻意的（要压容量边界）。所以注入短测
  **绝不能**与长跑/回归基线合并，也**不能**在测试期间判断"真实错误率"。
- **`被覆盖` 不是条数**：它是"游标被校正"的事件计数 ⇒ 不要用 `写 − 已上报 = 被覆盖` 去对账。
- **完成后顺手可做的一项改进（不在本批）**：`MQTT_EVENT_DISCONNECTED` 分支只打了
  `ESP_LOGW`，**没有 `errlog_add`** ⇒ 断连事件在错误档案里零留痕（本次 8 h 长跑实测：
  串口有 `E (2490000) mqtt_client: No PING_RESP`，而环 `写=0`）。**「环里没有错误」
  ≠「没有错误」**。补埋点要改固件 ⇒ 必须单独一批，不与本测试混做。
