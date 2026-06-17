// SPDX-License-Identifier: GPL-2.0
/*
 * 8311.c — ES8311 低功耗单声道音频编解码器 ALSA SoC 驱动
 *
 * 芯片简介：
 *   ES8311 是 Everest Semiconductor 推出的低功耗单声道音频 Codec，
 *   集成一路 DAC（播放）和一路 ADC（录音），支持 I2S/PCM 数字音频接口。
 *   在本项目 SW831 音频网关中，该文件作为参考驱动保留，实际对 ES8311
 *   的 I2C 寄存器读写操作由 driver/sw831_es8311_mgr.c 统一管理。
 *
 * 驱动架构（ALSA SoC 框架）：
 *   ALSA SoC（ASoC）将音频驱动分为三层：
 *     - Codec 驱动（本文件）: 描述 Codec 芯片的寄存器、控件、DAPM 路由
 *     - Platform 驱动: DMA 引擎等平台相关操作
 *     - Machine 驱动: 连接 Codec 和 Platform，描述板级音频拓扑
 *   本文件通过 I2C 总线挂载，注册为一个 ASoC Component，向上提供 DAI
 *   （Digital Audio Interface）和 Mixer 控件。
 *
 * 主要功能：
 *   1. 寄存器初始化序列（上电、时钟配置、PGA 默认值）
 *   2. I2S 音频格式协商（主/从模式、I2S/Left-Justified/DSP 格式）
 *   3. 位宽配置（16/20/24/32 bit）
 *   4. Mixer 控件导出（DAC 音量、ADC 音量、PGA 增益、ALC、DRC 等）
 *   5. DAPM（动态音频电源管理）Widget/Route 图
 *   6. 静音控制（含外部 PA 功放 GPIO 控制）
 *   7. AEC 回声消除回采通路配置
 *   8. 低功耗偏置管理（BIAS ON/PREPARE/STANDBY/OFF）
 *
 * 硬件接口：
 *   - 控制接口: I2C（地址 0x18，7位地址）
 *   - 音频接口: I2S / Left-Justified / DSP-A / DSP-B
 *   - 时钟: MCLK（主时钟），通常由 FPGA 或外部晶振提供
 *
 * 原始驱动来源:
 *   Copyright (C) 2018 Everest Semiconductor Co., Ltd
 *   Author: David Yang <yangxiaohua@everest-semi.com>
 *   Based on es8374.c by David Yang
 *
 * 在本项目中的角色：
 *   本文件是 ES8311 的"规格说明书"级参考实现。SW831 项目并未直接使用
 *   ASoC Machine 驱动框架，而是在 sw831_es8311_mgr.c 中直接调用 I2C
 *   接口读写 ES8311 寄存器，在 sw831_control.c 中手动创建 ALSA Mixer
 *   控件。因此本文件的核心价值在于：
 *     - 寄存器地址和位域定义的权威参考（见 8311.h）
 *     - 上电初始化序列的参考实现（es8311_regs_init）
 *     - 音量/PGA/ALC/DRC 的取值范围和 dB 映射关系
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */

#include <linux/clk.h>
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/delay.h>
#include <linux/of_gpio.h>
#include <linux/pm.h>
#include <linux/i2c.h>
#include <linux/slab.h>
#include <linux/regmap.h>
#include <linux/stddef.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/tlv.h>
#include <sound/soc.h>
#include <sound/initval.h>

#include "8311.h"

/* =========================  Codec 私有数据结构  ========================= */
/*
 * struct es8311_priv - ES8311 芯片实例的私有数据
 *
 * 每个 I2C 设备探测成功后分配一个实例，保存芯片运行时上下文。
 * 在本项目（SW831 音频网关）中，共有 10 个 ES8311 实例分别对应 10 个通道，
 * 它们并非各自独立的 I2C 设备，而是通过 FPGA I2C MUX 共享同一物理 I2C 总线。
 * 因此本项目实际不使用此结构体，而是在 sw831_audio_dev 中维护通道状态。
 */
struct es8311_priv {
	struct snd_soc_component *component; /* 指向所属 ASoC Component */
	struct clk *mclk_in;                 /* MCLK 主时钟句柄 */
	struct gpio_desc *spk_ctl_gpio;      /* 外部功放（PA）控制 GPIO */
	struct regmap *regmap;               /* I2C 寄存器映射 */
	/* 以下为设备树可选属性的缓存值: */
	int adc_pga_gain;                    /* ADC PGA 增益档位: 0~10, 每档 3dB */
	int adc_volume;                      /* ADC 数字音量: 0~255 */
	int dac_volume;                      /* DAC 数字音量: 0~255 */
	int aec_mode;                        /* AEC 回声消除模式: 0~7 */
	int delay_pa_drv_ms;                 /* PA 功放上电后延时 (ms), 等待稳定 */
};

/* =========================  TLV (Threshold-Level-Value) dB 映射表 ========================= */
/*
 * ALSA TLV 用于描述 Mixer 控件值的 dB 增益映射关系。
 * DECLARE_TLV_DB_SCALE(name, min, step, mute) 宏定义线性 dB 映射:
 *   - min:   控件值=0 时对应的 dB 值（单位: 0.01 dB）
 *   - step:  控件值每增加 1，dB 增加 step*0.01
 *   - mute:  true 表示控件值=0 时静音
 *
 * 例如 vdac_tlv: min=-9550, step=50, mute=true
 *   控件值 0 → -95.5 dB + 静音
 *   控件值 1 → -95.0 dB
 *   控件值 191(=0xBF) → 0 dB（单位增益）
 *   控件值 255 → +32 dB
 */

/* DAC 播放音量 dB 映射: -95.5dB ~ +32dB, 每步 0.5dB, 值=0 时静音 */
static const DECLARE_TLV_DB_SCALE(vdac_tlv,
				  -9550, 50, true);
/* ADC 录音音量 dB 映射: -95.5dB ~ +32dB, 每步 0.5dB, 值=0 时静音 */
static const DECLARE_TLV_DB_SCALE(vadc_tlv,
				  -9550, 50, true);
/* 模拟 MIC PGA 增益: 0dB ~ 30dB, 每步 3dB, 共 11 档 */
static const DECLARE_TLV_DB_SCALE(mic_pga_tlv,
				  0, 300, true);
/* ADC 数字缩放因子: 0dB ~ 42dB, 每步 6dB */
static const DECLARE_TLV_DB_SCALE(adc_scale_tlv,
				  0, 600, false);
/* ALC/DRC 窗口大小: 0~15, 每步意义由硬件定义 */
static const DECLARE_TLV_DB_SCALE(alc_winsize_tlv,
				  0, 25, false);
/* ALC/DRC 最大电平: -36dB ~ -6dB, 每步 2dB */
static const DECLARE_TLV_DB_SCALE(alc_maxlevel_tlv,
				  -3600, 200, false);
/* ALC/DRC 最小电平: -36dB ~ -6dB, 每步 2dB */
static const DECLARE_TLV_DB_SCALE(alc_minlevel_tlv,
				  -3600, 200, false);
/* ALC 噪声门阈值: -96dB ~ -6dB, 每步 6dB */
static const DECLARE_TLV_DB_SCALE(alc_noisegate_tlv,
				  -9600, 600, false);
/* ALC 噪声门窗口大小: 每步 42dB (硬件特殊编码) */
static const DECLARE_TLV_DB_SCALE(alc_noisegate_winsize_tlv,
				  4200, 4200, false);
