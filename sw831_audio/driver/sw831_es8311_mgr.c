/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sw831_es8311_mgr.c - ES8311 音频编解码器多路管理
 *
 * 功能：
 *   1. 通过 SPI 命令选择 FPGA 内部的 I2C MUX 通道（0~9）。
 *   2. 通过 I2C 读写 ES8311 寄存器（需要先选择通道）。
 *   3. 初始化所有 ES8311 通道：复位、配置时钟、设置默认音量、验证芯片 ID。
 *   4. 提供 es8311_set_dac_volume 和 es8311_set_adc_volume 接口供其他模块调用。
 *   5. 提供 SPI 读取增益消息的函数（用于中断处理的回调）。
 *
 * 注意：SPI 和 I2C 操作均通过 USB 转 SPI/I2C 芯片 CH341F 实现，驱动依赖 ch34x 或类似模块。
 */

#include <linux/i2c.h>
#include <linux/spi/spi.h>
#include <linux/delay.h>
#include "sw831_audio.h"

/*
 * SPI 通信协议定义（与 FPGA 约定）：
 * - 读操作：
 *   1. 发送 16 位命令字 cmd，其中 cmd[7:6] = 10 (二进制), cmd[5:0] = 要读取的 16 位数据个数（1~63）
 *   2. 发送 16 位寄存器地址（高字节在前）
 *   3. 接收指定个数的 16 位数据（每个 16 位数据高字节在前，连续两个字节）
 * - 写操作：
 *   1. 发送 16 位命令字 cmd，其中 cmd[7:6] = 01 (二进制), cmd[5:0] = 要写入的 16 位数据个数
 *   2. 发送 16 位寄存器地址
 *   3. 发送指定个数的 16 位数据
 */

/**
 * 构建读命令字
 * @param count: 要读取的 16 位数据个数（1~63）
 * @return 16 位命令字
 */
static inline u16 build_read_cmd(u8 count)
{
    return 0x80 | (count & 0x3F); // bit[7:6]=10, 低6位为 count
}

/**
 * 构建写命令字
 * @param count: 要写入的 16 位数据个数（1~63）
 * @return 16 位命令字
 */
static inline u16 build_write_cmd(u8 count)
{
    return 0x40 | (count & 0x3F); // bit[7:6]=01, 低6位为 count
}

/**
 * spi_write_reg16 - 向FPGA连续写入多个16位寄存器（小端字节序）
 * @dev: 设备结构体
 * @addr: 起始寄存器地址（16位）
 * @buf: 要写入的16位数据数组
 * @count: 要写入的16位数据个数（1~63）
 * 返回值：0成功，负数失败
 */
static int spi_write_reg16(struct sw831_audio_dev *dev, u16 addr, const u16 *buf, u8 count)
{
    u8 *tx_buf;
    int tx_len;
    int ret;
    int i;

    if (!dev->spi_device || !buf || count == 0 || count > 63)
        return -EINVAL;

    u16 cmd = build_write_cmd(count);
    tx_len = 4 + count * 2; // 命令字2字节 + 地址2字节 + 数据 count*2字节
    tx_buf = kmalloc(tx_len, GFP_KERNEL);
    if (!tx_buf)
        return -ENOMEM;

    /* 填充发送缓冲区（小端：低字节在前） */
    tx_buf[0] = (cmd >> 8) & 0xFF;  // 命令字高字节
    tx_buf[1] = cmd & 0xFF;         // 命令字低字节
    tx_buf[2] = (addr >> 8) & 0xFF; // 地址高字节
    tx_buf[3] = addr & 0xFF;        // 地址低字节
    for (i = 0; i < count; i++)
    {
        tx_buf[4 + 2 * i] = (buf[i] >> 8) & 0xFF; // 数据高字节
        tx_buf[4 + 2 * i + 1] = buf[i] & 0xFF;    // 数据低字节
    }

#if 0
    printk(KERN_INFO "SPI write TX: ");
    for (i = 0; i < tx_len; i++)
    {
        printk(KERN_INFO "0x%02X ", tx_buf[i]);
    }
    // printk(KERN_INFO "\n");
#endif

    mutex_lock(&dev->spi_mutex);
    ret = spi_write(dev->spi_device, tx_buf, tx_len);
    mutex_unlock(&dev->spi_mutex);

    kfree(tx_buf);
    return ret;
}

