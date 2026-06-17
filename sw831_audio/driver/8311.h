/* SPDX-License-Identifier: GPL-2.0 */
/*
 * 8311.h — ES8311 低功耗单声道音频编解码器寄存器定义
 *
 * 芯片简介：
 *   ES8311 是 Everest Semiconductor（顺芯）推出的低功耗单声道音频 Codec，
 *   支持播放（DAC）和录音（ADC）双向音频转换。在本项目（SW831 音频网关）中，
 *   每路 ES8311 通过 I2C 总线（地址 0x18）接入，由 FPGA 内部的 I2C MUX 选通，
 *   共连接 10 片（通道 0~4 播放，通道 5~9 录音）。
 *
 * 主要特性：
 *   - DAC: 24 位, 8~96 kHz, 支持 DRC（动态范围压缩）
 *   - ADC: 24 位, 8~96 kHz, 支持 ALC（自动电平控制）、PGA 可调增益
 *   - 音频接口: I2S / Left-Justified / DSP-A / DSP-B
 *   - 主/从模式可选（MCLK 由 FPGA 或外部晶振提供）
 *   - 内置 DMIC（数字麦克风）接口
 *   - 支持 AEC（回声消除）回采通路
 *
 * 寄存器地址范围: 0x00 ~ 0xFF（实际使用不连续，部分地址保留）
 *
 * 原始驱动来源:
 *   Everest Semiconductor ES8311 ALSA SoC Audio Codec Driver
 *   Copyright (C) 2018 Everest Semiconductor Co., Ltd
 *   Author: David Yang <yangxiaohua@everest-semi.com>
 *
 * 本文件基于原厂驱动头文件整理，补充了各位域说明，便于在本项目中维护。
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#ifndef _ES8311_H
#define _ES8311_H

/* =========================  ES8311 寄存器地址映射  ========================= */
/*
 * 寄存器命名规则：
 *   ES8311_<模块>_REG<地址十六进制>
 *
 * 模块缩写：
 *   CLK_MANAGER = 时钟管理模块
 *   SDPIN  = 串行数字音频输入接口 (Serial Digital Port IN, 即 DAC 侧 I2S 输入)
 *   SDPOUT = 串行数字音频输出接口 (Serial Digital Port OUT, 即 ADC 侧 I2S 输出)
 *   SYSTEM = 系统控制（电源、复位、参考电压等）
 *   ADC    = 模数转换器相关
 *   DAC    = 数模转换器相关
 *   GPIO   = 通用 IO / 测试模式
 *   I2C    = I2C 接口时序配置
 *   CHD    = 芯片 ID（Chip ID）
 *   CHVER  = 芯片版本号
 *
 * 读写属性: RO=只读, RW=可读写, WO=只写
 */

/* ==================== 寄存器 0x00: 复位 & 主从模式 ==================== */
#define ES8311_RESET_REG00              0x00
/*
 * Register 0x00 - Reset / Master-Slave Control
 *
 * [7]   CSM_ON:
 *       芯片状态机控制
 *       0 = CSM power down
 *       1 = CSM power on
 *
 * [6]   MSC:
 *       I2S/PCM 串行音频接口主从模式选择
 *       0 = Slave mode，BCLK/LRCK 由外部 SoC/FPGA 输入
 *       1 = Master mode，BCLK/LRCK 由 ES8311 输出
 *
 * [5:0] Reset control:
 *       芯片内部模块复位控制位，默认值为 0x1F。
 *       初始化时通常按照数据手册推荐时序写入，
 *       不建议随意单独改动这些 bit。
 */

/* ==================== 寄存器 0x01~0x08: 时钟管理模块 ==================== */
#define ES8311_CLK_MANAGER_REG01        0x01