/* ALC 自动静音时衰减值: 每步 42dB (硬件特殊编码) */
static const DECLARE_TLV_DB_SCALE(alc_automute_gain_tlv,
				  4200, 4200, false);
/* ADC/DAC 音量斜坡速率: 0~15, 每步见硬件手册 */
static const DECLARE_TLV_DB_SCALE(adc_ramprate_tlv,
				  0, 25, false);

/* =========================  ALSA 枚举控件文本定义 ========================= */
/*
 * 以下定义 SOC_ENUM 所需的文本数组和对应的枚举对象。
 * 每个 SOC_ENUM 对应一个可选择离散值的 Mixer 控件。
 */

/* DMIC（数字麦克风）触发极性选择 */
static const char *const dmic_type_txt[] = {
	"dmic at high level",   /* DMIC 在高电平时采样 */
	"dmic at low level"     /* DMIC 在低电平时采样 */
};
static const struct soc_enum dmic_type =
	SOC_ENUM_SINGLE(ES8311_ADC_REG15, 0, 1, dmic_type_txt);

/* ALC 自动静音模式 */
static const char *const automute_type_txt[] = {
	"automute disabled",
	"automute enable"
};
static const struct soc_enum alc_automute_type =
	SOC_ENUM_SINGLE(ES8311_ADC_REG18, 6, 1, automute_type_txt);

/* DAC DSM 静音方式 */
static const char *const dacdsm_mute_type_txt[] = {
	"mute to 8",  /* 静音时 DAC 输出拉到电平 8 */
	"mute to 7/9" /* 静音时 DAC 输出拉到电平 7 或 9 */
};
static const struct soc_enum dacdsm_mute_type =
	SOC_ENUM_SINGLE(ES8311_DAC_REG31, 7, 1, dacdsm_mute_type_txt);

/* AEC（回声消除）回采通路模式，共 7 种有效模式 */
static const char *const aec_type_txt[] = {
	"adc left, adc right",   /* 默认: ADC 左右声道分别回采 */
	"adc left, null right",  /* 只回采 ADC 左声道 */
	"null left, adc right",  /* 只回采 ADC 右声道 */
	"null left, null right", /* 不通过 AEC 回采 */
	"dac left, adc right",   /* DAC 左声道 + ADC 右声道混合 */
	"adc left, dac right",   /* ADC 左声道 + DAC 右声道混合 */
	"dac left, dac right",   /* DAC 左右声道 */
	"N/A"                    /* 保留 */
};
static const struct soc_enum aec_type =
	SOC_ENUM_SINGLE(ES8311_GPIO_REG44, 4, 7, aec_type_txt);

/* ADC 直连 DAC 测试模式（I2S 环回自测）*/
static const char *const adc2dac_sel_txt[] = {
	"disable",           /* 正常模式 */
	"adc data to dac",   /* ADC 输出直接路由到 DAC，用于环回测试 */
};
static const struct soc_enum adc2dac_sel =
	SOC_ENUM_SINGLE(ES8311_GPIO_REG44, 7, 1, adc2dac_sel_txt);

/* MCLK 主时钟来源选择 */
static const char *const mclk_sel_txt[] = {
	"from mclk pin",  /* 外部 MCLK 引脚（通常由 FPGA 或晶振提供）*/
	"from bclk",      /* 从 BCLK 恢复时钟 */
};
static const struct soc_enum mclk_src =
	SOC_ENUM_SINGLE(ES8311_CLK_MANAGER_REG01, 7, 1, mclk_sel_txt);

/* =========================  ALSA Mixer 控件数组 ========================= */
/*
 * es8311_snd_controls - Codec 暴露给用户态的所有 Mixer 控件
 *
 * 控件类型说明:
 *   SOC_SINGLE_TLV  : 整数滑块控件，带 dB 映射（使用上面的 TLV 表）
 *   SOC_SINGLE      : 整数滑块控件，原始值（无 dB 映射）
 *   SOC_ENUM        : 枚举选择控件（离散值，使用上面的 xxx_type 等对象）
 *
 * 这些控件注册后，用户可通过 amixer / alsamixer 操作，例如:
 *   amixer -c 7 sset 'DAC VOLUME' 191      # 设置播放音量为 0dB
 *   amixer -c 7 sset 'ALC ENABLE' on        # 开启 ALC
 *   amixer -c 7 sset 'MIC PGA GAIN' 5       # MIC PGA 增益 15dB
 */
static const struct snd_kcontrol_new es8311_snd_controls[] = {
	/* ===== 模拟前端 (PGA) & ADC 数字控制 ===== */
	SOC_SINGLE_TLV("MIC PGA GAIN", ES8311_SYSTEM_REG14,
		       0, 10, 0, mic_pga_tlv),
	SOC_SINGLE_TLV("ADC SCALE", ES8311_ADC_REG16,
		       0, 7, 0, adc_scale_tlv),
	SOC_ENUM("DMIC TYPE", dmic_type),
	SOC_SINGLE_TLV("ADC RAMP RATE", ES8311_ADC_REG15,
		       4, 15, 0, adc_ramprate_tlv),
	SOC_SINGLE("ADC SDP MUTE", ES8311_SDPOUT_REG0A, 6, 1, 0),
	SOC_SINGLE("ADC INVERTED", ES8311_ADC_REG16, 4, 1, 0),
	SOC_SINGLE("ADC SYNC", ES8311_ADC_REG16, 5, 1, 1),
	SOC_SINGLE("ADC RAM CLR", ES8311_ADC_REG16, 3, 1, 0),
	SOC_SINGLE_TLV("ADC VOLUME", ES8311_ADC_REG17,
		       0, 255, 0, vadc_tlv),

	/* ===== ALC (Automatic Level Control) 自动电平控制 ===== */
	SOC_SINGLE("ALC ENABLE", ES8311_ADC_REG18, 7, 1, 0),
	SOC_ENUM("ALC AUTOMUTE TYPE", alc_automute_type),
	SOC_SINGLE_TLV("ALC WIN SIZE", ES8311_ADC_REG18,
		       0, 15, 0, alc_winsize_tlv),
	SOC_SINGLE_TLV("ALC MAX LEVEL", ES8311_ADC_REG19,
		       4, 15, 0, alc_maxlevel_tlv),
	SOC_SINGLE_TLV("ALC MIN LEVEL", ES8311_ADC_REG19,
		       0, 15, 0, alc_minlevel_tlv),
	SOC_SINGLE_TLV("ALC AUTOMUTE WINSIZE", ES8311_ADC_REG1A,
		       4, 15, 0, alc_noisegate_winsize_tlv),
	SOC_SINGLE_TLV("ALC AUTOMUTE GATE THRESHOLD", ES8311_ADC_REG1A,
		       0, 15, 0, alc_noisegate_tlv),
	SOC_SINGLE_TLV("ALC AUTOMUTE VOLUME", ES8311_ADC_REG1B,
		       5, 7, 0, alc_automute_gain_tlv),

	/* ===== ADC 时钟 & 过采样 ===== */
	SOC_SINGLE("ADC FS MODE", ES8311_CLK_MANAGER_REG03, 6, 1, 0),
	SOC_SINGLE("ADC OSR", ES8311_CLK_MANAGER_REG03, 0, 63, 0),

	/* ===== DAC 数字控制 & 静音 ===== */
	SOC_SINGLE("DAC SDP MUTE", ES8311_SDPIN_REG09, 6, 1, 0),
	SOC_SINGLE("DAC DEM MUTE", ES8311_DAC_REG31, 5, 1, 0),
	SOC_SINGLE("DAC INVERT", ES8311_DAC_REG31, 4, 1, 0),
	SOC_SINGLE("DAC RAM CLR", ES8311_DAC_REG31, 3, 1, 0),
	SOC_ENUM("DAC DSM MUTE", dacdsm_mute_type),
	SOC_SINGLE("DAC OFFSET", ES8311_DAC_REG33, 0, 255, 0),
	SOC_SINGLE_TLV("DAC VOLUME", ES8311_DAC_REG32,
		       0, 255, 0, vdac_tlv),

	/* ===== DRC (Dynamic Range Compression) 动态范围压缩 ===== */
	SOC_SINGLE("DRC ENABLE", ES8311_DAC_REG34, 7, 1, 0),
	SOC_SINGLE_TLV("DRC WIN SIZE",	ES8311_DAC_REG34,
		       0, 15, 0, alc_winsize_tlv),
	SOC_SINGLE_TLV("DRC MAX LEVEL",	ES8311_DAC_REG35,
		       4, 15, 0, alc_maxlevel_tlv),
	SOC_SINGLE_TLV("DRC MIN LEVEL",	ES8311_DAC_REG35,
		       0, 15, 0, alc_minlevel_tlv),
	SOC_SINGLE_TLV("DAC RAMP RATE",	ES8311_DAC_REG37,
		       4, 15, 0, adc_ramprate_tlv),

	/* ===== DAC 时钟 & 过采样 ===== */
	SOC_SINGLE("DAC OSR", ES8311_CLK_MANAGER_REG04, 0, 127, 0),

	/* ===== AEC 回采 & 测试模式 ===== */
	SOC_ENUM("AEC MODE", aec_type),
	SOC_ENUM("ADC DATA TO DAC TEST MODE", adc2dac_sel),

	/* ===== 时钟极性 ===== */
	SOC_SINGLE("MCLK INVERT", ES8311_CLK_MANAGER_REG01, 6, 1, 0),
	SOC_SINGLE("BCLK INVERT", ES8311_CLK_MANAGER_REG06, 5, 1, 0),
	SOC_ENUM("MCLK SOURCE", mclk_src),
};