/**
 * spi_read_reg16 - 从FPGA连续读取多个16位寄存器（小端字节序）
 * @dev: 设备结构体
 * @addr: 起始寄存器地址（16位）
 * @buf: 输出缓冲区，存放读取到的16位数据
 * @count: 要读取的16位数据个数（1~63）
 * 返回值：0成功，负数失败
 */
static int spi_read_reg16(struct sw831_audio_dev *dev, u16 addr, u16 *buf, u8 count)
{
    u8 tx_buf[4];
    u8 *rx_buf = NULL;
    int ret;
    int i;

    if (!dev->spi_device || !buf || count == 0 || count > 63)
        return -EINVAL;

    u16 cmd = build_read_cmd(count);
    /* 发送命令字和地址（小端） */
    tx_buf[0] = (cmd >> 8) & 0xFF;
    tx_buf[1] = cmd & 0xFF;
    tx_buf[2] = (addr >> 8) & 0xFF;
    tx_buf[3] = addr & 0xFF;

#if 0
    printk(KERN_INFO "SPI read TX: ");
    for (i = 0; i < 6; i++)
    {
        printk(KERN_INFO "0x%02X ", tx_buf[i]);
    }
    // printk(KERN_INFO "\n");
#endif

    rx_buf = kmalloc(count * 2, GFP_KERNEL);
    if (!rx_buf)
        return -ENOMEM;

    mutex_lock(&dev->spi_mutex);
    ret = spi_write_then_read(dev->spi_device, tx_buf, 4, rx_buf, count * 2);
    mutex_unlock(&dev->spi_mutex);

#if 1
    printk(KERN_INFO "SPI read RX: ");
    for (i = 0; i < count * 2; i++)
    {
        printk(KERN_INFO "0x%02X ", rx_buf[i]);
    }
    // printk(KERN_INFO "\n");
#endif

    if (ret == 0)
    {
        for (i = 0; i < count; i++)
        {
            buf[i] = (rx_buf[2 * i] << 8) | rx_buf[2 * i + 1]; // 小端组合
        }
    }

    kfree(rx_buf);
    return ret;
}

/* 封装单寄存器读/写 */
static inline int spi_read_single_reg16(struct sw831_audio_dev *dev, u16 addr, u16 *val)
{
    return spi_read_reg16(dev, addr, val, 1);
}

static inline int spi_write_single_reg16(struct sw831_audio_dev *dev, u16 addr, u16 val)
{
    return spi_write_reg16(dev, addr, &val, 1);
}

/**
 * 解析版本号寄存器（地址 0x0000）
 * @param ver   原始 16 位值
 * @param maj   输出主版本号（高8位）
 * @param min   输出次版本号（低8位）
 */
static void __maybe_unused parse_version(uint16_t ver, uint8_t *maj, uint8_t *min)
{
#if 0
    *maj = (ver >> 8) & 0xFF;
    *min = ver & 0xFF;
#else
    *maj = (ver >> 4) & 0xF;
    *min = ver & 0xF;
#endif
}

/**
 * 解析日期寄存器（地址 0x0005）
 * 位域：bit0-4 日，bit5-8 月，bit9-15 年（偏移 2000）
 * @param date 原始 16 位值
 * @param y    输出年份（实际 = 2000 + 解析值）
 * @param m    输出月份（1-12）
 * @param d    输出日（1-31）
 */
static void __maybe_unused parse_date(uint16_t date, int *y, int *m, int *d)
{
#if 0
    *d = date & 0x001F;
    *m = (date >> 5) & 0x000F;
    *y = ((date >> 9) & 0x007F) + 2000;
#else
    *d = date & 0x00FF;
    *m = (date >> 8) & 0x000F;
    *y = ((date >> 12) & 0x00F) + 2020;
#endif
}

/**
 * sw831_read_fpga_version - 读取FPGA版本信息
 * @dev: 设备结构体
 * @major: 主版本号（高8位）
 * @minor: 次版本号（低8位）
 * 返回值：0成功，负数失败
 */
int sw831_read_fpga_ver_num(struct sw831_audio_dev *dev, u8 *major, u8 *minor)
{
    u16 version;
    int ret;

    ret = spi_read_reg16(dev, FPGA_REG_VER_NUM, &version, 1);
    if (ret < 0)
        return ret;

    /* 假设版本信息高8位主版本，低8位次版本，可根据实际调整 */
#if 0
    if (major)
        *major = (version >> 8) & 0xFF;
    if (minor)
        *minor = version & 0xFF;
#else
    if (major)
        *major = (version >> 4) & 0xF;
    if (minor)
        *minor = version & 0xF;
#endif
    return 0;
}

