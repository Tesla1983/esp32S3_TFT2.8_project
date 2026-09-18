# 嵌入式环境监测与显示系统

## 📖 项目概述

本项目是一个基于微控制器的环境数据采集与TFT屏幕可视化系统。系统通过温湿度/气压传感器实时采集环境数据，并驱动2.8寸彩色TFT屏幕进行直观显示，同时支持板载RGB指示灯状态反馈。

**✨ 关键特性：**
- 🌡️ 实时采集温湿度与气压数据（AHT20 + BMP280）
- 🖥️ 2.8寸彩屏高清晰度数据展示（ILI9341）
- 💡 板载RGB灯状态指示
- ⚡ SPI高速数据传输，响应迅速

---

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

### 板载 RGB 灯

| 接口 | esp32S3针脚 |
| :--- | :--- |
| RGB_GPIO | 48 |

### GY-LSM6DS3 陀螺仪模块

| 接口 （左边）:(右边) | esp32S3针脚 
| :--- | :---          |
| DCS  | VIN           | 5V0 
| INT2 | 3V3           | 3V3
| INT1 | GND           | GPIO 46(INT1) | GND
| SCX  | SCL           | GPIO 12
| SDX  | SDA           | GPIO 11
|      | CS            | GPIO 7     
|      | SAO           | GPIO 8 

### W25Q128 模块

| 接口 | 针脚
| :--- | :--- |
|  VCC    |  
|  CS    | 
|  DO    | 
|  GND    | 
|  CLK    | 
|  DI    |           

---
esp32S3 240MHz

Environment variables set:
IDF_PATH: E:\esp\.espressif\v6.0.3\esp-idf
IDF_TOOLS_PATH: C:\Espressif\tools
IDF_PYTHON_ENV_PATH: C:\Espressif\tools\python\v6.0.1\venv