/* =========================  DAPM (动态音频电源管理) ========================= */
/*
 * DAPM (Dynamic Audio Power Management) 是 ASoC 框架的电源管理子系统。
 * 它通过描述 Codec 内部的音频通路（Widget + Route），在运行时自动检测
 * 哪些模块真正需要上电，从而最小化功耗。
 *
 * Widget 类型:
 *   - SND_SOC_DAPM_INPUT/OUTPUT: 外部引脚（连通到芯片引脚）
 *   - SND_SOC_DAPM_ADC/DAC:     ADC/DAC 转换器
 *   - SND_SOC_DAPM_PGA:         可编程增益放大器（中间节点）
 *   - SND_SOC_DAPM_MUX:         多路选择器
 *   - SND_SOC_DAPM_AIF_IN/OUT:  数字音频接口（I2S 输入/输出）
 *
 * Route 定义了 Widget 之间的连接关系，进而形成完整的有向音频图。
 * DAPM 核心遍历此图决定电源状态: 路径上有活动的音频流 → 上电，否则 → 下电。
 */

/* -------- DAPM MUX 定义 -------- */

/* DMIC（数字麦克风）使能/禁用 MUX */
static const char *const es8311_dmic_mux_txt[] = {
	"DMIC DISABLE",
	"DMIC ENABLE",
};
static const unsigned int es8311_dmic_mux_values[] = {
	0, 1
};
static const struct soc_enum es8311_dmic_mux_enum =
	SOC_VALUE_ENUM_SINGLE(ES8311_SYSTEM_REG14, 6, 1,
			      ARRAY_SIZE(es8311_dmic_mux_txt),
			      es8311_dmic_mux_txt,
			      es8311_dmic_mux_values);
static const struct snd_kcontrol_new es8311_dmic_mux_controls =
	SOC_DAPM_ENUM("DMIC ROUTE", es8311_dmic_mux_enum);

/* ADC 输出到 SDOUT 的数据来源 MUX */
static const char *const es8311_adc_sdp_mux_txt[] = {
	"FROM ADC OUT",     /* ADC 原始输出 */
	"FROM EQUALIZER",   /* 经过均衡器处理的输出 */
};
static const unsigned int es8311_adc_sdp_mux_values[] = {
	0, 1
};
static const struct soc_enum es8311_adc_sdp_mux_enum =
	SOC_VALUE_ENUM_SINGLE(ES8311_ADC_REG1C, 6, 1,
			      ARRAY_SIZE(es8311_adc_sdp_mux_txt),
			      es8311_adc_sdp_mux_txt,
			      es8311_adc_sdp_mux_values);
static const struct snd_kcontrol_new es8311_adc_sdp_mux_controls =
	SOC_DAPM_ENUM("ADC SDP ROUTE", es8311_adc_sdp_mux_enum);

/* DAC 数据来源 MUX (选择 I2S 左/右声道中的哪一路数据送入 DAC)
 * ES8311 是单声道 DAC，需要从 I2S 的两个声道中选择一个 */
static const char *const es8311_dac_data_mux_txt[] = {
	"SELECT SDP LEFT DATA",   /* 选取 I2S 左声道 */
	"SELECT SDP RIGHT DATA",  /* 选取 I2S 右声道 */
};
static const unsigned int es8311_dac_data_mux_values[] = {
	0, 1
};
static const struct soc_enum  es8311_dac_data_mux_enum =
	SOC_VALUE_ENUM_SINGLE(ES8311_SDPIN_REG09, 7, 1,
			      ARRAY_SIZE(es8311_dac_data_mux_txt),
			      es8311_dac_data_mux_txt,
			      es8311_dac_data_mux_values);
static const struct snd_kcontrol_new es8311_dac_data_mux_controls =
	SOC_DAPM_ENUM("DAC SDP ROUTE", es8311_dac_data_mux_enum);

/* -------- DAPM Widget 定义 -------- */
/*
 * 以下定义 ES8311 内部所有 DAPM Widget，构成音频链路的节点。
 * 每个 Widget 关联到一个寄存器位，DAPM 核心通过该位控制对应模块的上电/下电。
 */
static const struct snd_soc_dapm_widget es8311_dapm_widgets[] = {
	/* ===== 输入端 ===== */
	SND_SOC_DAPM_INPUT("DMIC"),    /* 数字麦克风输入引脚 */
	SND_SOC_DAPM_INPUT("AMIC"),    /* 模拟麦克风输入引脚 */

	/* 模拟 PGA: 控制模拟前端增益
	 * 关联寄存器 ES8311_SYSTEM_REG0E[6]，DAPM 自动控制其上下电 */
	SND_SOC_DAPM_PGA("INPUT PGA", ES8311_SYSTEM_REG0E,
			 6, 1, NULL, 0),

	/* 单声道 ADC
	 * 关联寄存器 ES8311_SYSTEM_REG0E[5] */
	SND_SOC_DAPM_ADC("MONO ADC", NULL, ES8311_SYSTEM_REG0E, 5, 1),

	/* DMIC MUX: 选择模拟/DMIC 输入路径 */
	SND_SOC_DAPM_MUX("DMIC MUX", SND_SOC_NOPM, 0, 0,
			 &es8311_dmic_mux_controls),

	/* SDOUT MUX: 选择 ADC 原始输出或均衡器输出 */
	SND_SOC_DAPM_MUX("SDP OUT MUX", SND_SOC_NOPM, 0, 0,
			 &es8311_adc_sdp_mux_controls),

	/* 数字音频接口输出（ADC -> I2S TX -> FPGA）*/
	SND_SOC_DAPM_AIF_OUT("I2S OUT", "I2S1 Capture",  1,
			     SND_SOC_NOPM, 0, 0),

	/* ===== 输出端 ===== */

	/* 数字音频接口输入（FPGA I2S TX -> DAC）*/
	SND_SOC_DAPM_AIF_IN("I2S IN", "I2S1 Playback", 0,
			    SND_SOC_NOPM, 0, 0),

	/* DAC 数据选择 MUX: 从 I2S 左/右声道选取数据 */
	SND_SOC_DAPM_MUX("DAC SDP SRC MUX", SND_SOC_NOPM, 0, 0,
			 &es8311_dac_data_mux_controls),

	/* 单声道 DAC */
	SND_SOC_DAPM_DAC("MONO DAC", NULL, SND_SOC_NOPM, 0, 0),

	/* 差分输出引脚（连接到外部功放或扬声器）*/
	SND_SOC_DAPM_OUTPUT("DIFFERENTIAL OUT"),
};