/**
 * fpga_read_date - 读取 FPGA 中的年月日信息
 * @dev: 设备结构体
 * @year: 输出年份（实际年份 = 基准年 + 读取值，基准为 2020）
 * @month: 输出月份 (1~12)
 * @day: 输出日期 (1~31)
 * 返回值：0成功，负数失败
 */
int sw831_read_fpga_ver_date(struct sw831_audio_dev *dev, int *year, int *month, int *day)
{
    u16 reg_val;
    int ret;

    ret = spi_read_reg16(dev, FPGA_REG_VER_DATE, &reg_val, 1);
    if (ret < 0)
        return ret;

    /* 解析位域 */
#if 0
    *day = reg_val & 0x001F;          /* bit0~bit4 */
    *month = (reg_val >> 5) & 0x000F; /* bit5~bit8 */
    *year = (reg_val >> 9) & 0x007F + 2020;  /* bit9~bit15 */
#else
    *day = reg_val & 0x00FF;              /* bit0~bit7 */
    *month = (reg_val >> 8) & 0x000F;     /* bit8~bit11 */
    *year = ((reg_val >> 12) & 0xF) + 2020; /* bit12~bit15 */
#endif

    /* 检查值的有效性 */
    if (*day < 1 || *day > 31 || *month < 1 || *month > 12)
        dev_warn(&dev->pdev->dev, "Invalid date: %04d-%02d-%02d\n",
                 *year, *month, *day);

    return 0;
}

/**
 * sw831_read_fpga_gain - 读取FPGA上报的增益值
 * @dev: 设备结构体
 * @channel: 输出通道号（0~9）
 * @gain: 输出增益值（0~255）
 * 返回值：0成功，负数失败
 *
 * 说明：寄存器0x0015低8位为通道号，高8位为增益值。
 */
int sw831_read_fpga_gain(struct sw831_audio_dev *dev, u8 *channel, u8 *gain)
{
    u16 data;
    int ret;

    ret = spi_read_reg16(dev, FPGA_REG_GAIN, &data, 1);
    if (ret < 0)
        return ret;

    *channel = (data >> 8) & 0xFF; // 高8位
    *gain = data & 0xFF;     // 低8位
    return 0;
}

#if 0
/**
 * sw831_control_fpga_relay - 控制10路继电器
 * @dev: 设备结构体
 * @channel: 通道号（0~9）
 * 返回值：0成功，负数失败
 */
int sw831_control_fpga_relay(struct sw831_audio_dev *dev, int channel)
{
    if (channel < 0 || channel >= MAX_ES8311_CHANNELS)
        return -EINVAL;

    u16 val = (u16)(channel & 0x0F);   // 写入低4位
    return spi_write_reg16(dev, FPGA_REG_RELAY, &val, 1);
}
#else
/**
 * fpga_control_relay - 控制 10 路继电器（掩码方式）
 * @dev: 设备结构体
 * @relay_mask: 10 位掩码，bit0~bit9 对应通道0~9的继电器（1 表示闭合/导通）
 * 返回值：0成功，负数失败
 */
int sw831_control_fpga_relay(struct sw831_audio_dev *dev, u16 relay_mask)
{
    /* 寄存器低10位有效 */
    u16 val = relay_mask & 0x03FF;
    return spi_write_reg16(dev, FPGA_REG_RELAY, &val, 1);
}
#endif

/*
 * 通过 SPI 向 FPGA 发送命令，切换 I2C MUX 到指定通道。
 * @dev: 设备结构体
 * @channel: 通道号（0~9）
 * 返回值：0成功，负数失败
 */
static int sw831_select_i2c_channel(struct sw831_audio_dev *dev, int channel)
{
    if (channel < 0 || channel >= MAX_ES8311_CHANNELS)
        return -EINVAL;
    u16 val = (u16)(channel & 0x0F); // 写入低4位
    return spi_write_reg16(dev, FPGA_REG_I2C_MUX, &val, 1);
}

/*
 * 向指定通道的 ES8311 写寄存器（内部函数）
 * 先选择通道，再通过 I2C 发送写命令。
 */
