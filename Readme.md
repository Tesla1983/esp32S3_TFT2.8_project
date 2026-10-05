# 嵌入式环境监测与显示系统

## 📖 项目概述

本项目是一个基于微控制器的环境数据采集与TFT屏幕可视化系统。系统通过温湿度/气压传感器实时采集环境数据，并驱动2.8寸彩色TFT屏幕进行直观显示，同时支持板载RGB指示灯状态反馈。

**✨ 关键特性：**

- 🌡️ 实时采集温湿度与气压数据（AHT20 + BMP280）
- 🖥️ 2.8寸彩屏高清晰度数据展示（ILI9341）
- 💡 板载RGB灯状态指示
- ⚡ SPI高速数据传输，响应迅速
- 🎯 六轴姿态解算与实时显示（LSM6DS3，20 Hz）
- 🌐 WiFi + NTP 授时（掉电后自动恢复时间）
- 🛡️ **三级看门狗 + 应用级心跳**（见下）

## 🛡️ 稳定性设计（2026-09-20 验证）

系统具备三级故障防护，已于 **8 小时过夜长跑**中验证零误报：

| 层级         | 机制                                          | 作用                      |
| ---------- | ------------------------------------------- | ----------------------- |
| L1 任务级     | 三个业务任务订阅任务看门狗（TWDT，5 s 超时）                  | 任务级"还在转吗"               |
| L1 全局      | `CONFIG_ESP_TASK_WDT_PANIC=y`，超时即 panic 重启  | 卡死自动恢复                  |
| L2 中断级     | `CONFIG_ESP_INT_WDT`（800 ms）                | 中断长时间关中断                |
| **L3 应用级** | **自研心跳闸门**（姿态 2 s / 环境 30 s / WiFi 60 s 预算） | 业务级"产出还新鲜吗"——**捕捉"假活"** |

> **L3 为何必须自研**：TWDT 只有**一个全局超时**，无法为不同数据源设不同预算
>
> （源码级证明：`task_wdt_impl_timergroup.c` 用全局 `config->timeout_ms` 配置硬件；
>
> `esp_task_wdt_reset_user()` 要求所有条目本轮都喂过才喂硬件）。
>
> 因此在 1 Hz 诊断节拍上自研软件闸门，每源独立预算、独立停滞告警。

**8 小时长跑实测**：TWDT 误报 **0**、意外重启 **0**、`E` 级日志 **0**、假活告警 **0**、

IMU 在 **28,796/28,796** 个 1 秒窗口内增量恒为 20（**零缺拍**）、

堆与 PSRAM **零漂移**。

## 📝 现场留存（日志环形缓冲，2026-09-20 落地）

所有诊断结论都依赖串口日志，但串口有三个硬约束：**USB 不插就没有日志**、

**重启即丢失上下文**（RTC 黑匣子只有计数）、**复位后 ~300 ms 采集侧必然错过**。

为此新增 **32 KB PSRAM 日志环形区**（`main/ringlog.c`）：

- 日志在**产生时**另存一份到 PSRAM（约 92 秒滚动窗口），USB 接入后批量回吐
- **串口输出逐字节不变** —— 未用 `esp_log_set_vprintf()` 钩子

  （官方要求回调可重入且多任务并发，接环形缓冲会引入死锁/无限递归），

  改走显式第二通道，回归证据链不受影响
- **写入路径零阻塞**（拿不到锁即丢弃），不新增任务，回吐挂在既有 USB 任务上
- **存活证明**：折返检查 2 s + TWDT 订阅 + L3 心跳三重互为见证；异常时主动停机而非静默

**板测（15 分钟，环形区实跑满 2 圈）**：零 TWDT / 零重启 / 零 E 级 / 零停机、

丢帧 **0**、回吐 **910 条全部唯一**（无重复无丢失）、`lag=0` 占 855/856 样本、

PSRAM 零漂移、IMU 897/897 窗口增量恒 20。

📄 详细文档：

- [`docs/firmware-architecture.md`](docs/firmware-architecture.md) — 架构与风险清单（含各阶段闭环结果）
- [`docs/jtag-debugging.md`](docs/jtag-debugging.md) — 内置 USB-JTAG 在线调试指南
- [`.workbuddy/soak_report.md`](.workbuddy/soak_report.md) — 8 h 长跑完整报告

