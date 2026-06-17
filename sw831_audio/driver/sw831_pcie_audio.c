/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sw831_pcie_audio.c - PCIe 音频驱动核心
 *
 * 实现功能：
 *   1. PCIe 设备探测（probe），分配 DMA 缓冲区，注册中断。
 *   2. 创建 ALSA 声卡，为每个 ES8311 通道注册独立的 PCM 设备。
 *   3. 中断处理：
 *        - 播放/录音周期完成中断：调用 snd_pcm_period_elapsed() 通知 ALSA 层。
 *        - 增益变化中断：通过 SPI 读取 FPGA 发送的增益消息（通道号+增益值），
 *          然后通过 I2C 配置对应 ES8311 的音量寄存器。
 *   4. 增益接收（轮询/中断可选）
 *        - GAIN_POLL_MODE宏开启为轮询模式，关闭为pcie中断模式
 *
 * 加载驱动后，测试
 *
 * 1. 使用 lsmod 确认模块已加载
 *  lsmod | grep sw831_audio
 *  insmod sw831_audio.ko
 *  rmmod sw831_audio.ko
 * 2. 检查 ALSA 声卡设备
 *  cat /proc/asound/cards
 *  aplay -l
 *  arecord -l
 *  ls -l /dev/snd/
 * 3. 使用 ls -l /sys/bus/pci/devices/0001:0c:00.0/
 *  查看 创建的 sysfs 文件
 *  cat /sys/bus/pci/devices/0001:0c:00.0/fpga_ver_num
 *  cat /sys/bus/pci/devices/0001:0c:00.0/fpga_ver_date
 *  echo <通道号> > /sys/bus/pci/devices/0001:0c:00.0/es8311_channel
 *  cat /sys/bus/pci/devices/0001:0c:00.0/es8311_id
 *  cat /sys/bus/pci/devices/0001:0c:00.0/dma_phys
 *  echo 0x03FF > /sys/bus/pci/devices/0001:0c:00.0/relay
 * 4. 使用 amixer -c 7 controls 查看新增控件。log:sw831_audio 0001:0c:00.0: Card number: 7
 *  示例命令：
 *  # 设置通道 0 播放音量为 0dB
 *  amixer -c 7 sset 'Ch0 Playback Volume' 191
 *  # 设置通道 5 的 ADC PGA 增益为 12dB (值 4)
 *  amixer -c 7 sset 'Ch5 ADC PGA Gain' 4
 *  # 启用通道 5 的 ALC，并设置窗口大小为 16
 *  amixer -c 7 sset 'Ch5 ALC Enable' on
 *  amixer -c 7 sset 'Ch5 ALC Window Size' 16
 *  # 启用通道 0 的 DRC
 *  amixer -c 7 sset 'Ch0 DRC Enable' on
 *
 * 5. 测试/dev/sw831_dma
 *  # 测试 H2C（主机 -> FPGA）
 *  # 写入 256 字节 0 到 255 的递增字节序列（共 256 字节）
 *  python3 -c "import sys; sys.stdout.buffer.write(bytes(range(256)))" > /tmp/seq.bin
 *  dd if=/tmp/seq.bin of=/dev/sw831_dma bs=256 count=1
 *  cat /proc/interrupts | grep sw831_audio 中断计数+1
 *  # 将 /tmp/seq.bin递增字节序列，转换为 16 位 WAV
 *  sox -r 48000 -e unsigned -b 8 -c 1 /tmp/seq.bin -e signed -b 16 /tmp/seq.wav
 *  sox -t raw -r 48000 -e unsigned -b 8 -c 1 /tmp/seq.bin -t wav -e signed -b 16 /tmp/seq.wav
 *  # 测试 C2H（FPGA -> 主机）
 *  # FPGA 内部产生递增字节序列
 *  dd if=/dev/sw831_dma of=/tmp/c2h_test.bin bs=256 count=1
 *  hexdump -C /tmp/c2h_test.bin
 *  hexdump -C -n 256 /tmp/c2h_test.bin
 *  # 读取 256 字节并转为十六进制 若预期是 00 01 02 ... FF，则输出应为：
 *  # 00 01 02 03 ... FE FF
 *  cat /proc/interrupts | grep sw831_audio 中断计数+1
 *
 * 6. 播放 & 录音联合测试
 *  # 播放测试 (Playback)
 *  aplay -D hw:7,0 test.wav    通道 0
 *      -D hw:7,0：指定声卡 7 的设备 0（通道 0，播放）。
 *      test.wav：必须为 PCM WAV 文件，采样率、位深、声道数需与设备支持匹配（当前驱动仅支持单声道 16bit LE 44.1/48kHz）。
 *  aplay -D hw:7,0 /tmp/seq.wav    通道 0
 *  # 录音测试 (Capture)
 *  arecord -D hw:7,5 -f S16_LE -r 48000 -c 1 -d 1 /tmp/rec.wav
 *      -D hw:7,5：声卡 7 的设备 5（通道 5，录音）。 -f S16_LE：16位有符号小端格式。 -r 48000：采样率 48kHz。 -c 1：单声道。 -d 1：录制 1 秒
 *      ls -lh /tmp/rec.wav      # 应约 96KB (48000*2 字节/秒) hexdump -C -n 256 /tmp/rec.wav     # 查看前256字节，WAV头后应有非零数据
 *  # 播放 & 录音联合测试（环回）
 *  # 生成 1 秒 1kHz 正弦波 WAV
 *  sox -n -r 48000 -b 16 -c 1 test.wav synth 1 sine 1000
 *  # 后台录音 1 秒，同时播放
 *  arecord -D hw:7,5 -f S16_LE -r 48000 -c 1 -d 1 /tmp/loopback.wav &
 *  aplay -D hw:7,0 test.wav
 *  wait
 *  # 比较原始和录音文件（忽略静音头部）
 *  sox test.wav /tmp/loopback.wav --plot -n remix 1 2>&1 | grep -v "In:"
 *
 *  注意：本驱动同时支持 5 路播放通道（0~4）和 5 路录音通道（5~9）。
 */

#include <linux/module.h>
#include <linux/pci.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/device.h>
#include <linux/delay.h>  /* mdelay, udelay */
#include <linux/bitops.h> /* BIT() 宏 */
#include <linux/cdev.h>
#include "sw831_audio.h"

/* PCI 设备 ID 表， FPGA 的 Vendor ID 和 Device ID */
static const struct pci_device_id sw831_pci_ids[] = {
    {PCI_DEVICE(0x1EDB, 0xDCBA)}, /* FPGA 的 VID:DID */
    {
        0,
    }};
MODULE_DEVICE_TABLE(pci, sw831_pci_ids);

/*
 * 上半部中断处理函数
 * 作用：只唤醒中断线程，不做具体处理（避免长时间占用中断上下文）。
 * 返回：如果中断状态非零，返回 IRQ_WAKE_THREAD；否则 IRQ_NONE。
 */
/*
 * PCIe 中断上半部处理函数。
 * 上半部只做最少的事情：确认是不是本设备中断。
 * 如果确实有中断状态，就唤醒 threaded ISR 在下半部里处理具体逻辑。
 */
static irqreturn_t sw831_audio_isr(int irq, void *dev_id)
{
    /* dev_id 是注册中断时传入的私有数据，这里还原成驱动主设备结构体 */
    struct sw831_audio_dev *dev = dev_id;

    /* 从 FPGA BAR0 的中断状态寄存器读取当前中断状态 */
    u32 status = readl(dev->bar0 + DMA_INT_STATUS);

    /* 如果状态非 0，说明 FPGA 确实上报了中断事件 */
    if (status)
        /* 唤醒中断线程，也就是下半部 sw831_audio_threaded_isr() 去处理 */
        return IRQ_WAKE_THREAD;

    /* 如果状态为 0，说明这个中断不是本设备产生的，或者已经被处理掉 */
    return IRQ_NONE;
}

