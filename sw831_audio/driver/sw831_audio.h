/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sw831_audio.h - 申威831 PCIe音频驱动公共头文件
 *
 * 硬件拓扑概述：
 *   - 申威831 主处理器通过 PCIe 与 FPGA 连接，用于传输音频数据（DMA方式）。
 *   - 申威831 通过 USB -> CH634M USB HUB -> CH341F 芯片，提供 I2C 和 SPI 接口，用于配置 FPGA 内部的 I2C MUX 以及直接读写 ES8311 寄存器。
 *   - FPGA内部包含：
 *        * PCIe Endpoint 逻辑，提供 BAR0 空间映射的控制/状态寄存器。
 *        * DMA 控制器，作为 PCIe Master 读写 831 内存（音频数据）。
 *        * I2S 接口 x10，连接到 10 路 ES8311 音频编解码器（其中 0~4 为播放，5~9 为录音）。
 *        * I2C MUX，通过 SPI 命令切换物理 I2C 线连接到某一路 ES8311。
 *        * 中断控制器，支持播放/录音周期完成中断和增益变化中断。
 *
 * 驱动功能：
 *   - 为每个 ES8311 通道独立注册 ALSA PCM 设备（hw:X,0 到 hw:X,9）。
 *   - 为每个通道独立提供 Mixer 控件（播放音量：ChX Playback Volume；录音增益：ChX Capture Volume）。
 *   - 通过 CH341F 的 I2C 接口配置 ES8311 的音量寄存器。
 *   - 通过 CH341F 的 SPI 接口选择 FPGA 内部的 I2C MUX 通道。
 *   - 处理 FPGA 产生的中断：播放/录音周期完成（通知 ALSA 层），以及增益变化中断（读取 FPGA 通过 SPI 传来的增益值并配置 ES8311）。
 *
 * 增益接收方式选择（宏控制）：
 *   - 定义 GAIN_POLL_MODE 使用定时器轮询（通过SPI读取FPGA增益）
 *   - 未定义则使用PCIe中断（FPGA触发MSI中断通知增益变化）
 */

#ifndef _SW831_AUDIO_H
#define _SW831_AUDIO_H

#include <linux/pci.h>
#include <linux/interrupt.h>
#include <sound/core.h>
#include <sound/pcm.h>
#include <sound/pcm_params.h>
#include <sound/control.h>
#include <linux/i2c.h>
#include <linux/spi/spi.h>

#define GAIN_EVENT_MAX 16 /* 事件环形缓冲区大小 */
/* =========================  FPGA 寄存器映射 (PCIe BAR0)  ========================= */

/* 以下寄存器地址偏移均相对于 PCIe BAR0 基址，FPGA 设计时需与驱动一致。 */

/* ======================== DMA 控制寄存器 (BAR0) ======================== */
#define DMA_CFG_INIT_RST 0x00 /* RW: bit0 复位 DMA Engine */
#define DMA_CFG_STRT 0x04     /* RW: bit0=写开始, bit1=读开始 */
#define DMA_CFG_STRT_MWR BIT(0)
#define DMA_CFG_STRT_MRD BIT(1)

#define DMA_LAST_LENGTH  0x18   /* RW: 最后一包 TLP 的有效数据长度（DWORD 为单位），高 16 位为最后一包长度 */
#define DMA_TLP_COUNTER  0x1C   /* RW: TLP 包计数（高 16 位），若硬件需要可配置 
                                   TLP 是 Transaction Layer Packet，PCIe 里的“事务层包”。网络：大文件 -> 多个 TCP/IP 包
                                   PCIe：大块 DMA 数据 -> 多个 TLP 包*/
#define DMA_RADM_BYPASS_ERR 0x20 /* RO: bit0 radm_bypass 错误 */
#define DMA_DRP_DBI_ERR 0x20     /* RO: bit2 DBI 错误 */

#define DMA_CFG_MWR_EMERG 0x28 /* RW: bit0 写紧急 */
#define DMA_CFG_MRD_EMERG 0x28 /* RW: bit1 读紧急 */

#define DMA_FPGA_PRJ_VER 0x2C /* RO: 项目版本 {年16,月日8,版本8}? 实际32位 */
#define DMA_FPGA_FAMILY 0x34  /* RO: FPGA 型号 */