---

# ESP32-S3 开发板引脚映射 (Pinout)

## 物理排针映射表 (从上到下)

| 左侧引脚 (Left) | 右侧引脚 (Right) | 功能 / 备注 (Notes)             |
| :---------- | :----------- | :-------------------------- |
| 3V3         | GND          | 电源输出 / 地                    |
| 3V3         | TX (GPIO 43) | 3.3V 输出 / UART0 TX          |
| RST         | RX (GPIO 44) | 复位 / UART0 RX               |
| GPIO 4      | GPIO 1       | 通用 IO                       |
| GPIO 5      | GPIO 2       | 通用 IO                       |
| GPIO 6      | GPIO 42      | 通用 IO                       |
| GPIO 7      | GPIO 41      | 通用 IO                       |
| GPIO 15     | GPIO 40      | 通用 IO                       |
| GPIO 16     | GPIO 39      | 通用 IO                       |
| GPIO 17     | GPIO 38      | 通用 IO                       |
| GPIO 18     | GPIO 37      | 通用 IO                       |
| GPIO 8      | GPIO 36      | 通用 IO                       |
| GPIO 3      | GPIO 35      | 通用 IO (注意：Strapping 引脚)     |
| GPIO 46     | GPIO 0       | 通用 IO / Strapping 引脚 (Boot) |
| GPIO 9      | GPIO 45      | 通用 IO / Strapping 引脚        |
| GPIO 10     | GPIO 48      | 通用 IO / 板载 RGB LED          |
| GPIO 11     | GPIO 47      | 通用 IO                       |
| GPIO 12     | GPIO 21      | 通用 IO                       |
| GPIO 13     | GPIO 20      | 通用 IO                       |
| GPIO 14     | GPIO 19      | 通用 IO                       |
| 5V          | GND          | 5V 电源输入 / 地                 |
| GND         | GND          | 地                           |

## 关键功能分类 (AI 快速参考)

- **电源引脚 (Power)**:
  - 3V3 (左侧第1、2脚): 3.3V 输出
  - 5V (左侧第21脚): 5V 输入/输出
  - GND (左侧第22脚，右侧第1、21、22脚): 地
- **通信接口 (UART)**:
  - UART0 TX: 右侧第2脚 (GPIO 43)
  - UART0 RX: 右侧第3脚 (GPIO 44)
- **Strapping / 启动引脚 (Boot Strapping)**:
  - GPIO 0 (右侧第14脚): 低电平进入下载模式，高电平正常运行
  - GPIO 3 (左侧第13脚):  JTAG 信号源选择
  - GPIO 45 (右侧第15脚): 电压选择 (VDD_SPI)
  - GPIO 46 (左侧第14脚): 启动模式/ROM 打印控制
- **板载外设 (On-board)**:
  - GPIO 48 (右侧第16脚): 板载 RGB LED (通常为 WS2812)
  - USB Type-C 接口 (板载): 可直接用于 USB Serial/JTAG 调试或供电

## 🔌 硬件接线指南

### 2.8寸 ILI9341 TFT屏幕

| 屏幕针脚 | esp32S3针脚 |
| :--- | :-------- |
| CS   | 10        |
| DC   | 14        |
| RST  | 13        |
| SDA  | 11        |
| SCK  | 12        |
| VCC  | 3.3V      |
| GND  | GND       |

### AHT20 + BMP280 模块传感器

| 模块针脚 | esp32S3针脚 |
| :--- | :-------- |
| SDA  | 9         |
| SCL  | 3         |

### 板载 RGB 💡

| 接口       | esp32S3针脚 |
| :------- | :-------- |
| RGB_GPIO | 48        |

### GY-LSM6DS3 陀螺仪模块

| 左侧丝印    | 右侧丝印 | ESP32S3引脚     |     |
| :------ | :--- | :------------ | --- |
| （M3螺丝孔） | VIN  | 5V0           |     |
| DCS     | 3V3  | 3V3           |     |
| INT2    | GND  | GPIO 46(INT1) | GND |
| INT1    | SCL  | GPIO 12       |     |
| SCX     | SDA  | GPIO 11       |     |
| SDX     | CS   | GPIO 7        |     |
| （M3螺丝孔） | SAO  | GPIO 8        |     |