/*
 * 下半部中断处理函数（线程上下文）
 * 作用：读取中断状态，处理周期完成事件和增益变化事件。
 * 注意：此处可以执行可能休眠的操作（如 SPI、I2C 传输）。
 */
/*
 * PCIe 中断下半部处理函数。
 * 上半部 sw831_audio_isr() 只负责判断是否有中断；
 * 这里在线程上下文中处理具体事件，因此可以执行相对耗时的操作。
 */
static irqreturn_t sw831_audio_threaded_isr(int irq, void *dev_id)
{
    /* 取回注册中断时传入的驱动主设备结构体 */
    struct sw831_audio_dev *dev = dev_id;

    /* 读取 FPGA BAR0 中断状态寄存器，判断是哪类中断 */
    u32 status = readl(dev->bar0 + DMA_INT_STATUS);

    /* 打印中断状态，方便调试当前 FPGA 上报了哪些 bit */
    dev_info(&dev->pdev->dev, "ISR: status=0x%x\n", status);

    /* clear 用来记录本次处理完成后需要清除哪些中断 bit */
    u32 clear = 0;

    /* 自旋锁保存中断标志用的变量，配合 spin_lock_irqsave 使用 */
    unsigned long flags;

    /*
     * BIT(1)：DMA 读完成中断。
     * 这里的“读”是从 FPGA 角度说的：FPGA 通过 PCIe 从主机内存读取数据。
     * 对音频方向来说，通常对应播放：Host -> FPGA -> ES8311。
     */
    if (status & BIT(1))
    {
        /* 确认当前存在有效播放通道，-1 通常表示没有播放通道在运行 */
        if (dev->current_playback_ch >= 0)
        {
            /*
             * 取出当前播放通道对应的 ALSA substream。
             * substream 代表一次具体的播放流。
             */
            struct snd_pcm_substream *substream =
                dev->pcm_devices[dev->current_playback_ch]->streams[SNDRV_PCM_STREAM_PLAYBACK].substream;

            /*
             * 确认 substream 存在，并且该通道确实处于播放运行状态。
             * playback_running 是位图，bit N 表示通道 N 正在播放。
             */
            if (substream && test_bit(dev->current_playback_ch, &dev->playback_running))
            {
                /* 获取 ALSA runtime，里面保存 buffer_size、period_size 等运行参数 */
                struct snd_pcm_runtime *runtime = substream->runtime;

                /* 本次完成一个 period，取出 period 的帧数 */
                int period_frames = runtime->period_size;

                /* 加锁保护 playback_hw_ptr 等共享状态 */
                spin_lock_irqsave(&dev->lock, flags);

                /* 播放硬件指针前进一个 period，表示 FPGA 已经消费了一段音频数据 */
                dev->playback_hw_ptr += period_frames;

                /* 如果硬件指针超过环形 buffer 末尾，就绕回开头 */
                if (dev->playback_hw_ptr >= runtime->buffer_size)
                    dev->playback_hw_ptr -= runtime->buffer_size;

                /*
                 * 通知 ALSA：一个 period 已经完成。
                 * ALSA 收到后会更新 ring buffer 状态，并唤醒/调度应用继续送数据。
                 */
                snd_pcm_period_elapsed(substream);

                /* 解锁，恢复之前保存的中断状态 */
                spin_unlock_irqrestore(&dev->lock, flags);
            }
        }

        /* 标记 BIT(1) 已经处理完，稍后写 DMA_INT_CLEAR 清除该中断 */
        clear |= BIT(1);
    }

    /*
     * BIT(0)：DMA 写完成中断。
     * 这里的“写”是从 FPGA 角度说的：FPGA 通过 PCIe 往主机内存写数据。
     * 对音频方向来说，通常对应录音：ES8311 -> FPGA -> Host。
     */
    if (status & BIT(0))
    {
        /* 确认当前录音通道有效；录音通道编号一般是 5~9 */
        if (dev->current_capture_ch >= PLAYBACK_CHANNELS)
        {
            /*
             * 取出当前录音通道对应的 ALSA substream。
             * substream 代表一次具体的录音流。
             */
            struct snd_pcm_substream *substream =
                dev->pcm_devices[dev->current_capture_ch]->streams[SNDRV_PCM_STREAM_CAPTURE].substream;

            /*
             * 确认 substream 存在，并且该通道确实处于录音运行状态。
             * capture_running 是位图，bit N 表示通道 N 正在录音。
             */
            if (substream && test_bit(dev->current_capture_ch, &dev->capture_running))
            {
                /* 获取 ALSA runtime，里面保存录音 buffer 和 period 参数 */
                struct snd_pcm_runtime *runtime = substream->runtime;

                /* 本次完成一个 period，取出 period 的帧数 */
                int period_frames = runtime->period_size;

                /* 加锁保护 capture_hw_ptr 等共享状态 */
                spin_lock_irqsave(&dev->lock, flags);

                /* 录音硬件指针前进一个 period，表示 FPGA 已经写入了一段录音数据 */
                dev->capture_hw_ptr += period_frames;

                /* 如果硬件指针超过环形 buffer 末尾，就绕回开头 */
                if (dev->capture_hw_ptr >= runtime->buffer_size)
                    dev->capture_hw_ptr -= runtime->buffer_size;

                /*
                 * 通知 ALSA：一个录音 period 已经完成。
                 * ALSA 收到后会让 arecord/应用读取新录到的数据。
                 */
                snd_pcm_period_elapsed(substream);

                /* 解锁，恢复之前保存的中断状态 */
                spin_unlock_irqrestore(&dev->lock, flags);
            }
        }

        /* 标记 BIT(0) 已经处理完，稍后清除该中断 */
        clear |= BIT(0);
    }

    /*
     * 如果没有定义 GAIN_POLL_MODE，说明增益变化采用 PCIe 中断模式。
     * 如果定义了 GAIN_POLL_MODE，则增益通过定时器轮询读取，不走这里。
     */
#ifndef GAIN_POLL_MODE

    /*
     * BIT(2)：增益变化中断。
     * FPGA 通知驱动：某一路通道的 gain 发生变化，需要同步到 ES8311。
     */
    if (status & BIT(2))
    {
        /* ch 保存 FPGA 上报的通道号，gain 保存 FPGA 上报的新增益值 */
        u8 ch, gain;

        /*
         * 通过 SPI 读取 FPGA 增益寄存器。
         * 通常读到的数据格式是：高 8 位通道号，低 8 位增益值。
         */
        if (sw831_read_fpga_gain(dev, &ch, &gain) == 0)
        {
            /*
             * 如果通道号小于播放通道数量，说明是播放通道 0~4，
             * 配置 ES8311 的 DAC 音量寄存器。
             */
            if (ch < PLAYBACK_CHANNELS)
                es8311_set_dac_volume(dev, ch, gain);

            /*
             * 否则认为是录音通道 5~9，
             * 配置 ES8311 的 ADC 音量/增益寄存器。
             */
            else
                es8311_set_adc_volume(dev, ch, gain);
        }

        /* 标记 BIT(2) 已经处理完，稍后清除该中断 */
        clear |= BIT(2);
    }
#endif

    /*
     * 如果本次处理了任何中断 bit，就写 FPGA 的中断清除寄存器。
     * 这里通常是 W1C 语义：哪一位写 1，就清除哪一位中断。
     */
    if (clear)
        writel(clear, dev->bar0 + DMA_INT_CLEAR);

    /* 中断计数加 1，方便通过日志或 sysfs 观察中断是否正常到来 */
    dev->irq_count++;

    /* 告诉内核：这个中断已经被本驱动正常处理 */
    return IRQ_HANDLED;
}