#define DMA_BYPASS_ATLP_NUM 0x3C /* RO: 一次中断收到的完成包个数 */
#define DMA_MWR_ATLP_CYCLE 0x48  /* RO: MWR 性能 */
#define DMA_MRD_ATLP_CYCLE 0x4C  /* RO: MRD 性能 */
#define DMA_MWR_ATLP_NUM 0x50    /* RO: MWR TLP 总数 */
#define DMA_MRD_ATLP_NUM 0x50    /* RO: MRD TLP 总数 */
#define DMA_USER_RX_NERR 0x58    /* RO: MRD TLP 错误个数 */
#define DMA_INT_STATUS 0x5C      /* RO: bit0=写完成, bit1=读完成, bit2=按键中断 */
#define DMA_INT_CLEAR 0x5C       /* WO: 写 1 清除对应位 */

/* DMA 读描述符 (Host -> FPGA) */
#define DMA_MRD_BASE 0x1000    /* WO: 读基地址 (32位) */
#define DMA_MRD_LEN 0x1004     /* WO: 读传输字节数 */
#define DMA_MRD_HEADER1 0x1008 /* WO: 读包头1 */
#define DMA_MRD_HEADER2 0x100C /* WO: 读包头2 */

/* DMA 写描述符 (FPGA -> Host) */
#define DMA_MWR_BASE 0x1800    /* WO: 写基地址 (32位) */
#define DMA_MWR_LEN 0x1804     /* WO: 写传输字节数 */
#define DMA_MWR_HEADER1 0x1808 /* WO: 写包头1 */
#define DMA_MWR_HEADER2 0x180C /* WO: 写包头2 */

/* 全局音频参数寄存器保留（仍用） */
#define FPGA_SAMPLE_RATE_REG 0x300/*采样率配置寄存器*/
#define FPGA_PERIOD_SIZE_REG 0x304 //period size 配置寄存器

/* 通道基址偏移（每个通道占 0x20 字节）*/
#define FPGA_CH_OFFSET(ch) ((ch) * 0x20)

/* 全局音频参数配置寄存器（所有通道共用） */
#define FPGA_SAMPLE_RATE_REG 0x300 /* 采样率 (Hz) */
#define FPGA_PERIOD_SIZE_REG 0x304 /* DMA周期大小（字节），达到该值触发周期完成中断 */

/* 每个通道的 DMA 缓冲区大小（256KB）*/
#define SW831_DMA_BUFFER_SIZE_PER_CH (256 * 1024)

/* =========================  ES8311 音频编解码器  ========================= */
#define ES8311_I2C_ADDR 0x18   /* 7位I2C地址 */
#define MAX_ES8311_CHANNELS 10 /* 总通道数 */
#define PLAYBACK_CHANNELS 5    /* 播放通道数量（0~4） */
#define CAPTURE_CHANNELS 5     /* 录音通道数量（5~9） */

/* ES8311 寄存器地址 */
#define ES8311_RESET_REG00 0x00       /* 软件复位寄存器：复位数字模块、状态机和时钟管理模块 */
#define ES8311_CLK_MANAGER_REG01 0x01 /* 时钟管理寄存器1：选择 MCLK 时钟源，使能 codec 时钟 */
#define ES8311_CLK_MANAGER_REG02 0x02 /* 时钟管理寄存器2：配置时钟分频和倍频 */
#define ES8311_CLK_MANAGER_REG03 0x03 /* 时钟管理寄存器3：配置 ADC 采样模式和过采样率 */
#define ES8311_CLK_MANAGER_REG04 0x04 /* 时钟管理寄存器4：配置 DAC 过采样率 */
#define ES8311_CLK_MANAGER_REG05 0x05 /* 时钟管理寄存器5：配置 ADC/DAC 时钟分频 */
#define ES8311_CLK_MANAGER_REG06 0x06 /* 时钟管理寄存器6：配置 BCLK 反相和分频 */
#define ES8311_CLK_MANAGER_REG07 0x07 /* 时钟管理寄存器7：配置三态输出和 LRCK 分频 */
#define ES8311_CLK_MANAGER_REG08 0x08 /* 时钟管理寄存器8：配置 LRCK 分频 */
#define ES8311_SDPIN_REG09 0x09       /* DAC 串行音频输入接口配置寄存器 */
#define ES8311_SDPOUT_REG0A 0x0A      /* ADC 串行音频输出接口配置寄存器 */

