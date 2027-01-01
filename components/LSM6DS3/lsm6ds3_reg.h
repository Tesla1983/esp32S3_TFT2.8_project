#pragma once

/*
 * lsm6ds3_reg.h
 *
 * LSM6DS3 寄存器地址与位定义。
 *
 * 本文件内容自 ST 官方驱动/数据手册的位定义整理而来，并与 SparkFun
 * LSM6DS3 Arduino 库（sparkfun/SparkFun_LSM6DS3_Arduino_Library，经硬件
 * 长期验证）逐项核对。数值为写入/读取对应寄存器时的真实字节值
 * （bit group 已位于寄存器正确位置）。
 *
 * 命名约定：
 *   LSM6DS3_REG_xxx    寄存器地址
 *   LSM6DS3_xxx        寄存器位 / 位组取值的字节编码
 *   LSM6DS3_xxx_MASK   位组掩码
 *   LSM6DS3_xxx_POS    位组起始位
 */

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 寄存器地址 ---------------- */

#define LSM6DS3_REG_FIFO_CTRL1      0x06u
#define LSM6DS3_REG_FIFO_CTRL2      0x07u
#define LSM6DS3_REG_FIFO_CTRL3      0x08u
#define LSM6DS3_REG_FIFO_CTRL4      0x09u
#define LSM6DS3_REG_FIFO_CTRL5      0x0Au

#define LSM6DS3_REG_INT1_CTRL       0x0Du
#define LSM6DS3_REG_INT2_CTRL       0x0Eu
#define LSM6DS3_REG_WHO_AM_I        0x0Fu

/* ---------------- FUNC_CFG_ACCESS(0x01)：寄存器页访问 ----------------
   bit7 = FUNC_CFG_EN：1 = 允许访问嵌入式功能页。
   SparkFun 库把该寄存器叫 RAM_ACCESS(0x01)，其 embeddedPage()/basePage()
   就是往这里写 0x80 / 0x00。
   ⚠ 切到嵌入式页后主页面寄存器不可访问，用完必须切回主页面。 */
#define LSM6DS3_REG_FUNC_CFG_ACCESS     0x01u
#define LSM6DS3_FUNC_CFG_ACCESS_MAIN     0x00u
#define LSM6DS3_FUNC_CFG_ACCESS_EMBEDDED 0x80u

#define LSM6DS3_REG_CTRL1_XL        0x10u
#define LSM6DS3_REG_CTRL2_G         0x11u
#define LSM6DS3_REG_CTRL3_C         0x12u
#define LSM6DS3_REG_CTRL4_C         0x13u
#define LSM6DS3_REG_CTRL5_C         0x14u
#define LSM6DS3_REG_CTRL6_C         0x15u
#define LSM6DS3_REG_CTRL7_G         0x16u
#define LSM6DS3_REG_CTRL8_XL        0x17u
#define LSM6DS3_REG_CTRL9_XL        0x18u
#define LSM6DS3_REG_CTRL10_C        0x19u

#define LSM6DS3_REG_WAKE_UP_SRC     0x1Bu
#define LSM6DS3_REG_TAP_SRC         0x1Cu
#define LSM6DS3_REG_D6D_SRC         0x1Du
#define LSM6DS3_REG_STATUS_REG      0x1Eu

#define LSM6DS3_REG_OUT_TEMP_L      0x20u
#define LSM6DS3_REG_OUT_TEMP_H      0x21u
#define LSM6DS3_REG_OUTX_L_G        0x22u
#define LSM6DS3_REG_OUTY_L_G        0x24u
#define LSM6DS3_REG_OUTZ_L_G        0x26u
#define LSM6DS3_REG_OUTX_L_XL       0x28u
#define LSM6DS3_REG_OUTY_L_XL       0x2Au
#define LSM6DS3_REG_OUTZ_L_XL       0x2Cu

#define LSM6DS3_REG_FIFO_STATUS1    0x3Au
#define LSM6DS3_REG_FIFO_STATUS2    0x3Bu
#define LSM6DS3_REG_FIFO_STATUS3    0x3Cu
#define LSM6DS3_REG_FIFO_STATUS4    0x3Du
#define LSM6DS3_REG_FIFO_DATA_OUT_L 0x3Eu
#define LSM6DS3_REG_FIFO_DATA_OUT_H 0x3Fu