#ifdef GAIN_POLL_MODE
/* ======================== 轮询模式定时器回调 ======================== */

/*
 * 增益轮询定时器回调函数。
 * 当定义 GAIN_POLL_MODE 时，驱动不依赖 FPGA 的增益变化中断，
 * 而是周期性通过 SPI 读取 FPGA 的增益寄存器。
 */
static void sw831_gain_poll_timer_cb(struct timer_list *t)
{
    /*
     * 根据 timer_list 指针反推出包含它的 sw831_audio_dev 结构体。
     * gain_poll_timer 是 struct sw831_audio_dev 里的一个成员。
     */
    struct sw831_audio_dev *dev = from_timer(dev, t, gain_poll_timer);

    /* ch 保存 FPGA 上报的通道号，gain 保存 FPGA 上报的增益值 */
    u8 ch, gain;

    /*
     * 通过 SPI 读取 FPGA 增益寄存器。
     * 成功时返回 0，并填充 ch 和 gain。
     */
    if (sw831_read_fpga_gain(dev, &ch, &gain) == 0)
    {
        /*
         * 检查通道号是否合法。
         * MAX_ES8311_CHANNELS 是 10，所以合法通道是 0~9。
         */
        if (ch < MAX_ES8311_CHANNELS)
        {
            /*
             * 通道 0~4 是播放通道，
             * 将 gain 写入对应 ES8311 的 DAC 音量寄存器。
             */
            if (ch < PLAYBACK_CHANNELS)
                es8311_set_dac_volume(dev, ch, gain);

            /*
             * 通道 5~9 是录音通道，
             * 将 gain 写入对应 ES8311 的 ADC 音量/增益寄存器。
             */
            else
                es8311_set_adc_volume(dev, ch, gain);
        }
    }

reschedule:
    /*
     * 如果轮询功能仍然开启，就重新启动定时器。
     * jiffies 是内核当前节拍数；
     * msecs_to_jiffies(GAIN_POLL_MS) 把毫秒转换成内核节拍。
     */
    if (dev->gain_poll_enabled)
    {
        /*
         * 让 gain_poll_timer 在 GAIN_POLL_MS 毫秒后再次触发，
         * 从而形成周期性轮询。
         */
        mod_timer(&dev->gain_poll_timer,
                  jiffies + msecs_to_jiffies(GAIN_POLL_MS));
    }
}
#endif /* GAIN_POLL_MODE */

/* 读取 FPGA 版本号的 sysfs show 回调 */
static ssize_t fpga_ver_num_show(struct device *dev,
                                 struct device_attribute *attr, char *buf)
{
    /*
     * sysfs 回调传进来的 dev 是通用 struct device。
     * 这里把它转换成 PCI 设备 struct pci_dev。
     */
    struct pci_dev *pdev = to_pci_dev(dev);

    /*
     * 从 pci_dev 中取回驱动私有数据。
     * 这个私有数据通常是在 probe 里通过 pci_set_drvdata() 保存进去的。
     */
    struct sw831_audio_dev *audio_dev = pci_get_drvdata(pdev);

    /* major/minor 用于保存 FPGA 主版本号和次版本号 */
    u8 major, minor;

    /* ret 保存函数返回值，用来判断读取是否成功 */
    int ret;

    /*
     * 通过 SPI 读取 FPGA 版本号寄存器。
     * 成功时会填充 major 和 minor。
     */
    ret = sw831_read_fpga_ver_num(audio_dev, &major, &minor);

    /* 如果读取失败，向用户态返回 read error */
    if (ret < 0)
        return snprintf(buf, PAGE_SIZE, "read error\n");

    /*
     * 把版本号格式化成字符串写入 buf。
     * 用户态 cat 这个 sysfs 文件时，会看到类似：
     * 1.1
     */
    return snprintf(buf, PAGE_SIZE, "%d.%d\n", major, minor);
}

/*
 * 创建只读 sysfs 属性 fpga_ver_num。
 * 用户态路径通常类似：
 * /sys/bus/pci/devices/0001:0c:00.0/fpga_ver_num
 */
static DEVICE_ATTR_RO(fpga_ver_num);


/* 读取 FPGA 构建日期的 sysfs show 回调 */
static ssize_t fpga_ver_date_show(struct device *dev,
                                  struct device_attribute *attr, char *buf)
{
    /*
     * 把通用 struct device 转成 PCI 设备 struct pci_dev。
     */
    struct pci_dev *pdev = to_pci_dev(dev);

    /*
     * 从 PCI 设备里取回 sw831_audio 驱动主结构体。
     */
    struct sw831_audio_dev *audio_dev = pci_get_drvdata(pdev);

    /* 保存 FPGA 构建日期：年、月、日 */
    int year, month, day;

    /* 保存读取返回值 */
    int ret;

    /*
     * 通过 SPI 读取 FPGA 日期寄存器。
     * 成功时会填充 year、month、day。
     */
    ret = sw831_read_fpga_ver_date(audio_dev, &year, &month, &day);

    /* 如果读取失败，向用户态返回 read error */
    if (ret < 0)
        return snprintf(buf, PAGE_SIZE, "read error\n");

    /*
     * 把日期格式化成 YYYY-MM-DD 字符串写入 buf。
     * 用户态 cat 时会看到类似：
     * 2026-04-14
     */
    return snprintf(buf, PAGE_SIZE, "%04d-%02d-%02d\n", year, month, day);
}

/*
 * 创建只读 sysfs 属性 fpga_ver_date。
 * 用户态可通过 cat 读取 FPGA 构建日期。
 */
static DEVICE_ATTR_RO(fpga_ver_date);

/* 读取指定通道的 ES8311 芯片 ID（通道号可从参数传入，创建一个可写属性 "es8311_channel" 来选择通道，再创建一个只读属性 "es8311_id" 显示当前选中通道的 ID。*/
static int es8311_selected_channel = 0; /* 默认通道0 */

/*
 * es8311_channel 的 sysfs 写回调。
 * 用户态可以通过 echo 通道号来选择当前 ES8311 通道。
 *
 * 例如：
 * echo 3 > /sys/bus/pci/devices/0001:0c:00.0/es8311_channel
 *
 * 后续读取 es8311_id 时，就会读取第 3 路 ES8311 的芯片 ID。
 */
static ssize_t es8311_channel_store(struct device *dev,
                                    struct device_attribute *attr,
                                    const char *buf, size_t count)
{
    /* 保存用户态传入的通道号 */
    int ch;

    /*
     * 把用户态写入的字符串转换成整数。
     * buf 可能是 "3\n"、"0x3\n" 等形式。
     * 第二个参数 0 表示自动识别十进制/十六进制等格式。
     */
    if (kstrtoint(buf, 0, &ch))
        return -EINVAL; /* 转换失败，返回参数无效 */

    /*
     * 检查通道号是否合法。
     * 合法范围是 0 ~ MAX_ES8311_CHANNELS-1，也就是 0~9。
     */
    if (ch < 0 || ch >= MAX_ES8311_CHANNELS)
        return -EINVAL; /* 通道号越界，返回参数无效 */

    /*
     * 保存当前选择的 ES8311 通道。
     * 其他 sysfs show 函数会根据这个值决定访问哪一路 ES8311。
     */
    es8311_selected_channel = ch;

    /*
     * 返回成功写入的字节数。
     * sysfs store 回调通常成功时返回 count。
     */
    return count;
}

/*
 * es8311_channel 的 sysfs 读回调。
 * 用户态 cat 这个节点时，返回当前选中的 ES8311 通道号。
 *
 * 例如：
 * cat /sys/bus/pci/devices/0001:0c:00.0/es8311_channel
 */