#define ES8311_SYSTEM_REG0B 0x0B      /* 系统控制寄存器0B */
#define ES8311_SYSTEM_REG0C 0x0C      /* 系统控制寄存器0C */
#define ES8311_SYSTEM_REG0D 0x0D      /* 系统电源控制寄存器0D：控制部分模块上电/掉电 */
#define ES8311_SYSTEM_REG0E 0x0E      /* 系统电源控制寄存器0E：控制部分模块上电/掉电 */
#define ES8311_SYSTEM_REG0F 0x0F      /* 低功耗控制寄存器 */
#define ES8311_SYSTEM_REG10 0x10      /* 系统控制寄存器10 */
#define ES8311_SYSTEM_REG11 0x11      /* 系统控制寄存器11 */
#define ES8311_SYSTEM_REG12 0x12      /* DAC 使能控制寄存器 */
#define ES8311_SYSTEM_REG13 0x13      /* 系统控制寄存器13 */
#define ES8311_SYSTEM_REG14 0x14      /* 输入选择和模拟 PGA 增益配置寄存器 */

#define ES8311_ADC_REG15 0x15         /* ADC 控制寄存器15：配置 ADC ramp rate 和数字麦克风检测 */
#define ES8311_ADC_REG16 0x16         /* ADC 控制寄存器16 */
#define ES8311_ADC_REG17 0x17         /* ADC 数字音量寄存器：录音音量/增益，取值 0~255 */
#define ES8311_ADC_REG18 0x18         /* ADC ALC 控制寄存器：使能 ALC 并配置窗口大小 */
#define ES8311_ADC_REG19 0x19         /* ADC ALC 最大电平配置寄存器 */
#define ES8311_ADC_REG1A 0x1A         /* ADC ALC 自动静音配置寄存器 */
#define ES8311_ADC_REG1B 0x1B         /* ADC 自动静音和高通滤波器配置寄存器1 */
#define ES8311_ADC_REG1C 0x1C         /* ADC 均衡器和高通滤波器配置寄存器2 */

#define ES8311_DAC_REG31 0x31         /* DAC 静音控制寄存器 */
#define ES8311_DAC_REG32 0x32         /* DAC 数字音量寄存器：播放音量，取值 0~255 */
#define ES8311_DAC_REG33 0x33         /* DAC 偏置/直流偏移配置寄存器 */
#define ES8311_DAC_REG34 0x34         /* DAC DRC 控制寄存器：使能 DRC 并配置窗口大小 */
#define ES8311_DAC_REG35 0x35         /* DAC DRC 最大/最小电平配置寄存器 */
#define ES8311_DAC_REG37 0x37         /* DAC ramp rate 配置寄存器 */

#define ES8311_GPIO_REG44 0x44        /* GPIO 和 DAC 到 ADC 回环测试配置寄存器 */
#define ES8311_GP_REG45 0x45          /* 通用控制寄存器 */
#define ES8311_I2C_REGFA 0xFA         /* I2C 时序调整和初始化相关寄存器 */
#define ES8311_CHD1_REGFD 0xFD        /* 芯片 ID 高字节寄存器，正常应读到 0x83 */
#define ES8311_CHD2_REGFE 0xFE        /* 芯片 ID 低字节寄存器，正常应读到 0x11 */
#define ES8311_CHVER_REGFF 0xFF       /* 芯片版本号寄存器 */

/* =========================  SPI 协议定义 (与 FPGA 通信) ========================= */
/* FPGA SPI 寄存器地址 */
#define FPGA_REG_VER_NUM 0x0000  /* 只读：版本号信息 */
#define FPGA_REG_VER_DATE 0x0005 /* 只读：版本发布日期 */
#define FPGA_REG_I2C_MUX 0x0010  /* 只写：I2C通道选择（写低4位，0~9）*/
#define FPGA_REG_GAIN 0x0015     /* 只读：增益（低8位=通道号，高8位=增益值）*/
#define FPGA_REG_RELAY 0x0020    /* 只写：继电器控制（通道选择,写低4位，0~9）*/

/* ======================== 增益接收方式选择 ======================== */
/* 取消下面一行的注释即可启用轮询模式，否则使用PCIe中断 */
/* #define GAIN_POLL_MODE */

/* 轮询间隔（毫秒）*/
#define GAIN_POLL_MS 10

/* =========================  私有数据结构  ========================= */

/* 每个 ES8311 通道的配置状态缓存（用于快速查询当前音量，避免频繁 I2C 读取）*/
struct es8311_device
{
    int channel;             /* 通道号 0~9 */
    unsigned int dac_volume; /* 当前 DAC 音量（仅播放通道有效）*/
    unsigned int adc_volume; /* 当前 ADC 音量（仅录音通道有效）*/
    bool initialized;        /* 该通道是否已成功初始化 */
};

struct sw831_gain_event
{
    u8 channel; /* 通道号 0~9 */
    u8 gain;    /* 增益值 0~255 */
};