/* -------- DAPM Route 定义 -------- */
/*
 * 以下定义 Widget 之间的连接关系（有向边），构成完整的音频通路图。
 *
 * 录音通路: AMIC → INPUT PGA → MONO ADC → DMIC MUX → SDP OUT MUX → I2S OUT → FPGA
 *       或: DMIC → DMIC MUX(ENABLE) → SDP OUT MUX → I2S OUT → FPGA
 * 播放通路: I2S IN → DAC SDP SRC MUX → MONO DAC → DIFFERENTIAL OUT → 扬声器
 */
static const struct snd_soc_dapm_route es8311_dapm_routes[] = {
	/* ===== 录音通路 (Capture Path) ===== */
	{"INPUT PGA", NULL, "AMIC"},                  /* AMIC → 输入 PGA */
	{"MONO ADC", NULL, "INPUT PGA"},              /* PGA → ADC 转换 */
	{"DMIC MUX", "DMIC DISABLE", "MONO ADC"},     /* 模拟路径: ADC → DMIC MUX (禁用 DMIC) */
	{"DMIC MUX", "DMIC ENABLE", "DMIC"},          /* 数字路径: DMIC → DMIC MUX (使能 DMIC) */
	{"SDP OUT MUX", "FROM ADC OUT", "DMIC MUX"},  /* DMIC MUX → SDOUT MUX (原始) */
	{"SDP OUT MUX", "FROM EQUALIZER", "DMIC MUX"},/* DMIC MUX → SDOUT MUX (均衡后) */
	{"I2S OUT", NULL, "SDP OUT MUX"},             /* SDOUT MUX → I2S TX */

	/* ===== 播放通路 (Playback Path) ===== */
	{"DAC SDP SRC MUX", "SELECT SDP LEFT DATA", "I2S IN"},   /* I2S RX(左声道) → DAC MUX */
	{"DAC SDP SRC MUX", "SELECT SDP RIGHT DATA", "I2S IN"},  /* I2S RX(右声道) → DAC MUX */
	{"MONO DAC", NULL, "DAC SDP SRC MUX"},                    /* DAC MUX → DAC 转换 */
	{"DIFFERENTIAL OUT", NULL, "MONO DAC"},                   /* DAC → 差分输出 */
};

/* =========================  DAI (Digital Audio Interface) 操作 ========================= */
/*
 * DAI 操作函数实现了 Codec 作为 I2S 从设备的核心协议:
 *   - set_fmt:      I2S 格式协商（主/从、I2S/LJ/DSP、时钟极性）
 *   - hw_params:    位宽配置（16/20/24/32 bit）
 *   - startup:       开始使用时钟
 *   - shutdown:      停止使用时钟
 *   - mute:          静音/取消静音（含外部 PA 功放 GPIO 控制）
 *   - set_tristate:  三态控制（多 Codec 共享 I2S 总线时使用）
 */

/**
 * es8311_set_dai_fmt - 配置 I2S 数字音频接口格式
 * @codec_dai: DAI 对象
 * @fmt:       格式参数（由 ALSA 框架根据 Machine 驱动约定传入）
 *
 * 一次调用完成三项配置:
 *   1. 主/从模式 (REG00[6])
 *   2. I2S 数据格式: I2S / Left-Justified / DSP-A / DSP-B
 *   3. 时钟极性: BCLK & LRCLK 是否反相
 *
 * @return: 0 成功, -EINVAL 不支持的格式
 */
static int es8311_set_dai_fmt(struct snd_soc_dai *codec_dai, unsigned int fmt)
{
	struct snd_soc_component *component = codec_dai->component;
	u8 iface = 0;       /* REG00 的值 */
	u8 adciface = 0;    /* REG0A 的值 (ADC 侧 SDP 配置) */
	u8 daciface = 0;    /* REG09 的值 (DAC 侧 SDP 配置) */

	/* 先读出当前寄存器值，后续只修改对应位 */
	iface    = snd_soc_component_read(component, ES8311_RESET_REG00);
	adciface = snd_soc_component_read(component, ES8311_SDPOUT_REG0A);
	daciface = snd_soc_component_read(component, ES8311_SDPIN_REG09);

	/* --- 步骤 1: 设置主/从模式 ---
	 * ES8311 主模式: 自己产生 BCLK 和 LRCLK
	 * ES8311 从模式: 由 FPGA（作为 I2S Master）提供 BCLK 和 LRCLK
	 * 本项目 FPGA 作为 I2S Master，因此 ES8311 配置为 Slave 模式
	 */
	switch (fmt & SND_SOC_DAIFMT_MASTER_MASK) {
	case SND_SOC_DAIFMT_CBM_CFM: /* Codec = Master */
		iface |= 0x40;
		break;
	case SND_SOC_DAIFMT_CBS_CFS: /* Codec = Slave (本项目使用) */
		iface &= 0xBF;
		break;
	default:
		return -EINVAL;
	}
	snd_soc_component_write(component, ES8311_RESET_REG00, iface);

	/* --- 步骤 2: 设置 I2S 数据格式 ---
	 * 四种格式的区别在于 LRCLK 边沿与数据位的对齐方式:
	 *   I2S:           LRCLK 变化后的第 2 个 BCLK 开始数据
	 *   Left-Justified: LRCLK 变化后立即开始数据
	 *   DSP-A/DSP-B:   LRCLK 为帧同步脉冲（PCM 模式）
	 */
	switch (fmt & SND_SOC_DAIFMT_FORMAT_MASK) {
	case SND_SOC_DAIFMT_I2S:
		adciface &= 0xFC;
		daciface &= 0xFC;
		break;
	case SND_SOC_DAIFMT_LEFT_J:
		adciface &= 0xFC;
		daciface &= 0xFC;
		adciface |= 0x01;
		daciface |= 0x01;
		break;
	case SND_SOC_DAIFMT_DSP_A:
		adciface &= 0xDC;
		daciface &= 0xDC;
		adciface |= 0x03;
		daciface |= 0x03;
		break;
	case SND_SOC_DAIFMT_DSP_B:
		adciface &= 0xDC;
		daciface &= 0xDC;
		adciface |= 0x23;
		daciface |= 0x23;
		break;
	case SND_SOC_DAIFMT_RIGHT_J:
	default:
		return -EINVAL;
	}

	/* --- 步骤 3: 设置时钟极性 (I2S / Left-Justified 格式下) ---
	 * 重新读取 REG06（BCLK 配置寄存器）
	 * NB = Normal BCLK, IB = Inverted BCLK
	 * NF = Normal Frame (LRCLK), IF = Inverted Frame
	 */
	iface = snd_soc_component_read(component, ES8311_CLK_MANAGER_REG06);
	if (((fmt & SND_SOC_DAIFMT_FORMAT_MASK) == SND_SOC_DAIFMT_I2S) ||
	    ((fmt & SND_SOC_DAIFMT_FORMAT_MASK) == SND_SOC_DAIFMT_LEFT_J)) {

		switch (fmt & SND_SOC_DAIFMT_INV_MASK) {
		case SND_SOC_DAIFMT_NB_NF:   /* 正常 BCLK, 正常 LRCLK (最常用) */
			iface    &= 0xDF;
			adciface &= 0xDF;
			daciface &= 0xDF;
			break;
		case SND_SOC_DAIFMT_IB_IF:   /* 反相 BCLK, 反相 LRCLK */
			iface    |= 0x20;
			adciface |= 0x20;
			daciface |= 0x20;
			break;
		case SND_SOC_DAIFMT_IB_NF:   /* 反相 BCLK, 正常 LRCLK */
			iface    |= 0x20;
			adciface &= 0xDF;
			daciface &= 0xDF;
			break;
		case SND_SOC_DAIFMT_NB_IF:   /* 正常 BCLK, 反相 LRCLK */
			iface    &= 0xDF;
			adciface |= 0x20;
			daciface |= 0x20;
			break;
		default:
			return -EINVAL;
		}
	}

	/* 一次性写入三个寄存器 */
	snd_soc_component_write(component, ES8311_CLK_MANAGER_REG06, iface);
	snd_soc_component_write(component, ES8311_SDPOUT_REG0A, adciface);
	snd_soc_component_write(component, ES8311_SDPIN_REG09, daciface);

	return 0;
}