static ssize_t es8311_channel_show(struct device *dev,
                                   struct device_attribute *attr, char *buf)
{
    /*
     * 把当前选中的 ES8311 通道号格式化到 buf。
     * 用户态会看到类似：
     * 3
     */
    return sprintf(buf, "%d\n", es8311_selected_channel);
}

/*
 * 创建可读可写 sysfs 属性 es8311_channel。
 * 会同时关联：
 * es8311_channel_show()
 * es8311_channel_store()
 */
static DEVICE_ATTR_RW(es8311_channel);


/*
 * es8311_id 的 sysfs 读回调。
 * 用户态 cat 这个节点时，读取当前选中通道的 ES8311 芯片 ID。
 *
 * 使用方式：
 * echo 5 > /sys/bus/pci/devices/0001:0c:00.0/es8311_channel
 * cat /sys/bus/pci/devices/0001:0c:00.0/es8311_id
 *
 * 含义：
 * 先选择第 5 路 ES8311，再读取第 5 路芯片 ID。
 */
static ssize_t es8311_id_show(struct device *dev,
                              struct device_attribute *attr, char *buf)
{
    /*
     * sysfs 回调传入的是通用 struct device，
     * 这里转换成对应的 PCI 设备对象。
     */
    struct pci_dev *pdev = to_pci_dev(dev);

    /*
     * 从 PCI 设备中取出驱动私有数据。
     * audio_dev 是 sw831_audio 驱动的主设备结构体。
     */
    struct sw831_audio_dev *audio_dev = pci_get_drvdata(pdev);

    /* id1 保存 ES8311 芯片 ID 高字节，id2 保存芯片 ID 低字节 */
    u8 id1, id2;

    /* ret 用来保存寄存器读取结果 */
    int ret;

    /*
     * 读取当前选中通道 ES8311 的芯片 ID 高字节寄存器。
     * ES8311_CHD1_REGFD 地址是 0xFD，正常应读到 0x83。
     */
    ret = es8311_read_reg(audio_dev, es8311_selected_channel, ES8311_CHD1_REGFD, &id1);

    /* 如果读取失败，向用户态返回 read error */
    if (ret < 0)
        return snprintf(buf, PAGE_SIZE, "read error\n");

    /*
     * 读取当前选中通道 ES8311 的芯片 ID 低字节寄存器。
     * ES8311_CHD2_REGFE 地址是 0xFE，正常应读到 0x11。
     */
    ret = es8311_read_reg(audio_dev, es8311_selected_channel, ES8311_CHD2_REGFE, &id2);

    /* 如果读取失败，向用户态返回 read error */
    if (ret < 0)
        return snprintf(buf, PAGE_SIZE, "read error\n");

    /*
     * 把两个 ID 字节拼成 16 位形式返回给用户态。
     * 正常情况下应该看到：
     * 0x8311
     */
    return snprintf(buf, PAGE_SIZE, "0x%02x%02x\n", id1, id2);
}

/*
 * 创建只读 sysfs 属性 es8311_id。
 * 用户态只能 cat 读取，不能 echo 写入。
 */
static DEVICE_ATTR_RO(es8311_id);

/*
 * relay 的 sysfs 写回调。
 * 用户态可以通过 echo 写入继电器控制掩码。
 *
 * 例如：
 * echo 0x03FF > /sys/bus/pci/devices/0001:0c:00.0/relay
 *
 * 0x03FF 表示低 10 位全为 1，对应控制 10 路继电器。
 */
static ssize_t relay_store(struct device *dev, struct device_attribute *attr,
                           const char *buf, size_t count)
{
    /*
     * sysfs 回调传入的是通用 struct device，
     * 这里转换成 PCI 设备对象。
     */
    struct pci_dev *pdev = to_pci_dev(dev);

    /*
     * 从 PCI 设备中取回 sw831_audio 驱动主结构体。
     * 该指针通常在 probe 中通过 pci_set_drvdata() 保存。
     */
    struct sw831_audio_dev *audio_dev = pci_get_drvdata(pdev);

    /* ret 用于保存字符串解析或继电器控制函数的返回值 */
    int ret;

#if 0
    /*
     * 旧方案：用户态写入单个通道号 0~9，
     * 驱动只控制对应一路继电器。
     * 当前这段被 #if 0 屏蔽，不参与编译。
     */
    int channel;

    /* 把用户态写入的字符串转换成整数 */
    if (kstrtoint(buf, 0, &channel))
        return -EINVAL;

    /* 检查通道号是否合法，合法范围是 0~9 */
    if (channel < 0 || channel >= MAX_ES8311_CHANNELS)
        return -EINVAL;

    /* 通过 SPI 写 FPGA 继电器控制寄存器，控制指定通道继电器 */
    ret = sw831_control_fpga_relay(audio_dev, channel);

    /* 如果控制失败，直接返回错误码 */
    if (ret < 0)
        return ret;
#else
    /*
     * 当前方案：用户态写入 10 位 bit mask。
     * 每一位对应一路继电器状态。
     *
     * bit0 -> 通道0继电器
     * bit1 -> 通道1继电器
     * ...
     * bit9 -> 通道9继电器
     */
    u16 mask;

    /*
     * 把用户态写入的字符串转换成 u16。
     * 第二个参数 0 表示自动识别进制：
     * "1023"   按十进制解析
     * "0x3FF"  按十六进制解析
     */
    ret = kstrtou16(buf, 0, &mask);

    /* 如果转换失败，返回对应错误码 */
    if (ret)
        return ret;

    /*
     * 检查是否超出低 10 位范围。
     * 0x03FF = 0000 0011 1111 1111，表示只允许 bit0~bit9 有效。
     * 如果 bit10 及以上有 1，说明用户输入非法。
     */
    if (mask & ~0x03FF)
        return -EINVAL;

    /*
     * 通过 SPI 写 FPGA 继电器控制寄存器。
     * FPGA 根据 mask 的 bit 位控制 10 路继电器。
     */
    ret = sw831_control_fpga_relay(audio_dev, mask);

    /* 如果 FPGA 控制失败，返回错误码 */
    if (ret < 0)
        return ret;
#endif

    /*
     * sysfs store 回调成功时返回 count，
     * 表示用户态写入的内容已经被处理。
     */
    return count;
}

/*
 * 创建 relay 这个 sysfs 属性。
 *
 * 名字：relay
 * 权限：0200，只写，owner 可写
 * show：NULL，不能读取
 * store：relay_store，写入时调用
 */
static DEVICE_ATTR(relay, 0200, NULL, relay_store);

/* ========== /dev/sw831_dma 字符设备相关全局变量 ========== */
static dev_t sw831_cdev_no;                      // 动态分配的设备号
static struct cdev sw831_cdev;                   // 字符设备结构
static struct class *sw831_cdev_class;           // 设备类（用于创建设备节点）
static struct sw831_audio_dev *sw831_global_dev; // 全局设备指针（仅单个设备时使用）

/**
 * sw831_cdev_open - 字符设备打开回调
 */
static int sw831_cdev_open(struct inode *inode, struct file *filp)
{
    if (!sw831_global_dev)
        return -ENODEV;
    filp->private_data = sw831_global_dev;
    return 0;
}

/*
 * 字符设备 release 回调（无需操作）
 */
static int sw831_cdev_release(struct inode *inode, struct file *filp)
{
    return 0;
}

/**
 * sw831_cdev_write - 触发 H2C DMA 传输（主机到 FPGA）
 *
 * 用户态向 /dev/sw831_dma 写数据时进入该函数。
 * 函数先把用户态数据拷贝到主机侧 DMA buffer，
 * 然后配置 FPGA DMA 寄存器，让 FPGA 通过 PCIe DMA 搬运这段数据。
 */