/*
 * Register 0x01 - Clock Manager
 *
 * [7] MCLK_SEL:
 *     主时钟输入源选择
 *     0 = 使用 MCLK 引脚作为 codec 主时钟输入
 *     1 = 使用 BCLK 引脚作为 codec 主时钟输入
 *
 * [6] MCLK_INV:
 *     MCLK 输入反相控制
 *     0 = 正常 MCLK
 *     1 = MCLK 反相
 *
 * [5] MCLK_ON:
 *     MCLK 输入时钟使能
 *     0 = 关闭 MCLK 输入时钟
 *     1 = 打开 MCLK 输入时钟
 *
 * [4] BCLK_ON:
 *     串行音频接口 BCLK 时钟使能
 *     0 = 关闭 BCLK
 *     1 = 打开 BCLK
 *
 * [3] CLKADC_ON:
 *     ADC 数字时钟使能
 *     0 = 关闭 ADC 数字时钟
 *     1 = 打开 ADC 数字时钟
 *
 * [2] CLKDAC_ON:
 *     DAC 数字时钟使能
 *     0 = 关闭 DAC 数字时钟
 *     1 = 打开 DAC 数字时钟
 *
 * [1] ANACLKADC_ON:
 *     ADC 模拟时钟使能
 *     0 = 关闭 ADC 模拟时钟
 *     1 = 打开 ADC 模拟时钟
 *
 * [0] ANACLKDAC_ON:
 *     DAC 模拟时钟使能
 *     0 = 关闭 DAC 模拟时钟
 *     1 = 打开 DAC 模拟时钟
 */

#define ES8311_CLK_MANAGER_REG02        0x02
/*
 * [7:4] : MCLK 分频系数 (DIV_MCLK), MCLK 输入后先经此分频
 * [3:0] : MCLK 倍频系数 (MUL_MCLK), 分频后再经 PLL 倍频
 * 最终内部时钟 = MCLK / DIV_MCLK * MUL_MCLK
 */

#define ES8311_CLK_MANAGER_REG03        0x03
/*
 * [7]   : 保留
 * [6]   : ADC 采样模式 (0=普通模式, 1=高速模式 / FS_MODE)
 * [5:0] : ADC 过采样率 (OSR), 影响 ADC 信噪比和功耗
 *         典型值: 0x10 (32x OSR)
 */

#define ES8311_CLK_MANAGER_REG04        0x04
/*
 * [7]   : 保留
 * [6:0] : DAC 过采样率 (OSR)
 *         典型值: 0x10 (32x OSR)
 */

#define ES8311_CLK_MANAGER_REG05        0x05
/*
 * [7:4] : ADC 时钟分频系数
 * [3:0] : DAC 时钟分频系数
 */

#define ES8311_CLK_MANAGER_REG06        0x06
/*
 * [7]   : 保留
 * [6]   : 保留
 * [5]   : BCLK 反相 (0=正常, 1=反相)
 * [4:0] : BCLK & LRCLK 分频系数
 *         BCLK = MCLK_Internal / 分频系数
 *         LRCLK = BCLK / 64 (I2S 模式下)
 */

#define ES8311_CLK_MANAGER_REG07        0x07
/*
 * [7:6] : 保留
 * [5:4] : 三态输出控制 (Tri-State):
 *         bit5=SDOUT (ADC 数据输出) 三态, bit4=保留
 *         置 1 时对应引脚进入高阻态，用于多芯片共享 I2S 总线
 * [3:0] : LRCLK 分频系数（与 REG08 共同决定 LRCLK）
 */

#define ES8311_CLK_MANAGER_REG08        0x08
/*
 * [7:0] : LRCLK 分频系数低 8 位
 * LRCLK = BCLK / (REG07[3:0] << 8 | REG08)
 */