/**
 * es8311_pcm_startup - PCM 流开始时的回调
 * @substream: PCM 子流（播放或录音）
 * @dai:       DAI 对象
 *
 * 使能 MCLK 主时钟。在音频流打开时调用，确保 I2S 时钟可用。
 *
 * @return: 0 成功
 */
static int es8311_pcm_startup(struct snd_pcm_substream *substream,
			      struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	struct es8311_priv *es8311 = snd_soc_component_get_drvdata(component);

	clk_prepare_enable(es8311->mclk_in);

	return 0;
}

/**
 * es8311_pcm_shutdown - PCM 流结束时的回调
 * @substream: PCM 子流
 * @dai:       DAI 对象
 *
 * 关闭 MCLK 主时钟以节省功耗。
 */
static void es8311_pcm_shutdown(struct snd_pcm_substream *substream,
				struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	struct es8311_priv *es8311 = snd_soc_component_get_drvdata(component);

	clk_disable_unprepare(es8311->mclk_in);
}

/**
 * es8311_pcm_hw_params - 配置 PCM 硬件参数（主要是位宽）
 * @substream: PCM 子流
 * @params:    ALSA 层协商好的硬件参数
 * @dai:       DAI 对象
 *
 * 根据 ALSA 层协商的 PCM 格式（S16_LE/S20_3LE/S24_LE/S32_LE），
 * 配置 ES8311 的 I2S 数据位宽寄存器（SDPIN_REG09 或 SDPOUT_REG0A）。
 *
 * 注意: 播放和录音分别配置不同的寄存器。
 *
 * @return: 0 成功, -EINVAL 不支持的格式
 */
static int es8311_pcm_hw_params(struct snd_pcm_substream *substream,
				struct snd_pcm_hw_params *params,
				struct snd_soc_dai *dai)
{
	struct snd_soc_component *component = dai->component;
	u16 iface;

	if (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) {
		/* 播放方向: 配置 DAC SDP 输入接口 (REG09) */
		iface = snd_soc_component_read(component, ES8311_SDPIN_REG09) & 0xE3;
		switch (params_format(params)) {
		case SNDRV_PCM_FORMAT_S16_LE:
			iface |= 0x0c;  /* 16bit */
			break;
		case SNDRV_PCM_FORMAT_S20_3LE:
			iface |= 0x04;  /* 20bit */
			break;
		case SNDRV_PCM_FORMAT_S24_LE:
			/* 00 = 24bit (默认值，不需额外设置) */
			break;
		case SNDRV_PCM_FORMAT_S32_LE:
			iface |= 0x10;  /* 32bit */
			break;
		}
		snd_soc_component_write(component, ES8311_SDPIN_REG09, iface);
	} else {
		/* 录音方向: 配置 ADC SDP 输出接口 (REG0A) */
		iface = snd_soc_component_read(component, ES8311_SDPOUT_REG0A) & 0xE3;
		switch (params_format(params)) {
		case SNDRV_PCM_FORMAT_S16_LE:
			iface |= 0x0c;  /* 16bit */
			break;
		case SNDRV_PCM_FORMAT_S20_3LE:
			iface |= 0x04;  /* 20bit */
			break;
		case SNDRV_PCM_FORMAT_S24_LE:
			/* 00 = 24bit (默认值) */
			break;
		case SNDRV_PCM_FORMAT_S32_LE:
			iface |= 0x10;  /* 32bit */
			break;
		}
		snd_soc_component_write(component, ES8311_SDPOUT_REG0A, iface);
	}

	return 0;
}

/**
 * es8311_set_bias_level - 设置 Codec 偏置（电源）级别
 * @component: ASoC Component
 * @level:     目标偏置级别
 *
 * ASoC 电源管理状态机:
 *   BIAS_OFF     → 完全断电
 *   BIAS_STANDBY → 待机（最小功耗，保持寄存器值）
 *   BIAS_PREPARE → 准备播放/录音（时钟开启）
 *   BIAS_ON      → 正在播放/录音
 *
 * 核心逻辑:
 *   - 进入 PREPARE 时: 如果之前是 ON 状态，关闭时钟；否则开启时钟
 *   - 退出 ON 时: 回到 PREPARE，关闭时钟
 *
 * @return: 0 成功, 错误码失败
 */
static int es8311_set_bias_level(struct snd_soc_component *component,
				 enum snd_soc_bias_level level)
{
	struct es8311_priv *es8311 = snd_soc_component_get_drvdata(component);
	int ret;

	switch (level) {
	case SND_SOC_BIAS_ON:
		/* 进入完全工作状态，时钟已在 PREPARE 阶段开启 */
		break;
	case SND_SOC_BIAS_PREPARE:
		if (IS_ERR(es8311->mclk_in))
			break;

		if (snd_soc_component_get_bias_level(component) == SND_SOC_BIAS_ON) {
			/* 从 ON 退出 → 关闭时钟 */
			clk_disable_unprepare(es8311->mclk_in);
		} else {
			/* 从 STANDBY/OFF 进入 → 开启时钟 */
			ret = clk_prepare_enable(es8311->mclk_in);
			if (ret)
				return ret;
		}
		break;

	case SND_SOC_BIAS_STANDBY:
		break;

	case SND_SOC_BIAS_OFF:
		break;
	}
	return 0;
}