static ssize_t sw831_cdev_write(struct file *filp, const char __user *buf,
                                size_t count, loff_t *pos)
{
    /*
     * 从 file 私有数据中取出驱动主设备结构体。
     * filp->private_data 是在 open 回调里设置的。
     */
    struct sw831_audio_dev *dev = filp->private_data;

    /*
     * 取通道 0 的 DMA buffer CPU 虚拟地址。
     * CPU/驱动通过这个地址访问 DMA buffer。
     * 这里是 DMA 测试字符设备，所以临时借用通道 0 的 buffer。
     */
    void *dma_buf = dev->dma_buffer_virt[0];

    /*
     * 取通道 0 的 DMA 地址。
     * 这个地址会写给 FPGA，FPGA 通过 PCIe DMA 访问这块主机内存。
     */
    dma_addr_t dma_phys = dev->dma_buffer_phys[0];

    /*
     * 获取通道 0 DMA buffer 的大小，用来限制本次传输最大长度。
     */
    size_t max_size = dev->dma_buffer_size[0];

    /*
     * 如果用户态写入的数据超过 DMA buffer 容量，
     * 就截断到最大 buffer 大小，避免越界写入。
     */
    if (count > max_size)
        count = max_size;

    /* 打印本次用户请求的 H2C 传输长度 */
    dev_info(&dev->pdev->dev, "H2C DMA write: %zu bytes requested\n", count);

    /*
     * 从用户态 buf 拷贝 count 字节到内核 DMA buffer。
     * 用户态指针不能直接解引用，必须使用 copy_from_user。
     */
    if (copy_from_user(dma_buf, buf, count))
    {
        /*
         * copy_from_user 返回非 0 表示还有数据没拷贝成功，
         * 这里返回 -EFAULT 表示用户地址访问错误。
         */
        dev_err(&dev->pdev->dev, "H2C DMA write: copy_from_user failed\n");
        return -EFAULT;
    }

    /*
     * 打印 DMA 地址和长度。
     * dma_phys 是给 FPGA DMA Engine 使用的地址，不是 CPU 虚拟地址。
     */
    dev_info(&dev->pdev->dev, "H2C DMA: phys=0x%llx, len=%zu\n",
             (unsigned long long)dma_phys, count);

    /*
     * 复位 FPGA DMA Engine。
     * 先写 BIT(0) 触发复位，延时 10us 后写 0 释放复位。
     */
    writel(BIT(0), dev->bar0 + DMA_CFG_INIT_RST);
    udelay(10);
    writel(0, dev->bar0 + DMA_CFG_INIT_RST);
    dev_dbg(&dev->pdev->dev, "H2C DMA: reset done\n");

    /*
     * 配置 DMA 地址寄存器。
     * 这里把主机 DMA buffer 的 DMA 地址写到 FPGA BAR0 寄存器。
     *
     * 注意：代码使用的是 DMA_MWR_BASE。
     * 常见 PCIe 命名里 MWR 表示 Memory Write，
     * 但本项目实际方向需要以 FPGA register map 为准。
     */
    writel((u32)dma_phys, dev->bar0 + DMA_MWR_BASE);

    /*
     * 配置 DMA 传输长度。
     * FPGA 会按照该长度搬运数据。
     */
    writel(count, dev->bar0 + DMA_MWR_LEN);

    /*
     * 配置 DMA TLP Header1。
     * 该值和 FPGA PCIe DMA 引擎组织 TLP 包的格式有关，
     * 具体 bit 含义需要查 FPGA DMA 手册。
     */
    writel(0x010000FF, dev->bar0 + DMA_MWR_HEADER1);

    /*
     * 配置 DMA TLP Header2。
     * 同样属于 FPGA DMA/TLP 描述信息。
     */
    writel(0x40000000, dev->bar0 + DMA_MWR_HEADER2);

    /* 打印 DMA 描述符/寄存器配置完成 */
    dev_dbg(&dev->pdev->dev, "H2C DMA: descriptors configured\n");

    /*
     * 启动 DMA。
     * 向 DMA_CFG_STRT 写 DMA_CFG_STRT_MWR，给 FPGA 一个启动信号。
     */
    writel(DMA_CFG_STRT_MWR, dev->bar0 + DMA_CFG_STRT);

    /*
     * 再写 0 拉低启动位，形成 start pulse。
     * 很多 FPGA 逻辑通过检测这个脉冲启动一次 DMA。
     */
    writel(0, dev->bar0 + DMA_CFG_STRT);

    /* 打印启动脉冲已经发送 */
    dev_info(&dev->pdev->dev, "H2C DMA: start pulse sent\n");

    /*
     * 当前函数没有阻塞等待 DMA 完成。
     * DMA 完成后通常由 FPGA 触发中断，
     * 中断处理函数中会更新 irq_count 或处理完成事件。
     */
    // dev_info(&dev->pdev->dev, "H2C DMA: completed, irq_count=%d\n", dev->irq_count);

    /*
     * 返回本次接受并提交处理的字节数。
     * 对用户态 write 来说，返回 count 表示写入成功。
     */
    return count;
}

/**
 * sw831_cdev_read - 触发 C2H DMA 传输（FPGA 到主机）
 *
 * 启动 MRD DMA（FPGA 写主机内存），等待完成，然后将数据返回用户空间。
 */
