/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sw831_pcm.c - ALSA PCM 设备实现
 *
 * 功能：
 *   1. 为每个 ES8311 通道创建一个独立的 PCM 设备（播放通道只支持播放，录音通道只支持录音）。
 *   2. 实现标准 ALSA PCM 回调函数：open、close、hw_params、prepare、trigger、pointer。
 *   3. 在 open 回调中手动绑定探测时预分配的 DMA 缓冲区，保证 FPGA 使用的物理地址与 CPU 虚拟地址一致。
 *   4. 在 hw_params 中配置全局采样率和周期大小（所有通道共用）。
 *   5. trigger 回调启动/停止 FPGA 对应的 DMA 引擎。
 *   6. pointer 回调返回当前硬件传输位置。
 *
 * 注意：每个通道的硬件参数（采样率、周期大小）全局共用，因为 FPGA 内部只有一个时钟源和周期计数器。
 *      但是播放和录音通道可以使用相同的参数，不影响功能。
 */

#include <linux/dma-mapping.h>
#include <linux/delay.h> /* mdelay, udelay */
#include "sw831_audio.h"

/* 硬件能力描述（所有 PCM 设备共用）*/
static const struct snd_pcm_hardware sw831_pcm_hw = {
    .info = SNDRV_PCM_INFO_MMAP |
            SNDRV_PCM_INFO_MMAP_VALID |
            SNDRV_PCM_INFO_INTERLEAVED |
            SNDRV_PCM_INFO_BLOCK_TRANSFER,
    .formats = SNDRV_PCM_FMTBIT_S16_LE,                   /* 只支持 16 位 PCM 格式 */
    .rates = SNDRV_PCM_RATE_48000 | SNDRV_PCM_RATE_44100, /* 支持的采样率 */
    .rate_min = 44100,
    .rate_max = 48000,
    .channels_min = 1, /* 每个设备单声道 */
    .channels_max = 1,
    .buffer_bytes_max = SW831_DMA_BUFFER_SIZE_PER_CH,
    .period_bytes_min = 4096,
    .period_bytes_max = SW831_DMA_BUFFER_SIZE_PER_CH / 4,
    .periods_min = 4,
    .periods_max = 8,
};

/*
 * 打开 PCM 设备时的初始化
 * 作用：手动绑定驱动预分配的 DMA 缓冲区，并设置运行期信息。
 * 注意：由于我们的驱动程序在 probe 阶段已经为每个通道分配了 DMA 内存，
 *       这里需要将 substream->dma_buffer 指向该内存，避免 ALSA 再次分配。
 */
static int sw831_pcm_open(struct snd_pcm_substream *substream)
{
    struct sw831_audio_dev *dev = snd_pcm_substream_chip(substream);
    struct snd_pcm_runtime *runtime = substream->runtime;
    int idx = substream->pcm->device; /* 设备号对应通道号 */

    runtime->hw = sw831_pcm_hw;

    /* 手动绑定 DMA 缓冲区 将预分配的 DMA 缓冲区绑定给该 PCM 流 */
    substream->dma_buffer.area = dev->dma_buffer_virt[idx];   // CPU 虚拟地址
    substream->dma_buffer.addr = dev->dma_buffer_phys[idx];   // 物理地址
    substream->dma_buffer.bytes = dev->dma_buffer_size[idx];
    substream->dma_buffer.dev.type = SNDRV_DMA_TYPE_DEV;
    substream->dma_buffer.dev.dev = &dev->pdev->dev;

    /* 将缓冲区设置到 runtime */
    snd_pcm_set_runtime_buffer(substream, &substream->dma_buffer);

    dev_info(&dev->pdev->dev,
             "Open PCM device %d for channel %d, dma_area=0x%px, dma_addr=0x%llx\n",
             idx, idx, substream->dma_buffer.area,
             (unsigned long long)substream->dma_buffer.addr);
    return 0;
}

static int sw831_pcm_close(struct snd_pcm_substream *substream)
{
    /* 无需释放，DMA 缓冲区在驱动 remove 时统一释放 */
    return 0;
}

/*
 * 设置硬件参数（采样率、周期大小等）
 * 注意：所有通道共用全局寄存器，因此最后一个设置的通道会覆盖之前的设置。
 *       建议应用层确保所有播放/录音流使用相同的参数。
 */
static int sw831_pcm_hw_params(struct snd_pcm_substream *substream,
                               struct snd_pcm_hw_params *params)
{
    struct sw831_audio_dev *dev = snd_pcm_substream_chip(substream);
    unsigned int period_bytes = params_period_bytes(params);
    unsigned long flags;