/**
 * es8311_set_tristate - 设置 I2S 数据引脚的三态模式
 * @dai:      DAI 对象
 * @tristate: 1=高阻态（断开 I2S 总线）, 0=正常输出
 *
 * 当多个 Codec 共享同一 I2S 总线时，未选中的 Codec 需要将其 SDOUT（ADC 数据输出）
 * 引脚设为高阻态，避免总线冲突。通过 CLK_MANAGER_REG07[5:4] 控制。
 *
 * 在本项目（SW831 音频网关）中，每个 ES8311 有独立的 I2S 连接（FPGA 内部
 * 10 路独立 I2S 接口），因此实际上不需要三态控制。
 *
 * @return: 0 成功
 */
static int es8311_set_tristate(struct snd_soc_dai *dai, int tristate)
{
	struct snd_soc_component *component = dai->component;

	if (tristate)
		snd_soc_component_update_bits(component, ES8311_CLK_MANAGER_REG07,
					      0x30, 0x30);
	else
		snd_soc_component_update_bits(component, ES8311_CLK_MANAGER_REG07,
					      0x30, 0x00);
	return 0;
}

/**
 * es8311_mute - 静音/取消静音控制
 * @dai:    DAI 对象
 * @mute:   1=静音, 0=取消静音
 * @stream: 流方向 (SNDRV_PCM_STREAM_PLAYBACK / CAPTURE)
 *
 * 静音操作同时做三件事:
 *   1. 关闭 DAC 输出 (SYSTEM_REG12 = 0x02)
 *   2. 使能 DAC 模拟静音 (DAC_REG31 bit[6:5] = 11)
 *   3. 关闭外部 PA 功放 GPIO（如果设备树中配置了 spk-ctl-gpios）
 *
 * 取消静音时:
 *   1. 先释放 DAC 模拟静音
 *   2. 再使能 DAC 输出
 *   3. 最后开启 PA 功放 GPIO，并等待 delay-pa-drv-ms 毫秒（功放稳定时间）
 *
 * 这个顺序很重要: 先 DAC 后 PA 避免上电瞬间的 pop 爆破音；
 * 先 PA 后 DAC 避免断电瞬间的 click 声。
 *
 * @return: 0 成功
 */
static int es8311_mute(struct snd_soc_dai *dai, int mute, int stream)
{
	struct snd_soc_component *component = dai->component;
	struct es8311_priv *es8311 = snd_soc_component_get_drvdata(component);

	if (mute) {
		/* 静音: DAC 输出 → 模拟静音 → PA 关 */
		snd_soc_component_write(component, ES8311_SYSTEM_REG12, 0x02);
		snd_soc_component_update_bits(component, ES8311_DAC_REG31, 0x60, 0x60);
		if (es8311->spk_ctl_gpio)
			gpiod_direction_output(es8311->spk_ctl_gpio, 0);
	} else {
		/* 取消静音: 释放模拟静音 → DAC 输出 → PA 开（延时等待）*/
		snd_soc_component_update_bits(component, ES8311_DAC_REG31, 0x60, 0x00);
		snd_soc_component_write(component, ES8311_SYSTEM_REG12, 0x00);
		if (es8311->spk_ctl_gpio) {
			gpiod_direction_output(es8311->spk_ctl_gpio, 1);
			/* 功放上电后需要稳定时间，避免 DC 偏移 */
			if (es8311->delay_pa_drv_ms)
				msleep(es8311->delay_pa_drv_ms);
		}
	}
	return 0;
}

/* =========================  DAI 能力声明 & DAI 驱动结构 ========================= */

/*
 * ES8311 支持的采样率范围: 8kHz ~ 96kHz
 * 本项目（SW831 音频网关）实际使用 44.1kHz 或 48kHz
 */
#define ES8311_RATES SNDRV_PCM_RATE_8000_96000
/*
 * ES8311 支持的 PCM 数据格式: S16_LE / S20_3LE / S24_LE / S32_LE
 * 本项目实际使用 S16_LE（16位有符号小端）
 */
#define ES8311_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S20_3LE |\
			SNDRV_PCM_FMTBIT_S24_LE | SNDRV_PCM_FMTBIT_S32_LE)

/* DAI 操作函数表，注册到 ALSA SoC 框架 */
static struct snd_soc_dai_ops es8311_ops = {
	.startup = es8311_pcm_startup,
	.shutdown = es8311_pcm_shutdown,
	.hw_params = es8311_pcm_hw_params,
	.set_fmt = es8311_set_dai_fmt,
	.mute_stream = es8311_mute,
	.set_tristate = es8311_set_tristate,
	.no_capture_mute = 1,  /* 录音方向不静音（soft mute 在 capture 上无意义）*/
};

/* DAI 驱动描述:
 *   - 播放: 支持 1~2 通道（ES8311 为单声道 DAC，但 I2S 接口支持双声道）
 *   - 录音: 支持 1~2 通道（ES8311 为单声道 ADC）
 *   - symmetric_rates = 1: 要求播放和录音使用相同采样率
 */
static struct snd_soc_dai_driver es8311_dai = {
	.name = "ES8311 HiFi",
	.playback = {
		.stream_name = "Playback",
		.channels_min = 1,
		.channels_max = 2,
		.rates = ES8311_RATES,
		.formats = ES8311_FORMATS,
	},
	.capture = {
		.stream_name = "Capture",
		.channels_min = 1,
		.channels_max = 2,
		.rates = ES8311_RATES,
		.formats = ES8311_FORMATS,
	},
	.ops = &es8311_ops,
	.symmetric_rates = 1,  /* 播放和录音必须同采样率 */
};

/* =========================  寄存器初始化序列 ========================= */
/**
 * es8311_regs_init - 执行 ES8311 上电寄存器初始化序列
 * @component: ASoC Component
 *
 * 这是 ES8311 上电的标准初始化流程，严格按照 Everest 原厂手册顺序:
 *   1. I2C 复位（REGFA: 0x01 → 延时20ms → 0x00）
 *   2. 系统复位（REG00 = 0x1F, GPIO REG45 = 0x00）
 *   3. 时钟树配置（REG01~REG05: MCLK 分频、ADC/DAC OSR=32x）
 *   4. 系统电源配置（REG0B~REG11: 全部数字模块上电）
 *   5. 主模式上电（REG00[7]=1, 延时20ms 等待 PLL 锁定）
 *   6. 模拟部分上电（REG0D=0x01, REG01=0x3F 全部时钟使能）
 *   7. ADC 高通滤波 & 均衡器旁路（REG1C=0x6A）
 *   8. 默认选择 Mic1p-Mic1n 输入通道（REG14 保留 bit[5:4]=01）
 *
 * 这个序列必须完整执行，否则可能导致:
 *   - 无音频输出/输入
 *   - I2S 时钟异常
 *   - 芯片 ID 读取出错
 *   - 寄存器写入无效
 *
 * @return: 0 成功
 */