static ssize_t sw831_cdev_read(struct file *filp, char __user *buf,
                               size_t count, loff_t *pos)
{
    struct sw831_audio_dev *dev = filp->private_data;
    void *dma_buf = dev->dma_buffer_virt[0];
    dma_addr_t dma_phys = dev->dma_buffer_phys[0];
    size_t max_size = dev->dma_buffer_size[0];

    if (count > max_size)
        count = max_size;

    /* 调试打印：开始 C2H 传输 */
    dev_info(&dev->pdev->dev, "C2H DMA read: %zu bytes requested\n", count);

    /* 执行 C2H DMA 启动序列（读 TLP） */
    writel(BIT(0), dev->bar0 + DMA_CFG_INIT_RST);
    udelay(10);
    writel(0, dev->bar0 + DMA_CFG_INIT_RST);
    dev_dbg(&dev->pdev->dev, "C2H DMA: reset done\n");

    writel((u32)dma_phys, dev->bar0 + DMA_MRD_BASE);
    writel(count, dev->bar0 + DMA_MRD_LEN);
    writel(0x010000FF, dev->bar0 + DMA_MRD_HEADER1);
    writel(0x00000000, dev->bar0 + DMA_MRD_HEADER2);
    dev_dbg(&dev->pdev->dev, "C2H DMA: descriptors configured, phys=0x%x\n",
            (u32)dma_phys);

    writel(DMA_CFG_STRT_MRD, dev->bar0 + DMA_CFG_STRT);
    writel(0, dev->bar0 + DMA_CFG_STRT);
    dev_info(&dev->pdev->dev, "C2H DMA: start pulse sent\n");

    /* 等待 DMA 完成（简化处理，实际应使用 completion 或中断） */
    msleep(100); // 假设 256KB 传输在 100ms 内完成
    dev_info(&dev->pdev->dev, "C2H DMA: after wait, irq_count=%d\n",
             dev->irq_count);//打印日志：等待 DMA 完成之后，当前中断计数是多少。

    if (copy_to_user(buf, dma_buf, count)//copy_to_user(用户态目标地址, 内核态源地址, 拷贝字节数)
    {
        dev_err(&dev->pdev->dev, "C2H DMA: copy_to_user failed\n");
        return -EFAULT;
    }//把内核态的 dma_buf 拷贝到用户态传进来的 buf

    //如果拷贝成功，打印“返回了多少字节给用户”，然后 return count
    dev_info(&dev->pdev->dev, "C2H DMA: %zu bytes returned to user\n", count);
    return count;
}

/* 文件操作结构体 */
static const struct file_operations sw831_cdev_fops = {
    .owner = THIS_MODULE,
    .open = sw831_cdev_open,
    .release = sw831_cdev_release,
    .read = sw831_cdev_read,
    .write = sw831_cdev_write,
};

/**
 * sw831_create_cdev - 创建字符设备 /dev/sw831_dma，供原厂测试工具使用
 * @dev: 驱动私有数据结构体指针
 *
 * 该字符设备支持通过 read/write 直接触发 C2H/H2C DMA 传输，
 * 方便使用原厂的 dmaStart 等工具进行纯 PCIe DMA 验证。
 */
static int sw831_create_cdev(struct sw831_audio_dev *dev)
{
    int ret;

    /* 1. 动态分配一个主设备号和一个次设备号 */
    ret = alloc_chrdev_region(&sw831_cdev_no, 0, 1, "sw831_dma");
    if (ret < 0)
    {
        dev_err(&dev->pdev->dev, "alloc_chrdev_region failed: %d\n", ret);
        return ret;
    }

    /* 2. 初始化 cdev 并绑定 file_operations */
    cdev_init(&sw831_cdev, &sw831_cdev_fops); // 需要在前面定义 fops
    sw831_cdev.owner = THIS_MODULE;
    ret = cdev_add(&sw831_cdev, sw831_cdev_no, 1);
    if (ret < 0)
    {
        dev_err(&dev->pdev->dev, "cdev_add failed: %d\n", ret);
        unregister_chrdev_region(sw831_cdev_no, 1);
        return ret;
    }

    /* 3. 创建设备类，以便 udev 自动生成 /dev/sw831_dma */
    sw831_cdev_class = class_create(THIS_MODULE, "sw831_dma");
    if (IS_ERR(sw831_cdev_class))
    {
        cdev_del(&sw831_cdev);
        unregister_chrdev_region(sw831_cdev_no, 1);
        return PTR_ERR(sw831_cdev_class);
    }

    /* 4. 创建设备节点 */
    if (!device_create(sw831_cdev_class, NULL, sw831_cdev_no, dev, "sw831_dma"))
    {
        dev_err(&dev->pdev->dev, "device_create failed\n");
        class_destroy(sw831_cdev_class);
        cdev_del(&sw831_cdev);
        unregister_chrdev_region(sw831_cdev_no, 1);
        return -ENODEV;
    }

    /* 5. 记录全局设备指针，供 open 回调使用 */
    sw831_global_dev = dev;

    dev_info(&dev->pdev->dev, "Created char device /dev/sw831_dma for DMA test\n");
    return 0;
}

/**
 * sw831_destroy_cdev - 释放字符设备资源
 */
static void sw831_destroy_cdev(void)
{
    if (sw831_cdev_class)
    {
        device_destroy(sw831_cdev_class, sw831_cdev_no);
        class_destroy(sw831_cdev_class);
        sw831_cdev_class = NULL;
    }
    cdev_del(&sw831_cdev);
    unregister_chrdev_region(sw831_cdev_no, 1);
    sw831_global_dev = NULL;
}

/**
 * pci_check_intr_pend - 清除可能挂起的传统中断状态（参考安路代码）
 * @pdev: PCI 设备指针
 */
static void pci_check_intr_pend(struct pci_dev *pdev)
{
    u16 v;
    pci_read_config_word(pdev, PCI_STATUS, &v);
    if (v & PCI_STATUS_INTERRUPT)
    {
        dev_info(&pdev->dev, "PCI STATUS Interrupt pending 0x%x\n", v);
        pci_write_config_word(pdev, PCI_STATUS, PCI_STATUS_INTERRUPT);
    }
}

static ssize_t dma_phys_show(struct device *dev,
                             struct device_attribute *attr, char *buf)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    struct sw831_audio_dev *audio_dev = pci_get_drvdata(pdev);
    int len = 0;
    int i = 0;
    
    for (i = 0; i < MAX_ES8311_CHANNELS; i++)
    {
        len += snprintf(buf + len, PAGE_SIZE - len,
                        "ch%d: 0x%llx\n", i,
                        (unsigned long long)audio_dev->dma_buffer_phys[i]);
    }
    return len;
}
static DEVICE_ATTR_RO(dma_phys);

static int gain_open(struct inode *inode, struct file *filp)
{
    filp->private_data = sw831_global_dev; /* 指向同一设备，或单独获取 */
    return 0;
}
static int gain_release(struct inode *inode, struct file *filp) { return 0; }

static ssize_t gain_read(struct file *filp, char __user *buf, size_t count, loff_t *pos)
{
    struct sw831_audio_dev *dev = filp->private_data;
    struct sw831_gain_event event;
    int ret;

    if (count < sizeof(event))
        return -EINVAL;

    /* 等待队列非空 */
    ret = wait_event_interruptible(dev->gain_wq,
                                   dev->gain_event_head != dev->gain_event_tail);
    if (ret)
        return ret;

    /* 取出一个事件 */
    spin_lock(&dev->gain_event_lock);
    event = dev->gain_events[dev->gain_event_tail];
    dev->gain_event_tail = (dev->gain_event_tail + 1) % GAIN_EVENT_MAX;
    spin_unlock(&dev->gain_event_lock);

    if (copy_to_user(buf, &event, sizeof(event)))
        return -EFAULT;
    return sizeof(event);
}

static unsigned int gain_poll(struct file *filp, poll_table *wait)
{
    struct sw831_audio_dev *dev = filp->private_data;
    unsigned int mask = 0;

    poll_wait(filp, &dev->gain_wq, wait);
    spin_lock(&dev->gain_event_lock);
    if (dev->gain_event_head != dev->gain_event_tail)
        mask |= POLLIN | POLLRDNORM;
    spin_unlock(&dev->gain_event_lock);
    return mask;
}

static const struct file_operations gain_fops = {
    .owner = THIS_MODULE,
    .open = gain_open,
    .release = gain_release,
    .read = gain_read,
    .poll = gain_poll,
};

static dev_t sw831_gain_devno;
static struct cdev sw831_gain_cdev;
static struct class *sw831_gain_class;
static struct device *sw831_gain_device;

static int sw831_gain_create_cdev(struct sw831_audio_dev *dev)
{
    int ret;
    ret = alloc_chrdev_region(&sw831_gain_devno, 0, 1, "sw831_gain");
    if (ret < 0)
        return ret;

    cdev_init(&sw831_gain_cdev, &gain_fops);
    sw831_gain_cdev.owner = THIS_MODULE;
    ret = cdev_add(&sw831_gain_cdev, sw831_gain_devno, 1);
    if (ret < 0)
        goto err_region;

    sw831_gain_class = class_create(THIS_MODULE, "sw831_gain");
    if (IS_ERR(sw831_gain_class))
    {
        ret = PTR_ERR(sw831_gain_class);
        goto err_cdev;
    }

    sw831_gain_device = device_create(sw831_gain_class, NULL, sw831_gain_devno, dev, "sw831_gain");
    if (IS_ERR(sw831_gain_device))
    {
        ret = PTR_ERR(sw831_gain_device);
        goto err_class;
    }

    return 0;

err_class:
    class_destroy(sw831_gain_class);
err_cdev:
    cdev_del(&sw831_gain_cdev);
err_region:
    unregister_chrdev_region(sw831_gain_devno, 1);
    return ret;
}

static void sw831_gain_destroy_cdev(void)
{
    if (sw831_gain_device)
        device_destroy(sw831_gain_class, sw831_gain_devno);
    if (sw831_gain_class)
        class_destroy(sw831_gain_class);
    cdev_del(&sw831_gain_cdev);
    unregister_chrdev_region(sw831_gain_devno, 1);
}