static int es8311_write_reg(struct sw831_audio_dev *dev, int channel, u8 reg, u8 value)
{
    struct i2c_msg msg;
    u8 buf[2];
    int ret;

    if (!dev->i2c_adapter)
        return -ENODEV;

    ret = sw831_select_i2c_channel(dev, channel);
    if (ret < 0)
        return ret;

    buf[0] = reg;
    buf[1] = value;
    msg.addr = ES8311_I2C_ADDR;
    msg.flags = 0;
    msg.len = 2;
    msg.buf = buf;

    ret = i2c_transfer(dev->i2c_adapter, &msg, 1);
    if (ret < 0)
    {
        dev_err(&dev->pdev->dev,
                "I2C write failed: ch%d, reg=0x%02x, val=0x%02x\n",
                channel, reg, value);
        return ret;
    }
    return 0;
}

/*
 * 读 ES8311 寄存器（用于调试和芯片 ID 验证）
 */
int es8311_read_reg(struct sw831_audio_dev *dev, int channel, u8 reg, u8 *value)
{
    struct i2c_msg msgs[2];
    u8 buf[1];
    int ret;

    if (!dev->i2c_adapter || !value)
        return -ENODEV;

    ret = sw831_select_i2c_channel(dev, channel);
    if (ret < 0)
        return ret;

    msgs[0].addr = ES8311_I2C_ADDR;
    msgs[0].flags = 0;
    msgs[0].len = 1;
    msgs[0].buf = &reg;
    msgs[1].addr = ES8311_I2C_ADDR;
    msgs[1].flags = I2C_M_RD;
    msgs[1].len = 1;
    msgs[1].buf = buf;

    ret = i2c_transfer(dev->i2c_adapter, msgs, 2);
    if (ret < 0)
    {
        dev_err(&dev->pdev->dev,
                "I2C read failed: ch%d, reg=0x%02x\n", channel, reg);
        return ret;
    }
    *value = buf[0];
    return 0;
}

/*
 * 验证 ES8311 芯片 ID（应读出 0x83、0x11）
 */
int es8311_verify_chip_id(struct sw831_audio_dev *dev, int channel)
{
    u8 id1, id2;
    if (es8311_read_reg(dev, channel, ES8311_CHD1_REGFD, &id1) < 0)
        return -EIO;
    if (es8311_read_reg(dev, channel, ES8311_CHD2_REGFE, &id2) < 0)
        return -EIO;

#if 1
    printk(KERN_INFO "es8311 id: 0x%02X 0x%02X ", id1, id2);
#endif

    if (id1 == 0x83 && id2 == 0x11)
    {
        dev_info(&dev->pdev->dev, "ES8311 detected on channel %d\n", channel);
        return 0;
    }
    dev_err(&dev->pdev->dev, "Wrong ID on channel %d: 0x%02x%02x\n", channel, id1, id2);
    return -ENODEV;
}

/**
 * es8311_set_power - 控制 ES8311 电源状态（符合官方手册）
 * @dev: 设备结构体
 * @channel: 通道号
 * @on: true 上电，false 下电
 * 返回值：0成功，负数失败
 *
 * 说明：使用官方定义的电源寄存器：
 *   - 0x0D: 模拟部分下电控制
 *   - 0x0E: PGA/ADC 调制器下电
 *   - 0x12: DAC 下电及参考使能
 */
int es8311_set_power(struct sw831_audio_dev *dev, int channel, bool on)
{
    u8 reg0d, reg0e, reg12;
    int ret;

    /* 读取三个电源控制寄存器 */
    ret = es8311_read_reg(dev, channel, ES8311_SYSTEM_REG0D, &reg0d);
    if (ret < 0) return ret;
    ret = es8311_read_reg(dev, channel, ES8311_SYSTEM_REG0E, &reg0e);
    if (ret < 0) return ret;
    ret = es8311_read_reg(dev, channel, ES8311_SYSTEM_REG12, &reg12);
    if (ret < 0) return ret;

    if (on) {
        /* 上电：清除下电位 (写0) */
        reg0d &= ~0xFC;   /* bit7-2: PDN_ANA, PDN_IBIASGEN, PDN_ADCBIASGEN, PDN_ADCVERFGEN, PDN_DACVREFGEN */
        reg0e &= ~0x60;   /* bit6: PDN_PGA, bit5: PDN_MOD */
        reg12 &= ~0x02;   /* bit1: PDN_DAC */
        /* 使能参考电压 */
        reg0d |= 0x04;    /* bit2: PDN_VREF = 1 (enable) */
        reg12 |= 0x01;    /* bit0: ENREFR = 1 (enable DAC reference) */
    } else {
        /* 下电：设置下电位 (写1) */
        reg0d |= 0xFC;
        reg0e |= 0x60;
        reg12 |= 0x02;
        /* 关闭参考电压 */
        reg0d &= ~0x04;
        reg12 &= ~0x01;
    }

    /* 写回寄存器 */
    ret = es8311_write_reg(dev, channel, ES8311_SYSTEM_REG0D, reg0d);
    if (ret < 0) return ret;
    ret = es8311_write_reg(dev, channel, ES8311_SYSTEM_REG0E, reg0e);
    if (ret < 0) return ret;
    return es8311_write_reg(dev, channel, ES8311_SYSTEM_REG12, reg12);
}
EXPORT_SYMBOL_GPL(es8311_set_power);