    /* 检查请求的缓冲区大小是否超出预分配 DMA 缓冲区 */
    if (period_bytes * params_periods(params) > SW831_DMA_BUFFER_SIZE_PER_CH)
    {
        dev_err(&dev->pdev->dev,
                "Requested buffer size exceeds allocated DMA buffer\n");
        return -ENOMEM;
    }

    spin_lock_irqsave(&dev->lock, flags);
    dev->period_size = period_bytes;
    dev->sample_rate = params_rate(params);
    spin_unlock_irqrestore(&dev->lock, flags);

    /* 配置 FPGA 全局寄存器 */
    writel(dev->sample_rate, dev->bar0 + FPGA_SAMPLE_RATE_REG);
    writel(period_bytes, dev->bar0 + FPGA_PERIOD_SIZE_REG);

    return 0;
}

static int __maybe_unused sw831_pcm_hw_free(struct snd_pcm_substream *substream)
{
    struct sw831_audio_dev *dev = snd_pcm_substream_chip(substream);
    int ch = substream->pcm->device;

    /* 播放结束后：静音并下电（降低功耗）*/
    es8311_set_dac_mute(dev, ch, true);
    es8311_set_power(dev, ch, false);

    /* 缓冲区是静态分配的，不需要额外释放 */
    return 0;
}

/* ======================== 播放方向操作 ======================== */

/*
 * 播放 prepare：重置 FPGA 侧的 DMA 读指针。
 */
static int sw831_playback_prepare(struct snd_pcm_substream *substream)
{
    struct sw831_audio_dev *dev = snd_pcm_substream_chip(substream);
    int ch = substream->pcm->device;

    /* 播放开始前：上电并解除 DAC 静音（允许睡眠）*/
    es8311_set_power(dev, ch, true);
    es8311_set_dac_mute(dev, ch, false);

    return 0;
}

static int sw831_playback_hw_free(struct snd_pcm_substream *substream)
{
    struct sw831_audio_dev *dev = snd_pcm_substream_chip(substream);
    int ch = substream->pcm->device;
    /* 静音并下电 */
    es8311_set_dac_mute(dev, ch, true);
    es8311_set_power(dev, ch, false);
    return 0;
}

/**
 * sw831_playback_trigger - 启动 FPGA 读 DMA (H2C)，将主机内存数据搬移到 FPGA 内部
 *
 * 手册规范流程：
 *   1. 复位 FPGA 侧读逻辑（写 DMA_CFG_INIT_RST 的 bit0 脉冲）
 *   2. 配置读描述符：物理地址、传输长度、TLP 包头
 *   3. 通知 FPGA 开始读：向 DMA_CFG_STRT 写 BIT(1) 后立即清 0 形成脉冲
 *   4. FPGA 发出 Memory Read 请求，主机返回 CPLD，FPGA 提取数据
 *   5. 传输完成由中断服务程序通知 ALSA（当前驱动已实现）
 */