#define LSM6DS3_REG_STEP_COUNTER_L  0x4Bu
#define LSM6DS3_REG_STEP_COUNTER_H  0x4Cu
#define LSM6DS3_REG_FUNC_SRC        0x53u

#define LSM6DS3_REG_TAP_CFG1        0x58u
#define LSM6DS3_REG_TAP_THS_6D      0x59u
#define LSM6DS3_REG_INT_DUR2        0x5Au
#define LSM6DS3_REG_WAKE_UP_THS     0x5Bu
#define LSM6DS3_REG_WAKE_UP_DUR     0x5Cu
#define LSM6DS3_REG_FREE_FALL       0x5Du
#define LSM6DS3_REG_MD1_CFG         0x5Eu
#define LSM6DS3_REG_MD2_CFG         0x5Fu

/* ---------------- CTRL1_XL : 加速度 ---------------- */
/* 量程 FS_XL[1:0] 分布在 bit1~3，ODR_XL[7:4]，带宽 BW_XL[0] */
#define LSM6DS3_FS_XL_2G           0x00u
#define LSM6DS3_FS_XL_4G           0x08u
#define LSM6DS3_FS_XL_8G           0x0Cu
#define LSM6DS3_FS_XL_16G          0x04u

#define LSM6DS3_ODR_XL_13HZ        0x10u
#define LSM6DS3_ODR_XL_26HZ        0x20u
#define LSM6DS3_ODR_XL_52HZ        0x30u
#define LSM6DS3_ODR_XL_104HZ       0x40u
#define LSM6DS3_ODR_XL_208HZ       0x50u
#define LSM6DS3_ODR_XL_416HZ       0x60u
#define LSM6DS3_ODR_XL_833HZ       0x70u
#define LSM6DS3_ODR_XL_1660HZ      0x80u
#define LSM6DS3_ODR_XL_3330HZ      0x90u
#define LSM6DS3_ODR_XL_6660HZ      0xA0u
#define LSM6DS3_ODR_XL_13330HZ     0xB0u

/* BW_XL[1:0]（bit1:bit0）：加速度抗混叠带宽选择。
   取值与 SparkFun CTRL1_XL 位表一致（BW_XL_400Hz = 0x00 … BW_XL_50Hz = 0x03），
   仅在 CTRL4_C 的 BW_SCAL_ODR = 0 时生效。
   ⚠ LSM6DS3TR-C 的 bit1/bit0 是 LPF1_BW_SEL / BW0_XL，含义不同，不可照搬。 */
#define LSM6DS3_BW_XL_400HZ        0x00u
#define LSM6DS3_BW_XL_200HZ        0x01u
#define LSM6DS3_BW_XL_100HZ        0x02u
#define LSM6DS3_BW_XL_50HZ         0x03u

/* ---------------- CTRL2_G : 陀螺仪 ---------------- */
/* 量程 FS_G[1:0]（bit1~3），ODR_G[7:4]；±125dps 用 FS_125 位(bit1) */
#define LSM6DS3_FS_G_125DPS        0x02u   /* FS_125 使能位 */
#define LSM6DS3_FS_G_245DPS        0x00u
#define LSM6DS3_FS_G_500DPS        0x04u
#define LSM6DS3_FS_G_1000DPS       0x08u
#define LSM6DS3_FS_G_2000DPS       0x0Cu

#define LSM6DS3_ODR_G_13HZ         0x10u
#define LSM6DS3_ODR_G_26HZ         0x20u
#define LSM6DS3_ODR_G_52HZ         0x30u
#define LSM6DS3_ODR_G_104HZ        0x40u
#define LSM6DS3_ODR_G_208HZ        0x50u
#define LSM6DS3_ODR_G_416HZ        0x60u
#define LSM6DS3_ODR_G_833HZ        0x70u
#define LSM6DS3_ODR_G_1660HZ       0x80u

