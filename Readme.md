# 嵌入式环境监测与显示系统

## 📖 项目概述

本项目是一个基于微控制器的环境数据采集与TFT屏幕可视化系统。系统通过温湿度/气压传感器实时采集环境数据，并驱动2.8寸彩色TFT屏幕进行直观显示，同时支持板载RGB指示灯状态反馈。

**✨ 关键特性：**
- 🌡️ 实时采集温湿度与气压数据（AHT20 + BMP280）
- 🖥️ 2.8寸彩屏高清晰度数据展示（ILI9341）
- 💡 板载RGB灯状态指示
- ⚡ SPI高速数据传输，响应迅速

---

# ESP32-S3 开发板引脚映射 (Pinout)

## 物理排针映射表 (从上到下)

| 左侧引脚 (Left) | 右侧引脚 (Right) | 功能 / 备注 (Notes) |
| :--- | :--- | :--- |
| 3V3 | GND | 电源输出 / 地 |
| 3V3 | TX (GPIO 43) | 3.3V 输出 / UART0 TX |
| RST | RX (GPIO 44) | 复位 / UART0 RX |
| GPIO 4 | GPIO 1 | 通用 IO |
| GPIO 5 | GPIO 2 | 通用 IO |
| GPIO 6 | GPIO 42 | 通用 IO |
| GPIO 7 | GPIO 41 | 通用 IO |
| GPIO 15 | GPIO 40 | 通用 IO |
| GPIO 16 | GPIO 39 | 通用 IO |
| GPIO 17 | GPIO 38 | 通用 IO |
| GPIO 18 | GPIO 37 | 通用 IO |
| GPIO 8 | GPIO 36 | 通用 IO |
| GPIO 3 | GPIO 35 | 通用 IO (注意：Strapping 引脚) |
| GPIO 46 | GPIO 0 | 通用 IO / Strapping 引脚 (Boot) |
| GPIO 9 | GPIO 45 | 通用 IO / Strapping 引脚 |
| GPIO 10 | GPIO 48 | 通用 IO / 板载 RGB LED |
| GPIO 11 | GPIO 47 | 通用 IO |
| GPIO 12 | GPIO 21 | 通用 IO |
| GPIO 13 | GPIO 20 | 通用 IO |
| GPIO 14 | GPIO 19 | 通用 IO |
| 5V | GND | 5V 电源输入 / 地 |
| GND | GND | 地 |

## 关键功能分类 (AI 快速参考)

*   **电源引脚 (Power)**:
    *   3V3 (左侧第1、2脚): 3.3V 输出
    *   5V (左侧第21脚): 5V 输入/输出
    *   GND (左侧第22脚，右侧第1、21、22脚): 地
*   **通信接口 (UART)**:
    *   UART0 TX: 右侧第2脚 (GPIO 43)
    *   UART0 RX: 右侧第3脚 (GPIO 44)
*   **Strapping / 启动引脚 (Boot Strapping)**:
    *   GPIO 0 (右侧第14脚): 低电平进入下载模式，高电平正常运行
    *   GPIO 3 (左侧第13脚):  JTAG 信号源选择
    *   GPIO 45 (右侧第15脚): 电压选择 (VDD_SPI)
    *   GPIO 46 (左侧第14脚): 启动模式/ROM 打印控制
*   **板载外设 (On-board)**:
    *   GPIO 48 (右侧第16脚): 板载 RGB LED (通常为 WS2812)
    *   USB Type-C 接口 (板载): 可直接用于 USB Serial/JTAG 调试或供电

## 🔌 硬件接线指南

### 2.8寸 ILI9341 TFT屏幕

| 屏幕针脚 | esp32S3针脚 |
| :--- | :--- |
| CS | 10 |
| DC | 14 |
| RST | 13 |
| SDA | 11 |
| SCK | 12 |
| VCC | 3.3V |
| GND | GND |

### AHT20 + BMP280 模块传感器

| 模块针脚 | esp32S3针脚 |
| :--- | :--- |
| SDA | 9 |
| SCL | 3 |

### 板载 RGB 💡

| 接口 | esp32S3针脚 |
| :--- | :--- |
| RGB_GPIO | 48 |

### GY-LSM6DS3 陀螺仪模块

| 左侧丝印 | 右侧丝印 | ESP32S3引脚 |
| :--- | :--- | :--- |
| （M3螺丝孔） | VIN | 5V0 |
| DCS | 3V3 | 3V3 |
| INT2 | GND | GPIO 46(INT1) \| GND |
| INT1 | SCL | GPIO 12 |
| SCX | SDA | GPIO 11 |
| SDX | CS | GPIO 7 |
| （M3螺丝孔）| SAO | GPIO 8 |

### W25Q128 模块 （待连接）

| 接口 | 针脚
| :--- | :--- |
|  VCC    |  
|  CS    | 
|  DO    | 
|  GND    | 
|  CLK    | 
|  DI    |           

---

### 按键 模块 

| 接口 | esp32S3针脚 |
| :--- | :--- |
|    | GPIO4 |