/* 驱动主设备结构体，包含所有运行时上下文 */
struct sw831_audio_dev
{
    struct pci_dev *pdev;                             /* PCI 设备指针 */
    struct snd_card *card;                            /* ALSA 声卡对象 */
    struct snd_pcm *pcm_devices[MAX_ES8311_CHANNELS]; /* 每个通道一个 PCM 设备 */

    /* PCIe BAR 映射地址 */
    void __iomem *bar0; /* BAR0 映射地址（控制寄存器）*/
    void __iomem *bar1; /* BAR1（未使用，保留）*/

    /* 每个通道的 DMA 缓冲区（CPU 虚拟地址和物理地址）*/
    dma_addr_t dma_buffer_phys[MAX_ES8311_CHANNELS];
    void *dma_buffer_virt[MAX_ES8311_CHANNELS];
    size_t dma_buffer_size[MAX_ES8311_CHANNELS];

    int irq; /* 中断号（MSI 或 Legacy）*/

    /* 当前硬件参数（所有通道共用）*/
    unsigned int sample_rate; /* 采样率（Hz）*/
    unsigned int period_size; /* 周期大小（字节）*/

    /* DMA 运行状态标志（位掩码）*/
    unsigned long playback_running; /* 播放通道的运行位图，bit N 表示通道 N 正在播放 */
    unsigned long capture_running;  /* 录音通道的运行位图 */
    spinlock_t lock;                /* 保护上述标志和寄存器访问的自旋锁 */

    int current_playback_ch;      /* 当前正在播放的通道号，-1表示空闲 */
    int current_capture_ch;       /* 当前正在录音的通道号，-1表示空闲 */
    unsigned int playback_hw_ptr; /* 播放硬件指针（帧数），软件维护 */
    unsigned int capture_hw_ptr;  /* 录音硬件指针 */

    /* ES8311 管理 */
    struct es8311_device *es8311_devices[MAX_ES8311_CHANNELS];
    struct i2c_adapter *i2c_adapter; /* CH341F 提供的 I2C 适配器 */
    struct spi_device *spi_device;   /* CH341F 提供的 SPI 设备（用于选通 I2C MUX 和读取增益消息）*/

    /* 互斥锁用于保护 SPI 访问（因为 SPI 操作可能睡眠，且需要原子性）*/
    struct mutex spi_mutex;

#ifdef GAIN_POLL_MODE
    /* 轮询定时器相关 */
    struct timer_list gain_poll_timer;
    bool gain_poll_enabled;
#endif


    
    int irq_count;/* 中断计数，用于调试 DMA 传输 */
	
    /* 增益事件上报 */
    struct sw831_gain_event gain_events[GAIN_EVENT_MAX];
    int gain_event_head;        /* 生产者索引 */
    int gain_event_tail;        /* 消费者索引 */
    wait_queue_head_t gain_wq;  /* 等待队列 */
    spinlock_t gain_event_lock; /* 保护事件队列 */	

    struct file *serial_fp; /* 串口屏文件句柄 */

};

/* =========================  函数声明  ========================= */

/* ALSA PCM 初始化：为 10 个通道创建 PCM 设备，并注册 open/hw_params/trigger/pointer 等回调 */
int sw831_pcm_new(struct sw831_audio_dev *dev);

/* ALSA 控件初始化：创建各通道播放音量、录音增益、ALC/DRC 等 mixer 控件 */
int sw831_controls_init(struct sw831_audio_dev *dev);

/* ES8311 初始化：依次初始化所有 ES8311 通道，完成复位、ID 校验和默认寄存器配置 */
int sw831_es8311_init_all(struct sw831_audio_dev *dev);

/* 查找 CH341F 暴露出来的 I2C adapter 和 SPI device，供后续访问 ES8311/FPGA 使用 */
void sw831_find_i2c_spi(struct sw831_audio_dev *dev);

/* 设置指定播放通道的 DAC 数字音量，通常用于 Ch0~Ch4 */
int es8311_set_dac_volume(struct sw831_audio_dev *dev, int channel, unsigned int volume);

/* 设置指定录音通道的 ADC 数字音量/增益，通常用于 Ch5~Ch9 */
int es8311_set_adc_volume(struct sw831_audio_dev *dev, int channel, unsigned int volume);

/* 读取指定通道 ES8311 的一个寄存器；内部会先通过 FPGA I2C MUX 选通该通道 */
int es8311_read_reg(struct sw831_audio_dev *dev, int channel, u8 reg, u8 *value);