/* ---------------- CTRL3_C : 基本控制 ---------------- */
#define LSM6DS3_CTRL3_SW_RESET     0x01u
#define LSM6DS3_CTRL3_BOOT         0x80u   /* 请求重载 NVM 修剪参数（原版 LSM6DS3 AN4650：完成状态看 STATUS_REG.EV_BOOT；与 SW_RESET 必须串行） */

/* ---------------- CTRL6_C (0x15) / STATUS_REG (0x1E) ---------------- */
#define LSM6DS3_CTRL6_XL_HM_MODE   0x08u   /* bit3=1 禁用加速度高性能模式；0=高性能模式（原版 LSM6DS3） */
#define LSM6DS3_STATUS_EV_BOOT     0x08u   /* STATUS_REG bit3：BOOT 正在执行（1=运行中，0=未运行/完成，AN4650） */

/* ---------------- CTRL10_C : 嵌入式功能总开关 ---------------- */
#define LSM6DS3_CTRL10_SIGN_MOTION_EN  0x01u
#define LSM6DS3_CTRL10_PEDO_RST_STEP   0x02u
#define LSM6DS3_CTRL10_TILT_EN         0x10u
#define LSM6DS3_CTRL10_PEDO_EN         0x20u
#define LSM6DS3_CTRL10_TIMER_EN        0x40u
#define LSM6DS3_CTRL10_FUNC_EN         0x80u
/*
 * 官方 Pedometer 示例将 CTRL10_C 写为 0x3E：
 * FUNC_EN | TIMER_EN | PEDO_EN | PEDO_RST_STEP | SIGN_MOTION_EN。
 * 计步器要求加速度 ODR = 26Hz（见官方示例）。
 */

/* ---------------- TAP_CFG1 (0x58) ---------------- */
#define LSM6DS3_TAP_CFG1_LIR            0x01u   /* 中断锁存（读状态源寄存器后清除） */
#define LSM6DS3_TAP_CFG1_TAP_Z_EN       0x02u
#define LSM6DS3_TAP_CFG1_TAP_Y_EN       0x04u
#define LSM6DS3_TAP_CFG1_TAP_X_EN       0x08u
#define LSM6DS3_TAP_CFG1_TILT_EN        0x20u
#define LSM6DS3_TAP_CFG1_PEDO_EN        0x40u   /* 使能计步算法 */
#define LSM6DS3_TAP_CFG1_TIMER_EN       0x80u

/* ---------------- TAP_THS_6D (0x59) ---------------- */
#define LSM6DS3_TAP_THS_MASK            0x1Fu
#define LSM6DS3_TAP_THS_POS             0u
#define LSM6DS3_SIXD_THS_80DEG          0x00u
#define LSM6DS3_SIXD_THS_70DEG          0x20u
#define LSM6DS3_SIXD_THS_60DEG          0x40u
#define LSM6DS3_SIXD_THS_50DEG          0x60u

/* ---------------- INT_DUR2 (0x5A) ---------------- */
#define LSM6DS3_SHOCK_MASK              0x03u
#define LSM6DS3_SHOCK_POS               0u
#define LSM6DS3_QUIET_MASK              0x0Cu
#define LSM6DS3_QUIET_POS               2u
#define LSM6DS3_DUR_MASK                0xF0u
#define LSM6DS3_DUR_POS                 4u

/* ---------------- WAKE_UP_THS (0x5B) ---------------- */
#define LSM6DS3_WK_THS_MASK             0x3Fu
#define LSM6DS3_WK_THS_POS              0u
#define LSM6DS3_WAKE_UP_INACTIVITY_ON   0x40u
#define LSM6DS3_SINGLE_DOUBLE_TAP_DOUBLE_TAP 0x00u
#define LSM6DS3_SINGLE_DOUBLE_TAP_SINGLE_TAP 0x80u

/* ---------------- WAKE_UP_DUR (0x5C) ---------------- */
#define LSM6DS3_SLEEP_DUR_MASK          0x0Fu
#define LSM6DS3_SLEEP_DUR_POS           0u
#define LSM6DS3_WAKE_DUR_MASK           0x60u
#define LSM6DS3_WAKE_DUR_POS            5u
#define LSM6DS3_FF_DUR_MASK             0x1Fu
#define LSM6DS3_FF_DUR_POS              0u
#define LSM6DS3_TIMER_HR_MASK           0x80u
#define LSM6DS3_TIMER_HR_POS            7u