/* ==================== 寄存器 0x09~0x0A: 串行数字音频接口 (I2S) ==================== */
#define ES8311_SDPIN_REG09              0x09
/*
 * DAC 侧数字音频接口配置（FPGA -> ES8311，即播放方向）
 *
 * [7]   : DAC 数据来源选择 (0=左声道, 1=右声道)
 *         ES8311 是单声道 DAC，需从 I2S 的 L/R 通道中选择其一
 * [6]   : DAC 数字静音 (0=正常, 1=静音)
 * [5:4] : 音频数据位宽:
 *         00=24bit, 01=20bit, 10=16bit, 11=32bit
 * [3]   : 保留
 * [2]   : I2S 数据格式 LSB
 * [1:0] : I2S 数据格式 [1:0]（与 bit2 共同编码 DSP/I2S/Left-Justified/Right-Justified）
 */

#define ES8311_SDPOUT_REG0A             0x0A
/*
 * ADC 侧数字音频接口配置（ES8311 -> FPGA，即录音方向）
 *
 * [7]   : ADC 数据输出到 SDOUT 通道选择 (0=左声道数据, 1=均衡器输出数据)
 * [6]   : ADC 数字静音 (0=正常, 1=静音)
 * [5:4] : 音频数据位宽:
 *         00=24bit, 01=20bit, 10=16bit, 11=32bit
 * [3]   : 保留
 * [2:0] : I2S 数据格式
 */

/* ==================== 寄存器 0x0B~0x14: 系统控制（电源、复位、通道配置）==================== */
#define ES8311_SYSTEM_REG0B             0x0B
/*
 * 系统电源控制 1
 * [7:4] : 模拟参考电压微调
 * [3:0] : 内部偏置电流控制
 * 典型写入值: 0x00
 */

#define ES8311_SYSTEM_REG0C             0x0C
/*
 * 系统电源控制 2
 * [7:0] : 各模拟模块电源开关
 * 典型写入值: 0x00
 */

#define ES8311_SYSTEM_REG0D             0x0D
/*
 * 模拟模块上电控制
 * [7:4] : 保留
 * [3:0] : bit3=参考电压上电, bit2=ADC 模拟部分上电,
 *         bit1=DAC 模拟部分上电, bit0=整体模拟上电
 * 典型写入值: 0x01 (仅整体上电，后续逐步开启)
 */

#define ES8311_SYSTEM_REG0E             0x0E
/*
 * 功率模块控制
 * [7]   : LDO 使能
 * [6]   : PGA 输入使能 (INPUT PGA)
 * [5]   : ADC 使能 (MONO ADC)
 * [4]   : DAC 使能
 * [3:0] : 保留
 */

#define ES8311_SYSTEM_REG0F             0x0F
/*
 * 低功耗模式控制
 * [7:0] : 各模块低功耗使能位
 */

#define ES8311_SYSTEM_REG10             0x10
/*
 * 数字电源控制 1
 * [7:0] : 数字滤波器、I2S 接口等各子模块的电源开关
 * 典型写入值: 0x1F (所有数字模块上电)
 */

#define ES8311_SYSTEM_REG11             0x11
/*
 * 数字电源控制 2
 * [7:0] : DAC 数字部分、ADC 数字部分的电源控制
 * 典型写入值: 0x7F
 */

#define ES8311_SYSTEM_REG12             0x12
/*
 * DAC 使能 & 输出控制
 * [7:2] : 保留
 * [1]   : DAC 模拟输出使能
 * [0]   : 差分输出 PA（功放）使能
 */

#define ES8311_SYSTEM_REG13             0x13
/*
 * 模拟参考电压微调
 * [7:0] : 参考电压 trim 值，影响 ADC/DAC 的直流偏置
 */

#define ES8311_SYSTEM_REG14             0x14
/*
 * 输入通道 & PGA 增益控制
 * [7]   : 保留
 * [6]   : DMIC（数字麦克风）使能 (1=使能)
 * [5:4] : 模拟输入通道选择:
 *         00=Mic1P-Mic1N, 01=Mic2P-Mic2N,
 *         10=Mic1P-Mic1N + Mic2P-Mic2N 差分
 * [3:0] : 模拟 PGA 增益 (0~10 共 11 档, 每档 3dB)
 *         0=0dB, 1=3dB, 2=6dB, ..., 10=30dB
 */