/* 校验指定通道 ES8311 芯片 ID，正常应读到 0x83 和 0x11 */
int es8311_verify_chip_id(struct sw831_audio_dev *dev, int channel);

/* 控制指定通道 ES8311 上电或掉电 */
int es8311_set_power(struct sw831_audio_dev *dev, int channel, bool on);

/* 控制指定通道 DAC 静音开关 */
int es8311_set_dac_mute(struct sw831_audio_dev *dev, int channel, bool mute);

/* 控制指定通道 ADC 静音开关 */
int es8311_set_adc_mute(struct sw831_audio_dev *dev, int channel, bool mute);

/* 通过 SPI 读取 FPGA 版本号寄存器，输出主版本号和次版本号 */
int sw831_read_fpga_ver_num(struct sw831_audio_dev *dev, u8 *major, u8 *minor);

/* 通过 SPI 读取 FPGA 构建日期寄存器，输出年、月、日 */
int sw831_read_fpga_ver_date(struct sw831_audio_dev *dev, int *year, int *month, int *day);

/* 通过 SPI 读取 FPGA 上报的增益事件，输出通道号和增益值 */
int sw831_read_fpga_gain(struct sw831_audio_dev *dev, u8 *channel, u8 *gain);

#if 0
/* 旧接口：按单个通道控制 FPGA 继电器，当前未使用 */
int sw831_control_fpga_relay(struct sw831_audio_dev *dev, int channel);
#else
/* 控制 FPGA 继电器掩码；relay_mask 的 bit 位对应各通道继电器状态 */
int sw831_control_fpga_relay(struct sw831_audio_dev *dev, u16 relay_mask);
#endif

/* 设置指定通道 ADC 模拟 PGA 增益档位 */
int es8311_set_adc_pga_gain(struct sw831_audio_dev *dev, int channel, unsigned int gain);

/* 使能或关闭指定通道 ADC ALC（自动电平控制） */
int es8311_set_alc_enable(struct sw831_audio_dev *dev, int channel, bool enable);

/* 设置指定通道 ADC ALC 最大电平 */
int es8311_set_alc_maxlevel(struct sw831_audio_dev *dev, int channel, unsigned int max);

/* 设置指定通道 ADC ALC 最小电平 */
int es8311_set_alc_minlevel(struct sw831_audio_dev *dev, int channel, unsigned int min);

/* 设置指定通道 ADC ALC 窗口大小 */
int es8311_set_alc_winsize(struct sw831_audio_dev *dev, int channel, unsigned int winsize);

/* 使能或关闭指定通道 DAC DRC（动态范围压缩） */
int es8311_set_drc_enable(struct sw831_audio_dev *dev, int channel, bool enable);

/* 设置指定通道 DAC DRC 窗口大小 */
int es8311_set_drc_winsize(struct sw831_audio_dev *dev, int channel, unsigned int winsize);

/* 设置指定通道 DAC DRC 最大电平 */
int es8311_set_drc_maxlevel(struct sw831_audio_dev *dev, int channel, unsigned int max);

/* 设置指定通道 DAC DRC 最小电平 */
int es8311_set_drc_minlevel(struct sw831_audio_dev *dev, int channel, unsigned int min);

/* 设置指定通道 ADC 音量变化斜率，避免增益突变导致爆音 */
int es8311_set_adc_ramprate(struct sw831_audio_dev *dev, int channel, unsigned int rate);

/* 探测并打开 DGUS 串口屏设备，初始化串口屏通信上下文 */
int sw831_probe_dgus_screen(struct sw831_audio_dev *dev);

/* 设置 DGUS 串口屏当前页面 */
int dgus_set_page(struct sw831_audio_dev *dev, u16 page_id);

/* 向 DGUS 串口屏指定 VP 地址写入 word 数据 */
int dgus_write_vp(struct sw831_audio_dev *dev, u16 addr, const u16 *data, unsigned int word_len);

/* 从 DGUS 串口屏指定 VP 地址读取 word 数据 */
int dgus_read_vp(struct sw831_audio_dev *dev, u16 addr, unsigned int word_len, u16 *buf);

/* 向 DGUS 串口屏指定 VP 地址写入字符串 */
int dgus_write_text(struct sw831_audio_dev *dev, u16 addr, const char *str);

/* 创建 /dev/sw831_screen 字符设备，供用户态测试串口屏 */
int sw831_screen_create_cdev(struct sw831_audio_dev *dev);

/* 销毁串口屏字符设备并释放相关资源 */
void sw831_screen_destroy_cdev(void);
#endif /* _SW831_AUDIO_H */