/* ---------------- FREE_FALL (0x5D) ---------------- */
#define LSM6DS3_FF_DUR_MASK_FF          0x3Fu
#define LSM6DS3_FF_DUR_POS_FF           0u
#define LSM6DS3_FF_THS_MASK             0x1Cu
#define LSM6DS3_FF_THS_POS              2u
#define LSM6DS3_FF_THS_5G               0x00u
#define LSM6DS3_FF_THS_7G               0x04u
#define LSM6DS3_FF_THS_8G               0x08u
#define LSM6DS3_FF_THS_10G              0x0Cu
#define LSM6DS3_FF_THS_11G              0x10u
#define LSM6DS3_FF_THS_13G              0x14u
#define LSM6DS3_FF_THS_15G              0x18u
#define LSM6DS3_FF_THS_16G              0x1Cu

/* ---------------- MD1_CFG / MD2_CFG (0x5E / 0x5F) ---------------- */
/* 将嵌入式功能事件路由到 INT1 / INT2 引脚 */
#define LSM6DS3_MD_INT1_TIMER           0x01u
#define LSM6DS3_MD_INT1_TILT            0x02u
#define LSM6DS3_MD_INT1_6D              0x04u
#define LSM6DS3_MD_INT1_TAP             0x08u   /* 单/双击由 WAKE_UP_THS 位选择 */
#define LSM6DS3_MD_INT1_FF              0x10u
#define LSM6DS3_MD_INT1_WU              0x20u
#define LSM6DS3_MD_INT1_SINGLE_TAP      0x40u
#define LSM6DS3_MD_INT1_INACT           0x80u

/* ---------------- INT1_CTRL / INT2_CTRL (0x0D / 0x0E) ---------------- */
/* 路由数据就绪等“基础”事件到 INT1 / INT2 */
#define LSM6DS3_INT_CTRL_DRDY_XL        0x01u
#define LSM6DS3_INT_CTRL_DRDY_G         0x02u
#define LSM6DS3_INT_CTRL_BOOT           0x04u
#define LSM6DS3_INT_CTRL_FTH            0x08u   /* FIFO 阈值 */
#define LSM6DS3_INT_CTRL_OVR            0x10u   /* FIFO 溢出 */
#define LSM6DS3_INT_CTRL_FULL_FLAG      0x20u   /* FIFO 满 */
#define LSM6DS3_INT_CTRL_STEP_DETECTOR  0x10u   /* 计步器事件（写入 INT1_CTRL） */
#define LSM6DS3_INT_CTRL_TILT           0x20u   /* (INT2_CTRL) */

/* ---------------- FIFO 状态 (FIFO_STATUS1/2) ---------------- */
#define LSM6DS3_FIFO_STATUS_WTM_FLAG     0x80u   /* FIFO_STATUS2 位7：达到水印 */
#define LSM6DS3_FIFO_STATUS_OVERRUN_FLAG 0x40u  /* FIFO_STATUS2 位6 */
#define LSM6DS3_FIFO_STATUS_FULL_FLAG    0x20u   /* FIFO_STATUS2 位5 */
#define LSM6DS3_FIFO_STATUS_EMPTY_FLAG   0x10u   /* FIFO_STATUS2 位4 */
#define LSM6DS3_FIFO_STATUS2_LEVEL_MASK  0x0Fu   /* DIFF_FIFO[11:8] */
#define LSM6DS3_FIFO_STATUS1_LEVEL_MASK  0xFFu   /* DIFF_FIFO[7:0] */

/* ---------------- FIFO_CTRL3 (0x08) ---------------- */
/* decimation 编码：0=不入 FIFO；1/2/3/4 = 每 1/2/3/4 个样本存 1 个；
 * 5/6/7 = 每 8/16/32 个样本存 1 个（与数据手册 decimator 字段一致）。 */