static int es8311_regs_init(struct snd_soc_component *component)
{
	/* --- 步骤 1: I2C 软复位 ---
	 * REGFA[0]=1 触发 I2C 接口重新同步
	 * 必须延时 >= 20ms 等待内部数字电路稳定
	 */
	snd_soc_component_write(component, ES8311_I2C_REGFA, 0x01);
	msleep(20);
	snd_soc_component_write(component, ES8311_I2C_REGFA, 0x00);

	/* --- 步骤 2: 数字复位 ---
	 * REG00 = 0x1F: 复位所有数字模块（CSM、时钟管理、数字滤波器等）
	 * GP_REG45 = 0x00: GPIO 默认状态
	 */
	snd_soc_component_write(component, ES8311_RESET_REG00, 0x1F);
	snd_soc_component_write(component, ES8311_GP_REG45, 0x00);

	/* --- 步骤 3: ADC/DAC 时钟配置 ---
	 * REG01 = 0x30: MCLK 从外部引脚输入, 不反相, 时钟模块待使能
	 * REG02 = 0x00: MCLK 分频=0 (不分频), 倍频=0 (不倍频)
	 * REG03 = 0x10: ADC OSR=32x
	 * REG04 = 0x10: DAC OSR=32x
	 * REG05 = 0x00: ADC/DAC 分频=0
	 */
	snd_soc_component_write(component, ES8311_CLK_MANAGER_REG01, 0x30);
	snd_soc_component_write(component, ES8311_CLK_MANAGER_REG02, 0x00);
	snd_soc_component_write(component, ES8311_CLK_MANAGER_REG03, 0x10);
	snd_soc_component_write(component, ES8311_CLK_MANAGER_REG04, 0x10);
	snd_soc_component_write(component, ES8311_CLK_MANAGER_REG05, 0x00);

	/* --- 步骤 4: 系统电源 & 偏置配置 --- */
	snd_soc_component_write(component, ES8311_SYSTEM_REG0B, 0x00); /* 偏置电流默认值 */
	snd_soc_component_write(component, ES8311_SYSTEM_REG0C, 0x00); /* 模拟电源默认值 */
	snd_soc_component_write(component, ES8311_SYSTEM_REG10, 0x1F); /* 全部数字模块上电 */
	snd_soc_component_write(component, ES8311_SYSTEM_REG11, 0x7F); /* DAC/ADC 数字部分上电 */

	/* --- 步骤 5: 主模式上电 ---
	 * REG00[7]=1 → 进入 Master 模式, 延时 20ms 等待 PLL 锁定时钟
	 * 如果使用 Slave 模式，后面 es8311_set_dai_fmt() 会重新配置此位
	 */
	snd_soc_component_write(component, ES8311_RESET_REG00, 0x80);
	msleep(20);

	/* --- 步骤 6: 模拟部分上电 ---
	 * REG0D = 0x01: 使能模拟整体上电（逐步开启参考电压 → ADC → DAC）
	 * REG01 = 0x3F: 全部时钟使能（MCLK + ADC + DAC + Digital + I2S）
	 */
	snd_soc_component_write(component, ES8311_SYSTEM_REG0D, 0x01);
	snd_soc_component_write(component, ES8311_CLK_MANAGER_REG01, 0x3F);

	/* --- 步骤 7: ADC 高通滤波旁路均衡器 ---
	 * REG1C = 0x6A:
	 *   bit6=0: SDOUT 使用 ADC 原始输出（不经过均衡器）
	 *   HPF 使能 (bit4~bit1)
	 *   详情: 0110 1010
	 */
	snd_soc_component_write(component, ES8311_ADC_REG1C, 0x6A);

	/* --- 步骤 8: 默认选择 Mic1p-Mic1n 模拟输入通道 ---
	 * REG14 保留 bit[5:4]=01 → Mic1P-Mic1N
	 */
	snd_soc_component_update_bits(component, ES8311_SYSTEM_REG14,
				      0x30, 0x10);

	return 0;
}

/* =========================  ASoC Component 探测/注册 ========================= */
/**
 * es8311_probe - ASoC Component 探测回调
 * @component: ASoC Component
 *
 * 在 Codec 驱动与 Machine 驱动绑定后调用。
 * 执行:
 *   1. 调用 es8311_regs_init() 完成上电初始化
 *   2. 应用设备树中配置的可选属性（AEC 模式、PGA 增益、ADC/DAC 音量）
 *
 * @return: 0 成功
 */
static int es8311_probe(struct snd_soc_component *component)
{
	struct es8311_priv *es8311 = snd_soc_component_get_drvdata(component);

	es8311->component = component;
	es8311_regs_init(component);

	/* 应用设备树中的可选配置 */
	if (es8311->aec_mode)
		snd_soc_component_update_bits(component, ES8311_GPIO_REG44,
					      0x70, es8311->aec_mode << 4);
	if (es8311->adc_pga_gain)
		snd_soc_component_update_bits(component, ES8311_SYSTEM_REG14,
					      0x0f, es8311->adc_pga_gain);
	if (es8311->adc_volume)
		snd_soc_component_write(component, ES8311_ADC_REG17,
					es8311->adc_volume);
	if (es8311->dac_volume)
		snd_soc_component_write(component, ES8311_DAC_REG32,
					es8311->dac_volume);

	return 0;
}

/* ASoC Component 驱动结构:
 *   - probe:          组件探测时初始化寄存器
 *   - set_bias_level: 电源管理状态机
 *   - controls:       Mixer 控件数组
 *   - dapm_widgets:   DAPM 节点
 *   - dapm_routes:    DAPM 连接关系
 *   - use_pmdown_time: 使用统一的 pmdown 延时（避免播放结束时过早下电导致 click）
 *   - endianness:     1 = 小端
 */
static const struct snd_soc_component_driver soc_component_dev_es8311 = {
	.probe			= es8311_probe,
	.set_bias_level		= es8311_set_bias_level,
	.controls		= es8311_snd_controls,
	.num_controls		= ARRAY_SIZE(es8311_snd_controls),
	.dapm_widgets		= es8311_dapm_widgets,
	.num_dapm_widgets	= ARRAY_SIZE(es8311_dapm_widgets),
	.dapm_routes		= es8311_dapm_routes,
	.num_dapm_routes	= ARRAY_SIZE(es8311_dapm_routes),
	.use_pmdown_time	= 1,
	.endianness		= 1,
	.non_legacy_dai_naming	= 1,
};

/* =========================  I2C 接口层 ========================= */

/* regmap 配置: 8 位寄存器地址, 8 位数据, 使用 RBTREE 缓存 */
static struct regmap_config es8311_regmap = {
	.reg_bits = 8,
	.val_bits = 8,
	.max_register = ES8311_MAX_REGISTER,
	.cache_type = REGCACHE_RBTREE,
};

/**
 * es8311_parse_dt - 解析设备树中的 ES8311 节点属性
 * @client: I2C 客户端
 * @es8311: Codec 私有数据
 *
 * 从设备树 (/proc/device-tree/...) 中解析以下可选配置:
 *   - spk-ctl-gpios:       外部功放控制 GPIO
 *   - delay-pa-drv-ms:     PA 功放上电稳定延时
 *   - adc-pga-gain:        ADC 模拟 PGA 增益 (0~10, 每档 3dB)
 *   - adc-volume:          ADC 数字音量 (0~255)
 *   - dac-volume:          DAC 数字音量 (0~255)
 *   - aec-mode:            AEC 回采通路模式 (字符串枚举)
 *
 * 设备树示例:
 *   es8311: es8311@18 {
 *       compatible = "everest,es8311";
 *       reg = <0x18>;
 *       clocks = <&cru MCLK_I2S0_TX_OUT2IO>;
 *       clock-names = "mclk";
 *       adc-pga-gain = <0>;       // 0dB
 *       adc-volume = <0xbf>;      // 0dB
 *       dac-volume = <0xbf>;      // 0dB
 *       aec-mode = "dac left, adc right";
 *       spk-ctl-gpios = <&gpio2 5 GPIO_ACTIVE_HIGH>;
 *   };
 *
 * @return: 0 成功, -EINVAL 设备树节点不存在, 其他错误码
 */
static int es8311_parse_dt(struct i2c_client *client,
			   struct es8311_priv *es8311)
{
	struct device_node *np;
	const char *str;
	u32 v;
	int ret;