/*
 * 设置指定通道的 DAC 音量（播放）
 */
int es8311_set_dac_volume(struct sw831_audio_dev *dev, int channel, unsigned int volume)
{
    if (channel < 0 || channel >= MAX_ES8311_CHANNELS)
        return -EINVAL;
    if (volume > 255)
        volume = 255;
    int ret = es8311_write_reg(dev, channel, ES8311_DAC_REG32, (u8)volume);
    if (ret == 0 && dev->es8311_devices[channel])
        dev->es8311_devices[channel]->dac_volume = volume;
    return ret;
}

/*
 * 设置指定通道的 ADC 音量（录音）
 */
int es8311_set_adc_volume(struct sw831_audio_dev *dev, int channel, unsigned int volume)
{
    if (channel < 0 || channel >= MAX_ES8311_CHANNELS)
        return -EINVAL;
    if (volume > 255)
        volume = 255;
    int ret = es8311_write_reg(dev, channel, ES8311_ADC_REG17, (u8)volume);
    if (ret == 0 && dev->es8311_devices[channel])
        dev->es8311_devices[channel]->adc_volume = volume;
    return ret;
}

/**
 * es8311_set_dac_mute - DAC 数字静音（使用寄存器 0x31 bit6）
 * @dev: 设备结构体
 * @channel: 通道号
 * @mute: true 静音, false 解除静音
 */
int es8311_set_dac_mute(struct sw831_audio_dev *dev, int channel, bool mute)
{
    u8 reg31;
    int ret = es8311_read_reg(dev, channel, ES8311_DAC_REG31, &reg31);
    if (ret < 0)
        return ret;
    if (mute)
        reg31 |= 0x40;   /* DAC_DSMMUTE = 1 */
    else
        reg31 &= ~0x40;
    return es8311_write_reg(dev, channel, ES8311_DAC_REG31, reg31);
}
EXPORT_SYMBOL_GPL(es8311_set_dac_mute);

/**
 * es8311_set_adc_mute - ADC 静音（通过设置音量为 0 实现）
 * @dev: 设备结构体
 * @channel: 通道号
 * @mute: true 静音, false 恢复原音量
 *
 * 注意：需要保存原音量值，简单实现中可扩展 dev->es8311_devices[channel]->adc_volume
 */
int es8311_set_adc_mute(struct sw831_audio_dev *dev, int channel, bool mute)
{
    if (mute) {
        /* 静音：写 0x00 到 ADC 音量寄存器 */
        return es8311_write_reg(dev, channel, ES8311_ADC_REG17, 0x00);
    } else {
        /* 恢复音量：使用缓存的值 */
        u8 vol = dev->es8311_devices[channel] ? dev->es8311_devices[channel]->adc_volume : 0xBF;
        return es8311_write_reg(dev, channel, ES8311_ADC_REG17, vol);
    }
}
EXPORT_SYMBOL_GPL(es8311_set_adc_mute);

/**
 * es8311_update_bits - 更新寄存器指定掩码位
 * @dev: 设备结构体
 * @channel: 通道号
 * @reg: 寄存器地址
 * @mask: 需要修改的位掩码
 * @val: 新值（已对齐到掩码位）
 * 返回值：0成功，负数失败
 */
static int es8311_update_bits(struct sw831_audio_dev *dev, int channel,
                              u8 reg, u8 mask, u8 val)
{
    u8 old, new;
    int ret = es8311_read_reg(dev, channel, reg, &old);
    if (ret < 0)
        return ret;
    new = (old & ~mask) | (val & mask);
    if (new == old)
        return 0;
    return es8311_write_reg(dev, channel, reg, new);
}

/* 设置 ADC 模拟增益（PGA）0~10 对应 0dB~30dB */
int es8311_set_adc_pga_gain(struct sw831_audio_dev *dev, int channel, unsigned int gain)
{
    if (channel < 0 || channel >= MAX_ES8311_CHANNELS)
        return -EINVAL;
    if (gain > 10)
        gain = 10;
    return es8311_update_bits(dev, channel, ES8311_SYSTEM_REG14, 0x0F, gain);
}