### W25Q128 模块 （待连接）

| 接口  | 针脚 |
| :-- | :- |
| VCC |    |
| CS  |    |
| DO  |    |
| GND |    |
| CLK |    |
| DI  |    |

---

### 按键 模块

| 接口  | esp32S3针脚 | 说明 |
| :-- | :-------- | :-- |
| OUT | GPIO4 | 板载 KEY，**高电平有效**（按下 = 高电平） |

#### 一、复用入口

| 项 | 位置 |
| :-- | :-- |
| 本项目封装 | `components/button_ctl/`（`include/button_ctl.h` 是唯一对外头文件） |
| 底层驱动 | `managed_components/espressif__button`（`iot_button`）**v4.2.1** |
| 上层依赖 | 你的组件 CMake 里 **`PRIV_REQUIRES button_ctl`** 即可；源码只 `#include "button_ctl.h"`，**不需要** include `iot_button.h` |
| CMake 门道 | 底层驱动 `button` 由本模块用 **`REQUIRES`**（不是 `PRIV_REQUIRES`）传递下来 —— 因为公开头文件里用到了 `button_handle_t`（`button_ctl_get_handle()` 的返回类型），使用方必须能解析。与 `imu_source` 对 LSM6DS3 的处理同理 |

> 💡 本模块刻意把驱动的 `button_event_t` 换成了自己的 `button_ctl_event_t`
> —— 将来换按键驱动时只改一张映射表，上层代码不动。

#### 二、阈值参数（实物开发板实测调准，**不要随手改**）

| 参数 | 值 | 说明 |
| :-- | :-- | :-- |
| 长按判定 | **1000 ms** | 到点触发 `LONG_START`，**只在起始触发一次** |
| 短按判定 | **300 ms** | 一次完整按下抬起的上限 |
| 🔴 **双击判定窗口** | **300 ms** | **不是独立参数**，复用的就是短按阈值 |
| tick 间隔 | 5 ms | `CONFIG_BUTTON_PERIOD_TIME_MS=5` ⇒ 300 ms = 60 ticks |
| 长按保持刷新 | 20 ms（50 Hz） | 状态事件，不进队列，见第四节 |

> 🔴 **最容易踩的隐性耦合**：`iot_button` 里**没有**"双击时间"这个参数。
> 双击判定（`iot_button.c` 的 `PRESS_REPEAT_DOWN_CHECK` 分支）用的就是
> `short_press_ticks` —— 抬手后若在其计数耗尽前出现第二次按下，即判为双击。
> ⇒ **改短按阈值会连带改变双击窗口**（例如短按改成 200 ms，双击同步收紧到 200 ms）。
> 若只想单独调双击手感而保持单击判定，必须在应用层自行计时，不能只动这一个值。

#### 三、三步接入（可直接照抄）

**① 初始化**（`app_main` 里一次即可；**失败不杀任务**，按键只是可选功能）：

```c
#include "button_ctl.h"

const button_ctl_cfg_t cfg = {
    .gpio_num          = 4,     /* 0 = 用 BUTTON_CTL_DEFAULT_GPIO */
    .long_press_ms     = 0,     /* 0 = 用 BUTTON_CTL_LONG_PRESS_MS  (1000) */
    .short_press_ms    = 0,     /* 0 = 用 BUTTON_CTL_SHORT_PRESS_MS (300) */
    .active_level      = true,  /* 板载 KEY 高有效，必须显式给 */
    .enable_power_save = false, /* 本项目不睡眠 */
};
esp_err_t ret = button_ctl_init(&cfg, NULL, NULL);
if (ret != ESP_OK) {
    ESP_LOGW(TAG, "按键初始化失败(%s)：降级跳过，不影响其它模块",
             esp_err_to_name(ret));
}
```

> ⚠️ 结构体里 `0` 是**有意义的值**：传给 iot_button 时 `long_press_time == 0`
> 表示"用驱动默认值"。本模块会在填 `button_config_t` 之前把 0 换成 1000/300，
> 所以上层填 0 = 用本项目实测值，语义直观。

**② 主循环取事件**（非阻塞，运行在你自己的任务上下文，安全）：