/*
 * PCI probe 函数：设备探测和初始化
 * 步骤：
 *   1. 分配设备私有结构体。
 *   2. 启用 PCI 设备，设置 DMA 掩码。
 *   3. 申请 PCI 内存区域并映射 BAR0。
 *   4. 为每个通道分配 DMA 缓冲区。
 *   5. 分配中断向量，注册线程化中断处理函数。
 *   6. 创建 ALSA 声卡、PCM 设备、Mixer 控件。
 *   7. 查找 I2C 和 SPI 设备（CH341F）。
 *   8. 初始化所有 ES8311 通道。
 */
static int sw831_pcie_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
    struct sw831_audio_dev *dev;
    struct snd_card *card;
    int err, i;

    dev = devm_kzalloc(&pdev->dev, sizeof(*dev), GFP_KERNEL);
    if (!dev)
        return -ENOMEM;
    dev->pdev = pdev;
    spin_lock_init(&dev->lock);
    mutex_init(&dev->spi_mutex);
    dev->playback_running = 0;
    dev->capture_running = 0;

/* ========= PCIe 设备基础配置（参考安路代码）========= */
    /* 启用 PCI 设备 */
    err = pci_enable_device(pdev);
    if (err < 0)
    {
        dev_err(&pdev->dev, "Failed to enable PCI device\n");
        return err;
    }

    /* 使能 PCI 总线主控，DMA 必需 */
    pci_set_master(pdev);

    /* 清除可能挂起的传统中断（workaround） */
    pci_check_intr_pend(pdev);

    /* 启用 Relaxed Ordering 和 Extended Tag 提升性能 */
    if (pci_is_pcie(pdev))
    {
        int pos = pci_pcie_cap(pdev);
        if (pos)
        {
            u16 devctl;
            pci_read_config_word(pdev, pos + PCI_EXP_DEVCTL, &devctl);
            devctl |= PCI_EXP_DEVCTL_RELAX_EN | PCI_EXP_DEVCTL_EXT_TAG;
            pci_write_config_word(pdev, pos + PCI_EXP_DEVCTL, devctl);
        }
        /* 强制 MRRS 为 512 字节 */
        pcie_set_readrq(pdev, 512);
    }
    /* ========= PCIe 设备基础配置（参考安路代码）========= */

#if 0
    /* 设置 DMA 掩码（优先 64 位，否则降级到 32 位）*/
    err = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
    if (err)
    {
        err = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
        if (err)
        {
            dev_err(&pdev->dev, "No usable DMA configuration\n");
            goto err_disable;
        }
    }
#else
    /* 强制 32 位 DMA 掩码 —— FPGA DMA 引擎只支持 32 位物理地址 */
    err = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
    if (err)
    {
        dev_err(&pdev->dev, "Failed to set 32-bit DMA mask\n");
        goto err_disable;
    }
#endif

    /* 申请 PCI I/O 区域 */
    err = pci_request_regions(pdev, "sw831_audio");
    if (err < 0)
    {
        dev_err(&pdev->dev, "Failed to request PCI regions\n");
        goto err_disable;
    }

    /* 映射 BAR0 */
    dev->bar0 = pci_iomap(pdev, 0, 0);
    if (!dev->bar0)
    {
        dev_err(&pdev->dev, "Failed to iomap BAR0\n");
        err = -ENOMEM;
        goto err_regions;
    }
    dev_info(&pdev->dev, "BAR0 mapped at 0x%px (phys: 0x%llx)\n",
             dev->bar0, (unsigned long long)pci_resource_start(pdev, 0));

    /* 为每个通道分配 DMA 缓冲区（一致性内存）*/
    for (i = 0; i < MAX_ES8311_CHANNELS; i++)
    {
        dev->dma_buffer_size[i] = SW831_DMA_BUFFER_SIZE_PER_CH;
        dev->dma_buffer_virt[i] = dma_alloc_coherent(&pdev->dev,
                                                     dev->dma_buffer_size[i],
                                                     &dev->dma_buffer_phys[i],
                                                     GFP_KERNEL);
        if (!dev->dma_buffer_virt[i])
        {
            dev_err(&pdev->dev, "Failed to allocate DMA buffer for channel %d\n", i);
            err = -ENOMEM;
            goto err_dma_free;
        }
    }

    /* 复位 DMA Engine */
    writel(BIT(0), dev->bar0 + DMA_CFG_INIT_RST);
    mdelay(10);
    writel(0, dev->bar0 + DMA_CFG_INIT_RST);

    /* 读取 FPGA 版本信息 */
    u32 ver = readl(dev->bar0 + DMA_FPGA_PRJ_VER);
    u32 family = readl(dev->bar0 + DMA_FPGA_FAMILY);
    dev_info(&pdev->dev, "FPGA Ver: 0x%08x, Family: 0x%03x\n", ver, family);

    /* 初始化当前通道为 -1 */
    dev->current_playback_ch = -1;
    dev->current_capture_ch = -1;

    /* 分配中断向量（优先 MSI，降级到 Legacy）*/
    err = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI | PCI_IRQ_LEGACY);
    if (err < 0)
    {
        dev_err(&pdev->dev, "Failed to allocate IRQ vectors\n");
        goto err_dma_free;
    }
    dev->irq = pci_irq_vector(pdev, 0);
    err = request_threaded_irq(dev->irq, sw831_audio_isr, sw831_audio_threaded_isr,
                               IRQF_SHARED, "sw831_audio", dev);
    if (err < 0)
    {
        dev_err(&pdev->dev, "Failed to request IRQ\n");
        goto err_irq_vectors;
    }

    /* ========= MSI Mask 清零（参考安路代码）========= */
    if (dev->irq && pdev->msi_enabled)
    {
        pci_write_config_dword(pdev, 0x5c, 0x0); // MSI Mask
        pci_write_config_dword(pdev, 0x60, 0x0); // MSI Pending
    }
    dev_info(&pdev->dev, "IRQ %d registered, MSI %s\n", dev->irq,
             pdev->msi_enabled ? "enabled" : "disabled");
    /* ========= MSI Mask 清零（参考安路代码）========= */

    /* 创建 ALSA 声卡 */
    err = snd_card_new(&pdev->dev, -1, NULL, THIS_MODULE, 0, &card);
    if (err < 0)
    {
        dev_err(&pdev->dev, "Failed to create ALSA card\n");
        goto err_free_irq;
    }
    card->private_data = dev;
    dev->card = card;
    strcpy(card->driver, "SW831_Audio");
    strcpy(card->shortname, "SW831 Audio");
    sprintf(card->longname, "SW831 Audio at 0x%llx",
            (unsigned long long)pci_resource_start(pdev, 0));

    /* 创建 PCM 设备（每个通道一个）*/
    err = sw831_pcm_new(dev);
    if (err < 0)
    {
        dev_err(&pdev->dev, "Failed to create PCM devices\n");
        goto err_free_card;
    }

    /* 创建 Mixer 控件（每个通道独立的音量控制）*/
    err = sw831_controls_init(dev);
    if (err < 0)
    {
        dev_err(&pdev->dev, "Failed to create mixer controls\n");
        goto err_free_card;
    }

    /* 查找 CH341F I2C/SPI 设备 */
    sw831_find_i2c_spi(dev);

    /* 读取 FPGA 版本信息 */
    if (dev->spi_device)
    {
        u8 major, minor;
        if (sw831_read_fpga_ver_num(dev, &major, &minor) == 0)
        {
            dev_info(&pdev->dev, "FPGA version num: %d.%d\n", major, minor);
        }
        else
        {
            dev_warn(&pdev->dev, "Failed to read FPGA version num (SPI communication may be unstable)\n");
        }
        int year, month, day;
        if (sw831_read_fpga_ver_date(dev, &year, &month, &day) == 0)
        {
            dev_info(&pdev->dev, "FPGA build date: %04d-%02d-%02d\n", year, month, day);
        }
        else
        {
            dev_warn(&pdev->dev, "Failed to read FPGA build date\n");
        }
    }
    else
    {
        dev_warn(&pdev->dev, "SPI device not available, cannot read FPGA version\n");
    }

    /* 初始化所有 ES8311（复位、设置默认音量、验证芯片 ID）*/
    err = sw831_es8311_init_all(dev);
    if (err < 0)
        dev_warn(&pdev->dev, "ES8311 initialization partially failed\n");