/* 设置 ALC 使能 */
int es8311_set_alc_enable(struct sw831_audio_dev *dev, int channel, bool enable)
{
    return es8311_update_bits(dev, channel, ES8311_ADC_REG18, 0x80, enable ? 0x80 : 0x00);
}

/* 设置 ALC 最大/最小电平（0~15）*/
int es8311_set_alc_maxlevel(struct sw831_audio_dev *dev, int channel, unsigned int max)
{
    if (max > 15)
        max = 15;
    return es8311_update_bits(dev, channel, ES8311_ADC_REG19, 0xF0, max << 4);
}
int es8311_set_alc_minlevel(struct sw831_audio_dev *dev, int channel, unsigned int min)
{
    if (min > 15)
        min = 15;
    return es8311_update_bits(dev, channel, ES8311_ADC_REG19, 0x0F, min);
}

int es8311_set_alc_winsize(struct sw831_audio_dev *dev, int channel, unsigned int winsize)
{
    if (winsize > 63)
        winsize = 63;
    return es8311_update_bits(dev, channel, ES8311_ADC_REG18, 0x3F, winsize);
}
EXPORT_SYMBOL_GPL(es8311_set_alc_winsize);

/* 设置 DRC 使能 */
int es8311_set_drc_enable(struct sw831_audio_dev *dev, int channel, bool enable)
{
    return es8311_update_bits(dev, channel, ES8311_DAC_REG34, 0x80, enable ? 0x80 : 0x00);
}

int es8311_set_drc_winsize(struct sw831_audio_dev *dev, int channel, unsigned int winsize)
{
    if (winsize > 127)
        winsize = 127;
    return es8311_update_bits(dev, channel, ES8311_DAC_REG34, 0x7F, winsize);
}
EXPORT_SYMBOL_GPL(es8311_set_drc_winsize);

int es8311_set_drc_maxlevel(struct sw831_audio_dev *dev, int channel, unsigned int max)
{
    if (max > 15)
        max = 15;
    return es8311_update_bits(dev, channel, ES8311_DAC_REG35, 0xF0, max << 4);
}
EXPORT_SYMBOL_GPL(es8311_set_drc_maxlevel);

int es8311_set_drc_minlevel(struct sw831_audio_dev *dev, int channel, unsigned int min)
{
    if (min > 15)
        min = 15;
    return es8311_update_bits(dev, channel, ES8311_DAC_REG35, 0x0F, min);
}
EXPORT_SYMBOL_GPL(es8311_set_drc_minlevel);

int es8311_set_adc_ramprate(struct sw831_audio_dev *dev, int channel, unsigned int rate)
{
    if (rate > 15)
        rate = 15;
    return es8311_update_bits(dev, channel, ES8311_ADC_REG15, 0xF0, rate << 4);
}
EXPORT_SYMBOL_GPL(es8311_set_adc_ramprate);

/*
 * 查找 CH341F 提供的 SPI 设备（通过总线号和片选号）
 * 重试多次，因为设备可能注册稍晚。
 */
static struct spi_device *find_spi_device_by_cs(int bus_num, int chip_select)
{
    struct spi_master *master = spi_busnum_to_master(bus_num);
    if (!master)
        return NULL;
    char name[32];
    snprintf(name, sizeof(name), "spi%d.%d", bus_num, chip_select);
    struct device *dev = bus_find_device_by_name(&spi_bus_type, NULL, name);
    struct spi_device *spi = dev ? to_spi_device(dev) : NULL;
    put_device(&master->dev);
    if (spi)
        put_device(&spi->dev); /* 调用者需要 get_device */
    return spi;
}

/*
 * 查找 CH341F 提供的 I2C 适配器和 SPI 设备（在 probe 中调用）
 * I2C 适配器通过遍历总线号匹配 "ch341" 名称找到。
 * SPI 设备通过预设总线号 0 片选 0 查找（可根据需要修改）。
 */