```c
button_ctl_event_t evt;
/* ⚠️ 必须是"有界"循环：长按期间 poll 会持续返回 LONG_HOLD，
   `while (button_ctl_poll_event(...))` 无界循环会被它牵着走。 */
for (int n = 0; n < 8 && button_ctl_poll_event(&evt); ++n) {
    switch (evt) {
    case BUTTON_CTL_EVT_CLICK:            /* 单击：本项目 = 翻页 */
        gui_page_toggle();
        break;
    case BUTTON_CTL_EVT_DOUBLE_CLICK:     /* 双击 */
    case BUTTON_CTL_EVT_LONG_START:       /* 长按开始 */
    case BUTTON_CTL_EVT_LONG_UP:          /* 长按抬起 */
        ESP_LOGI(TAG, "按键事件：%s", button_ctl_event_name(evt));
        break;
    default:
        break;
    }
}
```

**③** 事件文案统一用 `button_ctl_event_name(evt)`，**不要**自己再写一份中文字表（避免两处漂移）。

#### 四、两条契约（改代码前必读）

**1. 回调运行在 `iot_button` 的内部任务**，不是主循环、也不是 LVGL 任务。回调里**禁止**：

- 耗时 / 阻塞调用（`vTaskDelay`、等信号量、I2C 读传感器）；
- **直接调 LVGL API** —— 本项目走 `esp_lvgl_port`，必须持 LVGL 锁才能调，裸调会画面撕裂 / 断言 / 偶发死机且极难复现。

正确姿势：回调**只做转发**（投队列），真正的动作放主循环 —— 本模块的 `button_ctl_poll_event()` 就是为此存在的。本项目传 `cb = NULL`，只走 poll 路径。

**2. 边沿事件与状态事件的投递方式不同**（这是 API 契约，不是实现细节）：

| 类别 | 事件 | 投递方式 |
| :-- | :-- | :-- |
| 边沿 | 单击 / 双击 / 按下 / 抬起 / 按压结束 / 长按开始 / 长按抬起 | 每次一条，**保序、不合并、不丢**（队列深度 16） |
| 状态 | 长按保持 `LONG_HOLD` | 驱动侧 50 Hz 刷新；**不进队列**，只累加计数，poll 时**合并成一条**返回 |

⇒ **不能用 `LONG_HOLD` 的条数统计"长按了几下"或"保持了几个周期"**：条数取决于你 poll 多快，不是事实量。

> 📌 为什么这么设计（实测踩过的坑，别改回去）：把 50 Hz 的状态按"一条消息"塞进深度 16 的有界队列，
> 而消费方主循环 50 ms/拍 = 20 Hz 跟不上 ⇒ 净积压 30 条/s ⇒ **长按约 0.5 s 后队列必满**。
> 更坏的是：队列被过期的 HOLD 占满后，松手瞬间 `长按抬起 / 抬起 / 按压结束` 三条**边沿**事件会被
> `xQueueSend(..., 0)` **全部丢掉** —— 一个没人要的状态事件，把真正有信息量的收尾事件挤掉了。
> 修复后验收：`长按开始` / `长按抬起` **8/8 成对**，W 级告警从 1392 条降到 **0 条**。

#### 五、当前的功能绑定

| 事件 | 本项目动作 | 位置 |
| :-- | :-- | :-- |
| 单击 `EVT_CLICK` | **翻页**：主界面 ↔ 姿态仪全屏页 | `sensor_app.c` → `gui_page_toggle()` |
| 双击 `EVT_DOUBLE_CLICK` | **仅记日志，未绑定动作** | 同上 |
| 长按开始 / 长按抬起 | **仅记日志** | 同上 |
| 按下 / 抬起 / 按压结束 | 静默跳过（中间态，量大且无信息量） | 同上 |

⚠️ **电位与中断注意**：GPIO4 是普通 IO（无 strapping 限制），与另一路中断 GPIO46（LSM6DS3 INT1）不冲突；
但 **GPIO 中断服务是全局单例**，`iot_button` 启用中断时会注册自己的 handler —— `main.c` 的 FIFO 段已用
`ESP_ERR_INVALID_STATE` 容忍"已被安装"，两边顺序安全。