#ifdef GAIN_POLL_MODE
    /* 轮询模式：启动定时器 */
    timer_setup(&dev->gain_poll_timer, sw831_gain_poll_timer_cb, 0);
    dev->gain_poll_enabled = true;
    mod_timer(&dev->gain_poll_timer, jiffies + msecs_to_jiffies(GAIN_POLL_MS));
    dev_info(&pdev->dev, "Gain polling mode enabled (interval %d ms)\n", GAIN_POLL_MS);
#else
    dev_info(&pdev->dev, "Gain interrupt mode enabled\n");
#endif

    /* 创建 sysfs 文件 */
    err = device_create_file(&pdev->dev, &dev_attr_fpga_ver_num);
    if (err)
        dev_warn(&pdev->dev, "Failed to create fpga_version sysfs file\n");

    err = device_create_file(&pdev->dev, &dev_attr_fpga_ver_date);
    if (err)
        dev_warn(&pdev->dev, "Failed to create fpga_date sysfs file\n");

    err = device_create_file(&pdev->dev, &dev_attr_es8311_channel);
    if (err)
        dev_warn(&pdev->dev, "Failed to create es8311_channel sysfs file\n");

    err = device_create_file(&pdev->dev, &dev_attr_es8311_id);
    if (err)
        dev_warn(&pdev->dev, "Failed to create es8311_id sysfs file\n");

    err = device_create_file(&pdev->dev, &dev_attr_relay);
    if (err)
        dev_warn(&pdev->dev, "Failed to create relay sysfs file: %d\n", err);

    /* 创建 DMA 测试字符设备 */
    err = device_create_file(&pdev->dev, &dev_attr_dma_phys);
    if (err)
        dev_warn(&pdev->dev, "Failed to create dma_phys sysfs file: %d\n", err);

    err = sw831_create_cdev(dev);
    if (err)
    {
        dev_err(&pdev->dev, "Failed to create char device\n");
        goto err_free_card; // 或其他合适的错误处理标签
    }
	
    /* 创建 /dev/sw831_gain  */
    init_waitqueue_head(&dev->gain_wq);
    spin_lock_init(&dev->gain_event_lock);
    dev->gain_event_head = dev->gain_event_tail = 0;
    err = sw831_gain_create_cdev(dev);
    if (err)
        dev_warn(&pdev->dev, "Failed to create gain event device\n");

    /* 自动探测并初始化串口屏 */
    err = sw831_probe_dgus_screen(dev);
    if (err)
    {
        dev_warn(&pdev->dev, "DGUS screen not found, audio only\n");
    }

    /* 创建串口屏用户空间接口 */
    err = sw831_screen_create_cdev(dev);
    if (err)
        dev_warn(&pdev->dev, "Failed to create /dev/sw831_screen\n");

    /* 注册声卡 */
    err = snd_card_register(card);
    if (err < 0)
    {
        dev_err(&pdev->dev, "Failed to register sound card\n");
        goto err_free_card;
    }

    /* 调试打印声卡编号和每个 PCM 设备的设备号 */
    dev_info(&pdev->dev, "Card number: %d\n", card->number);
    for (i = 0; i < MAX_ES8311_CHANNELS; i++)
    {
        if (dev->pcm_devices[i])
            dev_info(&pdev->dev, "PCM device %d: number %d\n",
                     i, dev->pcm_devices[i]->device);
    }

    pci_set_drvdata(pdev, dev);
    return 0;

err_free_card:
    snd_card_free(card);
err_free_irq:
    free_irq(dev->irq, dev);
err_irq_vectors:
    pci_free_irq_vectors(pdev);
err_dma_free:
    for (i = 0; i < MAX_ES8311_CHANNELS; i++)
    {
        if (dev->dma_buffer_virt[i])
            dma_free_coherent(&pdev->dev, dev->dma_buffer_size[i],
                              dev->dma_buffer_virt[i], dev->dma_buffer_phys[i]);
    }
    if (dev->bar0)
        pci_iounmap(pdev, dev->bar0);
err_regions:
    pci_release_regions(pdev);
err_disable:
    pci_disable_device(pdev);
    return err;
}

/*
 * PCI remove 函数：清理资源
 * 顺序与 probe 相反。
 */
static void sw831_pcie_remove(struct pci_dev *pdev)
{
    struct sw831_audio_dev *dev = pci_get_drvdata(pdev);
    int i;

    /* 移除 sysfs 属性文件 */
    device_remove_file(&pdev->dev, &dev_attr_fpga_ver_num);
    device_remove_file(&pdev->dev, &dev_attr_fpga_ver_date);
    device_remove_file(&pdev->dev, &dev_attr_es8311_channel);
    device_remove_file(&pdev->dev, &dev_attr_es8311_id);
    device_remove_file(&pdev->dev, &dev_attr_relay);
    device_remove_file(&pdev->dev, &dev_attr_dma_phys);

    /* 释放字符设备 */
    sw831_destroy_cdev();
    sw831_gain_destroy_cdev();

    /* 关闭串口屏串口 */
    if (dev->serial_fp)
    {
        filp_close(dev->serial_fp, NULL);
        dev->serial_fp = NULL;
    }

    sw831_screen_destroy_cdev();

#ifdef GAIN_POLL_MODE
    dev->gain_poll_enabled = false;
    del_timer_sync(&dev->gain_poll_timer);
#endif

    /* 停止所有 DMA 传输 */
    writel(0, dev->bar0 + DMA_CFG_STRT);

    dev->playback_running = 0;
    dev->capture_running = 0;

    /* 释放 ES8311 设备内存 */
    for (i = 0; i < MAX_ES8311_CHANNELS; i++)
    {
        if (dev->es8311_devices[i])
            kfree(dev->es8311_devices[i]);
    }
    if (dev->i2c_adapter)
        i2c_put_adapter(dev->i2c_adapter);
    if (dev->spi_device)
        put_device(&dev->spi_device->dev);

    snd_card_free(dev->card);
    free_irq(dev->irq, dev);
    pci_free_irq_vectors(pdev);
    for (i = 0; i < MAX_ES8311_CHANNELS; i++)
    {
        if (dev->dma_buffer_virt[i])
            dma_free_coherent(&pdev->dev, dev->dma_buffer_size[i],
                              dev->dma_buffer_virt[i], dev->dma_buffer_phys[i]);
    }
    if (dev->bar0)
        pci_iounmap(pdev, dev->bar0);
    pci_release_regions(pdev);
    pci_clear_master(pdev);
    pci_disable_device(pdev);
    mutex_destroy(&dev->spi_mutex);
}

static struct pci_driver sw831_audio_driver = {
    .name = "sw831_audio",
    .id_table = sw831_pci_ids,
    .probe = sw831_pcie_probe,
    .remove = sw831_pcie_remove,
};
module_pci_driver(sw831_audio_driver);

MODULE_DESCRIPTION("SW831 PCIe Audio Driver with gain change interrupt support");
MODULE_AUTHOR("Developer");
MODULE_LICENSE("GPL v2");