	np = client->dev.of_node;
	if (!np)
		return -EINVAL;

	/* --- 外部功放 GPIO ---
	 * spk-ctl-gpios: 控制外部 PA 功放的使能引脚
	 * 静音时拉低（关闭功放），取消静音时拉高（开启功放）
	 */
	es8311->delay_pa_drv_ms = 0;
	es8311->spk_ctl_gpio = devm_gpiod_get_optional(&client->dev, "spk-ctl",
			       GPIOD_OUT_LOW);
	if (!es8311->spk_ctl_gpio) {
		dev_info(&client->dev, "Don't need spk-ctl gpio\n");
	} else if (IS_ERR(es8311->spk_ctl_gpio)) {
		ret = PTR_ERR(es8311->spk_ctl_gpio);
		dev_err(&client->dev, "Unable to claim gpio spk-ctl\n");
		return ret;
	}
	/* PA 功放上电稳定延时: 功放开启后需要等待此毫秒数才能输出音频 */
	ret = of_property_read_s32(np, "delay-pa-drv-ms",
				   &es8311->delay_pa_drv_ms);
	if (ret < 0 && ret != -EINVAL) {
		dev_err(&client->dev,
			"Failed to read 'rockchip,delay-pa-drv-ms': %d\n",
			ret);
		return ret;
	}

	/* --- ADC PGA 增益: 0~10 (0dB~30dB, 步进 3dB) --- */
	es8311->adc_pga_gain = 0; /* 默认 0dB */
	if (!of_property_read_u32(np, "adc-pga-gain", &v)) {
		if (v >= 0 && v <= 10)
			es8311->adc_pga_gain = v;
		else
			dev_warn(&client->dev,
				 "adc-pga-gain (%d) is out of range\n", v);
	}

	/* --- ADC 数字音量: 0~255 (0x00=-95.5dB, 0xBF=0dB, 0xFF=+32dB) --- */
	es8311->adc_volume = 0; /* 默认 -95.5dB(静音)，由应用层设置期望值 */
	if (!of_property_read_u32(np, "adc-volume", &v)) {
		if (v >= 0 && v <= 0xff)
			es8311->adc_volume = v;
		else
			dev_warn(&client->dev,
				 "adc-volume (0x%02x) is out of range\n", v);
	}

	/* --- DAC 数字音量: 0~255 (0x00=-95.5dB, 0xBF=0dB, 0xFF=+32dB) --- */
	es8311->dac_volume = 0; /* 默认 -95.5dB(静音)，由应用层设置期望值 */
	if (!of_property_read_u32(np, "dac-volume", &v)) {
		if (v >= 0 && v <= 0xff)
			es8311->dac_volume = v;
		else
			dev_warn(&client->dev,
				 "dac-volume (0x%02x) is out of range\n", v);
	}

	/* --- AEC 回采模式: 通过字符串匹配枚举值 ---
	 * 例如: aec-mode = "dac left, adc right" → aec_mode = 4
	 */
	es8311->aec_mode = 0; /* 默认: ADC 左右声道 */
	if (!of_property_read_string(np, "aec-mode", &str)) {
		int i;

		for (i = 0; i < ARRAY_SIZE(aec_type_txt); i++) {
			if (strcmp(str, aec_type_txt[i]) == 0) {
				es8311->aec_mode = i;
				break;
			}
		}
	}

	return 0;
}

/**
 * es8311_i2c_probe - I2C 设备探测函数
 * @i2c_client: I2C 客户端
 * @id:         I2C 设备 ID
 *
 * 当内核在 I2C 总线上发现匹配的设备时调用。执行流程:
 *   1. 分配 es8311_priv 私有数据结构
 *   2. 初始化 I2C regmap（用于寄存器缓存和批量读写）
 *   3. 获取 MCLK 主时钟
 *   4. 解析设备树配置
 *   5. 注册为 ASoC Component + DAI
 *
 * @return: 0 成功, 负值失败
 */
static int es8311_i2c_probe(struct i2c_client *i2c_client,
			    const struct i2c_device_id *id)
{
	struct es8311_priv *es8311;
	struct regmap *regmap;
	int ret = 0;

	/* 分配私有数据 */
	es8311 = devm_kzalloc(&i2c_client->dev,
			      sizeof(*es8311), GFP_KERNEL);
	if (es8311 == NULL)
		return -ENOMEM;

	i2c_set_clientdata(i2c_client, es8311);

	/* 创建 regmap: 所有 I2C 寄存器读写通过 regmap 抽象层进行
	 * 支持缓存、批量读写等优化 */
	regmap = devm_regmap_init_i2c(i2c_client, &es8311_regmap);
	if (IS_ERR(regmap))
		return PTR_ERR(regmap);

	/* 获取 MCLK 主时钟 */
	es8311->mclk_in = devm_clk_get(&i2c_client->dev, "mclk");
	if (IS_ERR(es8311->mclk_in))
		return PTR_ERR(es8311->mclk_in);

	/* 解析设备树配置 */
	ret = es8311_parse_dt(i2c_client, es8311);
	if (ret < 0) {
		dev_err(&i2c_client->dev, "Parse DT failed: %d\n", ret);
		return ret;
	}

	/* 注册 ASoC Component: 包含 DAI、Controls、DAPM 等完整信息
	 * 成功后 ALSA 用户态即可通过声卡设备节点访问此 Codec */
	return devm_snd_soc_register_component(&i2c_client->dev,
					       &soc_component_dev_es8311,
					       &es8311_dai, 1);
}

/**
 * es8311_i2c_shutdown - I2C 设备关闭回调
 * @client: I2C 客户端
 *
 * 系统关机/重启前调用，执行 I2C 复位以确保干净的状态。
 * 否则下次启动时寄存器可能处于脏状态导致初始化失败。
 */
static void es8311_i2c_shutdown(struct i2c_client *client)
{
	struct es8311_priv *es8311 = (struct es8311_priv *)i2c_get_clientdata(client);

	/* 复位所有寄存器到默认值 */
	snd_soc_component_write(es8311->component, ES8311_I2C_REGFA, 0x01);
}

/* =========================  I2C 设备 ID 表 ========================= */
/*
 * I2C 设备匹配:
 *   - i2c_device_id: 传统 I2C 匹配（用于非设备树系统）
 *   - of_device_id:  设备树 compatible 字符串匹配（当前主流方式）
 */
static const struct i2c_device_id es8311_i2c_id[] = {
	{"es8311", 0 },
	{}
};
MODULE_DEVICE_TABLE(i2c, es8311_i2c_id);

static const struct of_device_id es8311_of_match[] = {
	{ .compatible = "everest,es8311", },
	{},
};
MODULE_DEVICE_TABLE(of, es8311_of_match);

/* I2C 驱动结构 */
static struct i2c_driver es8311_i2c_driver = {
	.driver = {
		.name		= "es8311",
		.of_match_table	= of_match_ptr(es8311_of_match),
	},
	.probe		= es8311_i2c_probe,
	.shutdown	= es8311_i2c_shutdown,
	.id_table	= es8311_i2c_id,
};

/* 注册 I2C 驱动: module_i2c_driver 封装了 module_init/module_exit */
module_i2c_driver(es8311_i2c_driver);

MODULE_DESCRIPTION("Everest Semi ES8311 ALSA SoC Codec Driver");
MODULE_AUTHOR("David Yang <yangxiaohua@everest-semi.com>");
MODULE_LICENSE("GPL");