/* ==================== 寄存器 0x15~0x1C: ADC 模块（录音相关）==================== */
#define ES8311_ADC_REG15                0x15
/*
 * ADC 斜坡速率 & DMIC 检测
 * [7:4] : ADC 音量斜坡速率 (Ramp Rate), 控制音量渐变速度
 *         0=最快, 15=最慢
 * [3:0] : DMIC 灵敏度 / 时钟检测阈值
 */

#define ES8311_ADC_REG16                0x16
/*
 * ADC 数字控制
 * [7:6] : 保留
 * [5]   : ADC 数据同步使能
 * [4]   : ADC 数据输出反相 (0=正常, 1=反相)
 * [3]   : ADC RAM 清除 (写 1 清零内部 FIFO)
 * [2:0] : ADC 数字缩放因子 (0~7=0dB, 其他值对应不同增益)
 */

#define ES8311_ADC_REG17                0x17
/*
 * ADC 数字音量控制（录音音量）
 * [7:0] : ADC 音量值 (0~255)
 *         0x00 = -95.5 dB（最小/静音）
 *         0xBF = 0 dB（单位增益）
 *         0xFF = +32 dB（最大增益）
 *         每步 0.5 dB
 */

#define ES8311_ADC_REG18                0x18
/*
 * ALC（自动电平控制）使能 & 窗口大小
 * [7]   : ALC 使能 (1=开启)
 * [6]   : ALC 自动静音模式 (Automute):
 *         0=仅静音, 1=自动静音（信号过低时自动切入）
 * [5:4] : ALC 自动静音阈值
 * [3:0] : ALC 窗口大小 (0~15):
 *         控制 ALC 响应的平均窗口，值越大响应越平缓
 */

#define ES8311_ADC_REG19                0x19
/*
 * ALC 电平限制
 * [7:4] : ALC 最大电平 (0~15, 对应 -36dB ~ -6dB, 每步 2dB)
 * [3:0] : ALC 最小电平 (0~15, 对应 -36dB ~ -6dB, 每步 2dB)
 * ALC 会将输入信号自动调整到此电平范围内
 */

#define ES8311_ADC_REG1A                0x1A
/*
 * ALC 自动静音配置 1
 * [7:4] : ALC 噪声门窗口大小 (0~15)
 * [3:0] : ALC 噪声门阈值 (0~15):
 *         当输入信号低于此阈值持续超过窗口时间，自动静音
 *         0=-96dB, 每一步 +6dB (0=-96dB, 1=-90dB, ..., 15=-6dB)
 */

#define ES8311_ADC_REG1B                0x1B
/*
 * ALC & ADC 高通滤波
 * [7:5] : ALC 自动静音时输出的衰减值 (0~7, 每步 4.2dB)
 * [4]   : ADC 高通滤波 S1 系数
 * [3:0] : ADC 高通滤波使能和截止频率
 */

#define ES8311_ADC_REG1C                0x1C
/*
 * ADC 均衡器 & 高通滤波 S2
 * [7]   : 保留
 * [6]   : ADC 数据输出到 SDOUT 的来源:
 *         0=ADC 原始输出, 1=均衡器输出
 * [5:4] : ADC 均衡器控制
 * [3:0] : ADC 高通滤波 S2 系数
 * 典型写入值: 0x6A (旁路 EQ, 使能 HPF)
 */

/* ==================== 寄存器 0x31~0x37: DAC 模块（播放相关）==================== */
#define ES8311_DAC_REG31                0x31
/*
 * DAC 静音 & 输出控制
 * [7]   : DAC DSM 静音模式:
 *         0=静音到 8 电平, 1=静音到 7/9 电平
 * [6:5] : DAC 模拟静音控制:
 *         bit6=差分输出静音, bit5=DEM 静音
 * [4]   : DAC 输出数据反相 (0=正常, 1=反相)
 * [3]   : DAC RAM 清除 (写 1 清零)
 * [2:0] : 保留
 * 静音状态推荐值: 0x60 (bit6|bit5 同时置位)
 */