void sw831_find_i2c_spi(struct sw831_audio_dev *dev)
{
    int i;
    /* 查找 I2C 适配器 */
    for (i = 0; i < 12; i++)
    {
        struct i2c_adapter *adap = i2c_get_adapter(i);
        if (adap && strstr(adap->name, "ch34x"))
        {
            dev->i2c_adapter = adap;
            dev_info(&dev->pdev->dev, "Found I2C adapter: %s\n", adap->name);
            break;
        }
        i2c_put_adapter(adap);
    }
    /* 查找 SPI 设备（重试 5 次）*/
    int retry = 5;
    while (retry--)
    {
        dev->spi_device = find_spi_device_by_cs(0, 0);
        if (dev->spi_device)
        {
            get_device(&dev->spi_device->dev);
            dev_info(&dev->pdev->dev, "Found SPI device %s\n",
                     dev_name(&dev->spi_device->dev));
#if 0 // 不需要设置 mode，默认就是模式0，CH341芯片的SPI接口默认且仅支持硬件模式0
            /* 设置 SPI 模式为模式3 (CPOL=1, CPHA=1) */
            dev->spi_device->mode = SPI_MODE_3; // 或直接 SPI_CPOL | SPI_CPHA
            dev->spi_device->bits_per_word = 8; // 保持8位
            if (spi_setup(dev->spi_device) < 0)
                dev_err(&dev->pdev->dev, "Failed to set SPI mode3\n");
            else
                dev_info(&dev->pdev->dev, "SPI mode3 set successfully\n");
#endif
            break;
        }
        msleep(100);
    }
    if (!dev->spi_device)
        dev_warn(&dev->pdev->dev, "SPI device not found, I2C MUX will fail\n");
}

#if 0
/*
 * 初始化所有 ES8311 通道
 * 复位 -> 时钟配置 -> 默认音量 -> 上电使能
 */
int sw831_es8311_init_all(struct sw831_audio_dev *dev)
{
    int i, success = 0;
    for (i = 0; i < MAX_ES8311_CHANNELS; i++)
    {
        dev->es8311_devices[i] = kzalloc(sizeof(struct es8311_device), GFP_KERNEL);
        if (!dev->es8311_devices[i])
            continue;
        dev->es8311_devices[i]->channel = i;
        if (es8311_verify_chip_id(dev, i) < 0)
        {
            kfree(dev->es8311_devices[i]);
            dev->es8311_devices[i] = NULL;
            continue;
        }
        /* 1. 软复位 */
        es8311_write_reg(dev, i, ES8311_I2C_REGFA, 0x01);
        msleep(20);
        es8311_write_reg(dev, i, ES8311_I2C_REGFA, 0x00);
        /* 2. 复位数字部分 */
        es8311_write_reg(dev, i, ES8311_RESET_REG00, 0x1F);
        es8311_write_reg(dev, i, ES8311_GP_REG45, 0x00);
        /* 3. 配置时钟（假设 MCLK=12.288MHz，48kHz，256*fs）*/
        es8311_write_reg(dev, i, ES8311_CLK_MANAGER_REG01, 0x30);
        es8311_write_reg(dev, i, ES8311_CLK_MANAGER_REG02, 0x00);
        es8311_write_reg(dev, i, ES8311_CLK_MANAGER_REG03, 0x10);
        es8311_write_reg(dev, i, ES8311_CLK_MANAGER_REG04, 0x10);
        es8311_write_reg(dev, i, ES8311_CLK_MANAGER_REG05, 0x00);
        /* 4. 系统上电 */
        es8311_write_reg(dev, i, ES8311_SYSTEM_REG0B, 0x00);
        es8311_write_reg(dev, i, ES8311_SYSTEM_REG0C, 0x00);
        es8311_write_reg(dev, i, ES8311_SYSTEM_REG10, 0x1F);
        es8311_write_reg(dev, i, ES8311_SYSTEM_REG11, 0x7F);
        /* 5. 芯片从模式启动 */
        es8311_write_reg(dev, i, ES8311_RESET_REG00, 0x80);
        msleep(20);
        /* 6. 模拟部分上电 */
        es8311_write_reg(dev, i, ES8311_SYSTEM_REG0D, 0x01);
        es8311_write_reg(dev, i, ES8311_CLK_MANAGER_REG01, 0x3F);
        /* 7. 配置 ADC 高通滤波器和均衡器旁路 */
        es8311_write_reg(dev, i, ES8311_ADC_REG1C, 0x6A);
        /* 8. 选择 MIC1 输入（默认差分）*/
        es8311_update_bits(dev, i, ES8311_SYSTEM_REG14, 0x30, 0x10);
        /* ---- 原有默认音量设置 默认音量 0dB (191)---- */
        if (i < PLAYBACK_CHANNELS)
        {
            es8311_set_dac_volume(dev, i, 191);
            dev->es8311_devices[i]->dac_volume = 191;
        }
        else
        {
            es8311_set_adc_volume(dev, i, 191);
            dev->es8311_devices[i]->adc_volume = 191;
        }
        /* 初始下电（等待音频流开始）*/
        es8311_set_power(dev, i, false);
        dev->es8311_devices[i]->initialized = true;
        success++;
    }
    dev_info(&dev->pdev->dev, "Initialized %d/%d ES8311 channels\n",
             success, MAX_ES8311_CHANNELS);
    return success ? 0 : -ENODEV;
}
#else
/**
 * es8311_hw_init - 执行 ES8311 硬件初始化（参考V520 8311.c代码）
 * @dev: 设备结构体
 * @channel: 通道号
 * 返回值：0成功，负数失败
 */