#define LSM6DS3_FIFO_XL_DEC_MASK    0x07u   /* FIFO_XL_DEC[2:0]，加速度 */
#define LSM6DS3_FIFO_XL_DEC_POS     0u
#define LSM6DS3_FIFO_G_DEC_MASK     0x70u   /* FIFO_G_DEC[2:0] 左移到 bit[6:4]，陀螺仪 */
#define LSM6DS3_FIFO_G_DEC_POS      3u

#define LSM6DS3_FIFO_DEC_DISABLE    0u
#define LSM6DS3_FIFO_DEC_1          1u
#define LSM6DS3_FIFO_DEC_2          2u
#define LSM6DS3_FIFO_DEC_3          3u
#define LSM6DS3_FIFO_DEC_4          4u
#define LSM6DS3_FIFO_DEC_8          5u
#define LSM6DS3_FIFO_DEC_16         6u
#define LSM6DS3_FIFO_DEC_32         7u

/* ---------------- FIFO_CTRL5 (0x0A) ---------------- */
/* FIFO_MODE[2:0]，ODR_FIFO[6:3] */
#define LSM6DS3_FIFO_MODE_BYPASS         0x00u   /* 旁路模式（FIFO 关闭），数据直接放在输出寄存器不读取就覆盖 */
#define LSM6DS3_FIFO_MODE_FIFO           0x01u   /* 开启FIFO模式，数据满了就停止存入，新数据丢弃 */
#define LSM6DS3_FIFO_MODE_CONTINUOUS     0x06u   /* 连续模式（官方示例用 6） */
#define LSM6DS3_ODR_FIFO_10HZ            0x08u
#define LSM6DS3_ODR_FIFO_25HZ            0x10u
#define LSM6DS3_ODR_FIFO_50HZ            0x18u
#define LSM6DS3_ODR_FIFO_100HZ           0x20u   /* ODR_FIFO=0100：原版 datasheet Table 35 标 104Hz、AN4650 Table 62 标 100Hz（宏名沿用名义 100Hz） */
#define LSM6DS3_ODR_FIFO_200HZ           0x28u
#define LSM6DS3_ODR_FIFO_400HZ           0x30u
#define LSM6DS3_ODR_FIFO_800HZ           0x38u

/* ---------------- WAKE_UP_SRC (0x1B) 标志 ---------------- */
#define LSM6DS3_WAKE_UP_SRC_FF_IA        0x20u   /* 自由落体中断 */
#define LSM6DS3_WAKE_UP_SRC_SLEEP_STATE  0x40u
#define LSM6DS3_WAKE_UP_SRC_WU_IA        0x01u   /* 唤醒中断 */

/* ---------------- FUNC_SRC (0x53) 标志 ---------------- */
#define LSM6DS3_FUNC_SRC_STEP_COUNTER_OVERFLOW 0x08u
#define LSM6DS3_FUNC_SRC_PEDO_EV_STATUS        0x10u
#define LSM6DS3_FUNC_SRC_TILT_EV_STATUS        0x20u
#define LSM6DS3_FUNC_SRC_SIGN_MOT_EV_STATUS    0x40u

#ifdef __cplusplus
}
#endif

#define LSM6DS3_CTRL3_IF_INC       0x04u
#define LSM6DS3_CTRL3_BDU          0x40u

/* ---------------- CTRL4_C ---------------- */
/* CTRL4_C(0x13) 位表（取自 SparkFun/ST 生成的寄存器描述，单 bit 互不重叠）：
   bit0 STOP_ON_FTH / bit1 MODE3_EN / bit2 I2C_DISABLE / bit3 DRDY_MSK /
   bit4 FIFO_TEMP_EN / bit5 INT2_ON_INT1 / bit6 SLEEP_G / bit7 BW_SCAL_ODR。
   注：本宏原先写成 0x04 并标注 BW_SCAL_ODR，实际 0x04 是 I2C_disable，
   而 BW_SCAL_ODR = 0x80（0 = 用 CTRL1_XL 的 BW_XL[1:0]；1 = 带宽随 ODR 自动缩放）。*/
#define LSM6DS3_CTRL4_I2C_DISABLE  0x04u
#define LSM6DS3_CTRL4_BW_SCAL_ODR  0x80u   /* BW_SCAL_ODR 位 */