static int sw831_playback_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct sw831_audio_dev *dev = snd_pcm_substream_chip(substream);
	int ch = substream->pcm->device;
	struct snd_pcm_runtime *runtime = substream->runtime;
	dma_addr_t dma_addr = runtime->dma_addr;   // 即 dev->dma_buffer_phys[idx]

	size_t buffer_bytes = snd_pcm_lib_buffer_bytes(substream);
	unsigned long flags;

    dev_info(&dev->pdev->dev,
         "DMA start: ch%d, direction=%s, phys=0x%llx, len=%zu\n",
         ch,
         (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) ? "playback" : "capture",
         (unsigned long long)dma_addr,
         buffer_bytes);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		spin_lock_irqsave(&dev->lock, flags);
		/* 播放通道独占检查 */
		if (dev->current_playback_ch != -1 && dev->current_playback_ch != ch) {
			spin_unlock_irqrestore(&dev->lock, flags);
			dev_err(&dev->pdev->dev, "Playback channel %d already running\n",
				dev->current_playback_ch);
			return -EBUSY;
		}

		// ========== 步骤 1：复位 FPGA 侧读逻辑（脉冲方式） ==========
		// 手册要求“主机复位 FPGA 侧读逻辑”
		writel(BIT(0), dev->bar0 + DMA_CFG_INIT_RST);	// 置位复位
		udelay(10);					// 保持足够时间，可根据硬件实测调整（原厂用 mdelay(200)，但可能不需这么久）
		writel(0, dev->bar0 + DMA_CFG_INIT_RST);	// 释放复位

		// ========== 步骤 2：配置读描述符 ==========
		// 主机将内存的起始地址、块长度告知 FPGA
		writel((u32)dma_addr, dev->bar0 + DMA_MRD_BASE);	// 主机物理地址（32位）
		writel(buffer_bytes, dev->bar0 + DMA_MRD_LEN);	// 传输总字节数

		// TLP 包头配置：FPGA 发起 Memory Read Request
		// 原厂设置为 0x010000FF，对应标准内存读请求格式（需与 FPGA IP 核确认）
		writel(0x010000FF, dev->bar0 + DMA_MRD_HEADER1);
		writel(0x00000000, dev->bar0 + DMA_MRD_HEADER2);	// 通常为 0

		// 若硬件需要最后一包长度及包计数，可填写（原厂驱动有此步骤）
		// 这里假设最后一包为 64 字节对齐，包计数由硬件自动处理
		//writel(64 << 16, dev->bar0 + DMA_LAST_LENGTH);	// 高 16 位：最后一包长度（DWORD数）

		// ========== 步骤 3：启动 DMA 读（脉冲） ==========
		// 手册：“主机通知 FPGA 开始读（向启动寄存器写 1）”
		// 原厂驱动使用写 1 再写 0 的脉冲方式
		writel(DMA_CFG_STRT_MRD, dev->bar0 + DMA_CFG_STRT);	// 置读启动位
		writel(0, dev->bar0 + DMA_CFG_STRT);			// 立即清除，形成脉冲

		// 记录通道运行状态
		set_bit(ch, &dev->playback_running);
		dev->current_playback_ch = ch;
		dev->playback_hw_ptr = 0;
		spin_unlock_irqrestore(&dev->lock, flags);
		break;

	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		spin_lock_irqsave(&dev->lock, flags);
		// 停止 DMA：写 0 即可（硬件停止正在进行的传输）
		writel(0, dev->bar0 + DMA_CFG_STRT);
		clear_bit(ch, &dev->playback_running);
		if (dev->current_playback_ch == ch)
			dev->current_playback_ch = -1;
		spin_unlock_irqrestore(&dev->lock, flags);
		break;

	default:
		return -EINVAL;
	}
	return 0;
}

/*
 * 播放 pointer：返回当前硬件 DMA 读位置（帧数）。
 */
static snd_pcm_uframes_t sw831_playback_pointer(struct snd_pcm_substream *substream)
{
    struct sw831_audio_dev *dev = snd_pcm_substream_chip(substream);
    return dev->playback_hw_ptr;
}

static const struct snd_pcm_ops sw831_playback_ops = {
    .open = sw831_pcm_open,
    .close = sw831_pcm_close,
    .ioctl = snd_pcm_lib_ioctl,
    .hw_params = sw831_pcm_hw_params,
    .hw_free = sw831_playback_hw_free,
    .prepare = sw831_playback_prepare,
    .trigger = sw831_playback_trigger,
    .pointer = sw831_playback_pointer,
    .mmap = NULL, /* 使用内核默认 mmap */
};

/* ======================== 录音方向操作 ======================== */

static int sw831_capture_prepare(struct snd_pcm_substream *substream)
{
    struct sw831_audio_dev *dev = snd_pcm_substream_chip(substream);
    int ch = substream->pcm->device;

    /* 录音开始前：上电并解除 ADC 静音 */
    es8311_set_power(dev, ch, true);
    es8311_set_adc_mute(dev, ch, false);

    return 0;
}

static int sw831_capture_hw_free(struct snd_pcm_substream *substream)
{
    struct sw831_audio_dev *dev = snd_pcm_substream_chip(substream);
    int ch = substream->pcm->device;
    es8311_set_adc_mute(dev, ch, true);
    es8311_set_power(dev, ch, false);
    return 0;
}

/**
 * sw831_capture_trigger - 启动 FPGA 写 DMA (C2H)，将 FPGA 数据写入主机内存
 *
 * 手册规范流程：
 *   1. 复位 FPGA 侧写逻辑（DMA_CFG_INIT_RST 脉冲）
 *   2. 配置写描述符：目标物理地址、长度、TLP 包头
 *   3. 向启动寄存器写 BIT(0) 脉冲，通知 FPGA 开始写
 *   4. FPGA 发出 Memory Write 请求，携带数据，写入主机内存
 *   5. 传输完成触发中断，驱动通知 ALSA
 */