static int es8311_hw_init(struct sw831_audio_dev *dev, int channel)
{
    /* 1. 软复位 */
    es8311_write_reg(dev, channel, ES8311_I2C_REGFA, 0x01);
    msleep(20);
    es8311_write_reg(dev, channel, ES8311_I2C_REGFA, 0x00);

    /* 2. 数字复位 */
    es8311_write_reg(dev, channel, ES8311_RESET_REG00, 0x1F);
    es8311_write_reg(dev, channel, ES8311_GP_REG45, 0x00);

    /* 3. 时钟配置（假定 MCLK=12.288MHz, 48kHz, 256fs）*/
    es8311_write_reg(dev, channel, ES8311_CLK_MANAGER_REG01, 0x30);
    es8311_write_reg(dev, channel, ES8311_CLK_MANAGER_REG02, 0x00);
    es8311_write_reg(dev, channel, ES8311_CLK_MANAGER_REG03, 0x10);
    es8311_write_reg(dev, channel, ES8311_CLK_MANAGER_REG04, 0x10);
    es8311_write_reg(dev, channel, ES8311_CLK_MANAGER_REG05, 0x00);

    /* 4. 系统上电顺序 */
    es8311_write_reg(dev, channel, ES8311_SYSTEM_REG0B, 0x00);
    es8311_write_reg(dev, channel, ES8311_SYSTEM_REG0C, 0x00);
    es8311_write_reg(dev, channel, ES8311_SYSTEM_REG10, 0x1F);
    es8311_write_reg(dev, channel, ES8311_SYSTEM_REG11, 0x7F);

    /* 5. 从模式启动 */
    es8311_write_reg(dev, channel, ES8311_RESET_REG00, 0x80);
    msleep(20);

    /* 6. 模拟上电 */
    es8311_write_reg(dev, channel, ES8311_SYSTEM_REG0D, 0x01);
    es8311_write_reg(dev, channel, ES8311_CLK_MANAGER_REG01, 0x3F);
    es8311_write_reg(dev, channel, ES8311_ADC_REG1C, 0x6A);
    es8311_update_bits(dev, channel, ES8311_SYSTEM_REG14, 0x30, 0x10); /* 选择 MIC1 输入 */

    /* 7. 默认音量 0dB (191) */
    es8311_write_reg(dev, channel, ES8311_ADC_REG17, 0xBF);
    es8311_write_reg(dev, channel, ES8311_DAC_REG32, 0xBF);

    return 0;
}

int sw831_es8311_init_all(struct sw831_audio_dev *dev)
{
    int i, success = 0;
    for (i = 0; i < MAX_ES8311_CHANNELS; i++) {
        dev->es8311_devices[i] = kzalloc(sizeof(struct es8311_device), GFP_KERNEL);
        if (!dev->es8311_devices[i])
            continue;
        dev->es8311_devices[i]->channel = i;
        if (es8311_verify_chip_id(dev, i) < 0) {
            kfree(dev->es8311_devices[i]);
            dev->es8311_devices[i] = NULL;
            continue;
        }
        /* 执行官方初始化序列 */
        es8311_hw_init(dev, i);
        /* 设置默认音量缓存 */
        if (i < PLAYBACK_CHANNELS) {
            dev->es8311_devices[i]->dac_volume = 191;
            dev->es8311_devices[i]->adc_volume = 191;
        } else {
            dev->es8311_devices[i]->dac_volume = 191;
            dev->es8311_devices[i]->adc_volume = 191;
        }
        /* 初始下电（等待音频流开始）*/
        es8311_set_power(dev, i, false);
        dev->es8311_devices[i]->initialized = true;
        success++;
    }
    dev_info(&dev->pdev->dev, "Initialized %d/%d ES8311 channels\n", success, MAX_ES8311_CHANNELS);
    return success ? 0 : -ENODEV;
}
#endif