#define ES8311_DAC_REG32                0x32
/*
 * DAC 数字音量控制（播放音量）
 * [7:0] : DAC 音量值 (0~255)
 *         0x00 = -95.5 dB（最小/静音）
 *         0xBF = 0 dB（单位增益）
 *         0xFF = +32 dB（最大增益）
 *         每步 0.5 dB
 */

#define ES8311_DAC_REG33                0x33
/*
 * DAC 直流偏移校准
 * [7:0] : 偏移值 (0~255), 用于消除 DAC 输出的直流偏置
 */

#define ES8311_DAC_REG34                0x34
/*
 * DRC（动态范围压缩）使能 & 窗口大小
 * [7]   : DRC 使能 (1=开启)
 * [6]   : 保留
 * [5:4] : DRC 噪声门配置
 * [3:0] : DRC 窗口大小 (0~15):
 *         控制 DRC 响应的平均窗口，值越大响应越平缓
 */

#define ES8311_DAC_REG35                0x35
/*
 * DRC 电平限制
 * [7:4] : DRC 最大电平 (0~15, 对应 -36dB ~ -6dB, 每步 2dB)
 * [3:0] : DRC 最小电平 (0~15, 对应 -36dB ~ -6dB, 每步 2dB)
 * DRC 会将输出信号自动压缩到此电平范围内
 */

#define ES8311_DAC_REG37                0x37
/*
 * DAC 音量斜坡速率
 * [7:4] : DAC 音量变化时的斜坡速率 (Ramp Rate)
 *         0=瞬时切换, 15=最慢（平滑过渡，避免 click/pop 噪声）
 * [3:0] : 保留
 */

/* ==================== 寄存器 0x44~0x45: GPIO & 测试模式 ==================== */
#define ES8311_GPIO_REG44               0x44
/*
 * AEC（回声消除）测试回采通路
 * [7]   : ADC 数据直连 DAC 测试模式 (0=关闭, 1=开启):
 *         开启后 ADC 输出直接路由到 DAC，用于 I2S 环回自测
 * [6:4] : AEC 回采模式选择 (0~7):
 *         0=ADC左+ADC右, 1=ADC左+空右, 2=空左+ADC右, 3=空左+空右,
 *         4=DAC左+ADC右, 5=ADC左+DAC右, 6=DAC左+DAC右, 7=N/A
 * [3:0] : GPIO 引脚功能配置
 */

#define ES8311_GP_REG45                 0x45
/*
 * 通用控制寄存器
 * [7:0] : 各 GPIO 引脚的方向和电平配置
 * 典型写入值: 0x00
 */

/* ==================== 寄存器 0xFA~0xFF: I2C 时序 & 芯片标识 ==================== */
#define ES8311_I2C_REGFA                0xFA
/*
 * I2C 接口时序 & 初始化控制
 * [7:1] : 保留
 * [0]   : I2C 重新同步 / 软件复位初始化控制:
 *         写 1=释放复位, 写 0=保持复位.
 *         上电时序要求: 先写 0x01 → 延时 20ms → 写 0x00
 */

#define ES8311_CHD1_REGFD               0xFD
/*
 * 芯片 ID 高字节（只读）
 * 预期值: 0x83
 * 与 CHD2 配合用于验证 I2C 通信正常及芯片型号正确
 */

#define ES8311_CHD2_REGFE               0xFE
/*
 * 芯片 ID 低字节（只读）
 * 预期值: 0x11
 * 完整芯片 ID: 0x8311
 * 本项目驱动中 es8311_verify_chip_id() 会读取这两个寄存器来确认芯片存在
 */

#define ES8311_CHVER_REGFF              0xFF
/*
 * 芯片版本号（只读）
 * [7:4] : 主版本号
 * [3:0] : 次版本号
 */

/* ==================== 寄存器地址上限 ==================== */
#define ES8311_MAX_REGISTER             0xFF

#endif /* _ES8311_H */