static int sw831_capture_trigger(struct snd_pcm_substream *substream, int cmd)
{
	struct sw831_audio_dev *dev = snd_pcm_substream_chip(substream);
	int ch = substream->pcm->device;
	struct snd_pcm_runtime *runtime = substream->runtime;
	dma_addr_t dma_addr = runtime->dma_addr;

	size_t buffer_bytes = snd_pcm_lib_buffer_bytes(substream);
	unsigned long flags;

dev_info(&dev->pdev->dev,
         "DMA start: ch%d, direction=%s, phys=0x%llx, len=%zu\n",
         ch,
         (substream->stream == SNDRV_PCM_STREAM_PLAYBACK) ? "playback" : "capture",
         (unsigned long long)dma_addr,
         buffer_bytes);

	switch (cmd) {
	case SNDRV_PCM_TRIGGER_START:
	case SNDRV_PCM_TRIGGER_RESUME:
		spin_lock_irqsave(&dev->lock, flags);
		if (dev->current_capture_ch != -1 && dev->current_capture_ch != ch) {
			spin_unlock_irqrestore(&dev->lock, flags);
			dev_err(&dev->pdev->dev, "Capture channel %d already running\n",
				dev->current_capture_ch);
			return -EBUSY;
		}

		// ========== 步骤 1：复位 FPGA 侧写逻辑 ==========
		writel(BIT(0), dev->bar0 + DMA_CFG_INIT_RST);
		udelay(10);
		writel(0, dev->bar0 + DMA_CFG_INIT_RST);

		// ========== 步骤 2：配置写描述符 ==========
		writel((u32)dma_addr, dev->bar0 + DMA_MWR_BASE);
		writel(buffer_bytes, dev->bar0 + DMA_MWR_LEN);

		// TLP 包头：FPGA 发起 Memory Write Request
		// 原厂设置为 0x010000FF / 0x40000000，对应 MWr 格式（需与 FPGA IP 确认）
		writel(0x010000FF, dev->bar0 + DMA_MWR_HEADER1);
		writel(0x40000000, dev->bar0 + DMA_MWR_HEADER2);

		writel(64 << 16, dev->bar0 + DMA_LAST_LENGTH);	// 若硬件需要

		// ========== 步骤 3：启动 DMA 写（脉冲） ==========
		writel(DMA_CFG_STRT_MWR, dev->bar0 + DMA_CFG_STRT);
		writel(0, dev->bar0 + DMA_CFG_STRT);

		set_bit(ch, &dev->capture_running);
		dev->current_capture_ch = ch;
		dev->capture_hw_ptr = 0;
		spin_unlock_irqrestore(&dev->lock, flags);
		break;

	case SNDRV_PCM_TRIGGER_STOP:
	case SNDRV_PCM_TRIGGER_SUSPEND:
		spin_lock_irqsave(&dev->lock, flags);
		writel(0, dev->bar0 + DMA_CFG_STRT);
		clear_bit(ch, &dev->capture_running);
		if (dev->current_capture_ch == ch)
			dev->current_capture_ch = -1;
		spin_unlock_irqrestore(&dev->lock, flags);
		break;

	default:
		return -EINVAL;
	}
	return 0;
}

static snd_pcm_uframes_t sw831_capture_pointer(struct snd_pcm_substream *substream)
{
    struct sw831_audio_dev *dev = snd_pcm_substream_chip(substream);
    return dev->capture_hw_ptr;
}

static const struct snd_pcm_ops sw831_capture_ops = {
    .open = sw831_pcm_open,
    .close = sw831_pcm_close,
    .ioctl = snd_pcm_lib_ioctl,
    .hw_params = sw831_pcm_hw_params,
    .hw_free = sw831_capture_hw_free,
    .prepare = sw831_capture_prepare,
    .trigger = sw831_capture_trigger,
    .pointer = sw831_capture_pointer,
    .mmap = NULL,
};

/*
 * 创建所有 PCM 设备
 * 为每个 ES8311 通道注册一个 PCM 设备，方向根据通道类型决定（0~4 播放，5~9 录音）。
 * 注意：不进行预分配 DMA 缓冲区，因为我们在 open 中手动绑定。
 */
int sw831_pcm_new(struct sw831_audio_dev *dev)
{
    int i, err;
    char name[32];

    for (i = 0; i < MAX_ES8311_CHANNELS; i++)
    {
        int playback = (i < PLAYBACK_CHANNELS) ? 1 : 0;
        int capture = (i >= PLAYBACK_CHANNELS) ? 1 : 0;
        snprintf(name, sizeof(name), "ES8311 Channel %d", i);
        err = snd_pcm_new(dev->card, name, i, playback, capture,
                          &dev->pcm_devices[i]);
        if (err < 0)
            return err;
        dev->pcm_devices[i]->private_data = dev;
        if (playback)
            snd_pcm_set_ops(dev->pcm_devices[i], SNDRV_PCM_STREAM_PLAYBACK,
                            &sw831_playback_ops);
        if (capture)
            snd_pcm_set_ops(dev->pcm_devices[i], SNDRV_PCM_STREAM_CAPTURE,
                            &sw831_capture_ops);
        /* 不预分配 DMA 缓冲区（因为 open 中手动绑定）*/
    }
    return 0;
}