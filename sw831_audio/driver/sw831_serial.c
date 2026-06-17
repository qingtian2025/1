// SPDX-License-Identifier: GPL-2.0
/*
 * sw831_serial.c - DMG48320C035_03WN 串口屏操作接口
 *
 * 功能：
 *   1. 自动探测 CH343 四串口（ttyCH343USB0~3）上连接的串口屏
 *   2. 提供底层串口收发、串口帧封装
 *   3. 提供高级操作：切换页面、读写变量、写文本
 *
 * 硬件连接：
 *   CH343 四串口芯片 -> 串口屏 UART（115200,8N1）
 *
 */

#include <linux/module.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/file.h>
#include <linux/tty.h>
#include <linux/termios.h>
#include <linux/delay.h>
#include <linux/uaccess.h>
#include <linux/usb.h> /* USB 设备树查询 */
#include <linux/cdev.h>
#include <linux/device.h>
#include "sw831_audio.h"

/* ======================== 串口 DGUS 屏协议定义 ======================== */
#define DGUS_FRAME_HEAD 0x5AA5   /* 帧头（高字节在前） */
#define DGUS_CMD_WRITE_VP 0x82   /* 写变量存储器 */
#define DGUS_CMD_READ_VP 0x83    /* 读变量存储器 */
#define DGUS_CMD_WRITE_TEXT 0x98 /* 写文本到变量地址 */
#define DGUS_CMD_SET_PAGE 0x84   /* 切换页面 */
#define DGUS_CMD_READ_FIFO 0x81  /* 读 FIFO */

/* 帧结构体（用于发送） */
struct dgus_frame
{
    u16 head;     /* 帧头 0x5AA5 */
    u8 len;       /* 数据长度（命令+数据） */
    u8 cmd;       /* 命令字节 */
    u8 data[256]; /* 可变数据，最大 256 字节 */
} __packed;

/* ======================== 底层串口收发（内核态） ======================== */

/**
 * serial_send_raw - 向已打开的串口发送原始数据
 * @fp:  文件句柄（已打开的串口）
 * @buf: 发送缓冲区
 * @len: 发送长度
 * 返回: 实际发送的字节数，负值失败
 */
static ssize_t serial_send_raw(struct file *fp, const char *buf, size_t len)
{
    ssize_t ret;
    mm_segment_t old_fs;

    if (!fp)
        return -ENODEV;

    old_fs = get_fs();
    set_fs(KERNEL_DS);
    ret = vfs_write(fp, buf, len, &fp->f_pos);
    set_fs(old_fs);
    return ret;
}

/**
 * serial_recv_raw - 从串口接收数据（阻塞等待）
 * @fp:         文件句柄
 * @buf:        接收缓冲区
 * @maxlen:     最大接收长度
 * @timeout_ms: 超时时间（毫秒）
 * 返回: 实际读取的字节数，0 表示超时，负值错误
 */
static ssize_t serial_recv_raw(struct file *fp, char *buf, size_t maxlen,
                               unsigned int timeout_ms)
{
    ssize_t ret;
    mm_segment_t old_fs;
    unsigned int waited = 0;
    const unsigned int poll_ms = 10;

    if (!fp)
        return -ENODEV;

    while (waited < timeout_ms)
    {
        old_fs = get_fs();
        set_fs(KERNEL_DS);
        ret = vfs_read(fp, buf, maxlen, &fp->f_pos);
        set_fs(old_fs);
        if (ret > 0)
            return ret;
        if (ret < 0)
            return ret;
        msleep(poll_ms);
        waited += poll_ms;
    }
    return 0; /* 超时 */
}

/* ======================== 串口帧封装 ======================== */

/**
 * dgus_send_frame - 向串口屏发送一帧命令
 * @dev:      音频设备结构体（需提供 serial_fp）
 * @cmd:      命令字节 (如 DGUS_CMD_WRITE_VP)
 * @data:     命令后的数据（可为 NULL）
 * @data_len: 数据长度（不含命令字节）
 * 构造完整的串口帧（帧头+长度+命令+数据）并通过串口发送。
 * 返回: 0 成功，负值失败
 */
static int dgus_send_frame(struct sw831_audio_dev *dev, u8 cmd,
                           const u8 *data, unsigned int data_len)
{
    struct dgus_frame frame;
    unsigned int total_len;

    if (!dev->serial_fp)
        return -ENODEV;

    frame.head = cpu_to_be16(DGUS_FRAME_HEAD);
    frame.len = data_len + 1; /* +1 为命令字节 */
    frame.cmd = cmd;
    if (data && data_len)
        memcpy(frame.data, data, data_len);

    total_len = 3 + data_len; /* 帧头2 + 长度1 + 命令1 + 数据 */
    return serial_send_raw(dev->serial_fp, (const char *)&frame, total_len);
}

/**
 * dgus_read_response - 读取串口屏的应答帧（自动同步帧头）
 * @dev:   音频设备结构体
 * @buf:   输出缓冲区（存放有效数据部分）
 * @maxlen: 最大数据长度
 * @timeout_ms: 超时时间（毫秒）
 * 返回: 实际读取的数据字节数，负值失败
 */
static int dgus_read_response(struct sw831_audio_dev *dev, u8 *buf,
                              unsigned int maxlen, unsigned int timeout_ms)
{
    u8 head[2];
    unsigned int waited = 0;
    const unsigned int poll_ms = 5;
    ssize_t ret;

    while (waited < timeout_ms)
    {
        /* 等待帧头 5A A5 */
        ret = serial_recv_raw(dev->serial_fp, head, 1, poll_ms);
        if (ret == 1 && head[0] == 0x5A)
        {
            ret = serial_recv_raw(dev->serial_fp, head + 1, 1, poll_ms);
            if (ret == 1 && head[1] == 0xA5)
            {
                u8 len;
                ret = serial_recv_raw(dev->serial_fp, &len, 1, poll_ms);
                if (ret == 1)
                {
                    if (len > maxlen)
                        len = maxlen;
                    ret = serial_recv_raw(dev->serial_fp, buf, len,
                                          poll_ms * len);
                    return (ret > 0) ? ret : -ETIMEDOUT;
                }
            }
        }
        msleep(poll_ms);
        waited += poll_ms;
    }
    return -ETIMEDOUT;
}

/* ======================== 串口配置 ======================== */

/**
 * serial_configure - 配置串口参数（115200, 8N1）
 * @fp: 已打开的串口文件句柄
 * 返回: 0 成功，负值失败
 */
static int serial_configure(struct file *fp)
{
    struct termios tmp;
    mm_segment_t old_fs;
    int ret = 0;

    old_fs = get_fs();
    set_fs(KERNEL_DS);
    memset(&tmp, 0, sizeof(tmp));
    tmp.c_cflag = B115200 | CS8 | CREAD | CLOCAL;
    tmp.c_cc[VMIN] = 0;
    tmp.c_cc[VTIME] = 1; /* 100ms 超时 */
    if (fp->f_op->unlocked_ioctl)
        ret = fp->f_op->unlocked_ioctl(fp, TCSETS, (unsigned long)&tmp);
    set_fs(old_fs);
    return ret;
}

/* ======================== 自动探测串口屏 ======================== */

/**
 * sw831_probe_dgus_screen - 自动查找串口屏连接的 CH343 串口
 * @dev: 音频设备结构体
 *
 * CH343 四串口芯片通常生成 /dev/ttyCH343USB0~3 四个设备节点。
 * 本函数依次打开这些节点，配置串口，发送串口读版本命令，
 * 根据有效应答确定屏幕所在的端口。
 * 找到后将文件句柄保存到 dev->serial_fp。
 *
 * 返回: 0 成功，负值失败（未找到屏）
 */
int sw831_probe_dgus_screen(struct sw831_audio_dev *dev)
{
    char tty_path[64];
    int i;
    struct file *fp = NULL;
    mm_segment_t old_fs;
    /* 串口读 GUI 版本命令：5A A5 03 83 00 0F 01 */
    const unsigned char cmd[] = "\x5A\xA5\x03\x83\x00\x0F\x01";
    unsigned char resp[16];
    int found = -ENODEV;

    /* 扫描 4 个可能的 CH343 节点 */
    for (i = 0; i < 4; i++)
    {
        snprintf(tty_path, sizeof(tty_path), "/dev/ttyCH343USB%d", i);

        /* 打开设备文件 */
        old_fs = get_fs();
        set_fs(KERNEL_DS);
        fp = filp_open(tty_path, O_RDWR | O_NOCTTY | O_NONBLOCK, 0);
        set_fs(old_fs);
        if (IS_ERR(fp))
        {
            dev_dbg(&dev->pdev->dev, "%s not available\n", tty_path);
            continue;
        }

        /* 发送读版本命令（无需预先配置串口，使用设备默认参数） */
        {
            ssize_t ret;
            old_fs = get_fs();
            set_fs(KERNEL_DS);
            ret = vfs_write(fp, cmd, sizeof(cmd) - 1, &fp->f_pos);
            set_fs(old_fs);
            if (ret != sizeof(cmd) - 1)
            {
                dev_dbg(&dev->pdev->dev, "%s write fail\n", tty_path);
                filp_close(fp, NULL);
                continue;
            }
        }

        /* 等待应答并验证 */
        msleep(100);
        {
            ssize_t ret;
            old_fs = get_fs();
            set_fs(KERNEL_DS);
            ret = vfs_read(fp, resp, sizeof(resp), &fp->f_pos);
            set_fs(old_fs);
            dev_info(&dev->pdev->dev, "sw831_probe_dgus_screen read %x, %x, %x, %x, %x, %x, %x, %x, %x, %x\n", 
                resp[0], resp[1], resp[2], resp[3], resp[4], resp[5], resp[6], resp[7], resp[8], resp[9]);
            if (ret >= 7 && resp[0] == 0x5A && resp[1] == 0xA5 &&
                resp[3] == 0x83)
            {
                u16 version = (resp[4] << 8) | resp[5];
                dev_info(&dev->pdev->dev,
                         "DGUS screen found on %s, GUI version %u\n",
                         tty_path, version);
                dev->serial_fp = fp; /* 保存文件句柄 */
                found = 0;           /* 标记成功 */
                break;
            }
            else
            {
                dev_dbg(&dev->pdev->dev, "%s no valid response\n", tty_path);
                filp_close(fp, NULL);
            }
        }
    }

    if (found == 0)
        dev_info(&dev->pdev->dev, "DGUS screen initialized successfully\n");
    else
        dev_warn(&dev->pdev->dev, "DGUS screen not found on any ttyCH343USB0..3\n");

    return found;
}
EXPORT_SYMBOL_GPL(sw831_probe_dgus_screen);

/* ======================== 高级操作接口 ======================== */

/**
 * dgus_set_page - 切换串口屏当前显示页面
 * @dev:     音频设备结构体
 * @page_id: 页面 ID（0~255，由 DGUS 工程决定）
 * 返回: 0 成功，负值失败
 */
int dgus_set_page(struct sw831_audio_dev *dev, u16 page_id)
{
    u8 data[2];
    data[0] = (page_id >> 8) & 0xFF;
    data[1] = page_id & 0xFF;
    return dgus_send_frame(dev, DGUS_CMD_SET_PAGE, data, 2);
}
EXPORT_SYMBOL_GPL(dgus_set_page);

/**
 * dgus_write_vp - 写数据到串口屏变量存储器
 * @dev:      音频设备结构体
 * @addr:     变量地址 (16 位，0x0000~0xFFFF)
 * @data:     要写入的字数组（16 位）
 * @word_len: 字数（不是字节数）
 * 返回: 0 成功，负值失败
 */
int dgus_write_vp(struct sw831_audio_dev *dev, u16 addr,
                  const u16 *data, unsigned int word_len)
{
    u8 frame[256 + 2];
    unsigned int i;

    if (word_len * 2 + 2 > sizeof(frame))
        return -EINVAL;

    frame[0] = (addr >> 8) & 0xFF;
    frame[1] = addr & 0xFF;
    for (i = 0; i < word_len; i++)
    {
        frame[2 + i * 2] = (data[i] >> 8) & 0xFF;
        frame[2 + i * 2 + 1] = data[i] & 0xFF;
    }
    return dgus_send_frame(dev, DGUS_CMD_WRITE_VP, frame, 2 + word_len * 2);
}
EXPORT_SYMBOL_GPL(dgus_write_vp);

/**
 * dgus_read_vp - 从串口屏变量存储器读取数据
 * @dev:      音频设备结构体
 * @addr:     变量地址
 * @word_len: 要读取的字数
 * @buf:      输出缓冲区，存放读取的字（16 位），调用者需分配足够空间
 * 返回: 实际读取的字数，负值失败
 */
int dgus_read_vp(struct sw831_audio_dev *dev, u16 addr,
                 unsigned int word_len, u16 *buf)
{
    u8 send_data[4];
    u8 recv[256];
    unsigned int i = 0;
    int ret;

    send_data[0] = (addr >> 8) & 0xFF;
    send_data[1] = addr & 0xFF;
    send_data[2] = (word_len >> 8) & 0xFF;
    send_data[3] = word_len & 0xFF;

    ret = dgus_send_frame(dev, DGUS_CMD_READ_VP, send_data, 4);
    if (ret < 0)
        return ret;

    ret = dgus_read_response(dev, recv, word_len * 2, 200);
    if (ret < 0)
        return ret;

    for (i = 0; i < word_len && (i * 2 + 1) < ret; i++)
        buf[i] = (recv[i * 2] << 8) | recv[i * 2 + 1];

    return word_len;
}
EXPORT_SYMBOL_GPL(dgus_read_vp);

/**
 * dgus_write_text - 在指定变量地址显示 ASCII 字符串
 * @dev:  音频设备结构体
 * @addr: 文本显示控件的 VP 地址
 * @str:  要显示的字符串（以 '\0' 结尾）
 * 返回: 0 成功，负值失败
 */
int dgus_write_text(struct sw831_audio_dev *dev, u16 addr, const char *str)
{
    unsigned int len = strlen(str);
    u8 frame[256];

    if (len + 2 > sizeof(frame))
        return -EINVAL;

    frame[0] = (addr >> 8) & 0xFF;
    frame[1] = addr & 0xFF;
    memcpy(frame + 2, str, len);
    return dgus_send_frame(dev, DGUS_CMD_WRITE_TEXT, frame, len + 2);
}
EXPORT_SYMBOL_GPL(dgus_write_text);

static dev_t sw831_screen_devno;
static struct cdev sw831_screen_cdev;
static struct class *sw831_screen_class;
static struct device *sw831_screen_device;
static struct sw831_audio_dev *screen_dev; // 全局指针用于文件操作

/* 文件操作回调 */
static int screen_open(struct inode *inode, struct file *filp)
{
    if (!screen_dev || !screen_dev->serial_fp)
        return -ENODEV;
    filp->private_data = screen_dev;
    return 0;
}

static int screen_release(struct inode *inode, struct file *filp)
{
    return 0;
}

/**
 * screen_write - 向串口屏发送原始数据
 * 数据直接通过内核串口句柄发送，应用层可发送任意串口帧
 */
static ssize_t screen_write(struct file *filp, const char __user *buf,
                            size_t count, loff_t *pos)
{
    struct sw831_audio_dev *dev = filp->private_data;
    char *kbuf;
    ssize_t ret;

    if (!dev->serial_fp)
        return -ENODEV;

    kbuf = kmalloc(count, GFP_KERNEL);
    if (!kbuf)
        return -ENOMEM;

    if (copy_from_user(kbuf, buf, count))
    {
        kfree(kbuf);
        return -EFAULT;
    }

    ret = serial_send_raw(dev->serial_fp, kbuf, count); // 使用已有发送函数
    kfree(kbuf);
    return (ret < 0) ? ret : count;
}

/**
 * screen_read - 从串口屏接收数据
 * 阻塞等待直到收到数据或超时
 */
static ssize_t screen_read(struct file *filp, char __user *buf,
                           size_t count, loff_t *pos)
{
    struct sw831_audio_dev *dev = filp->private_data;
    char *kbuf;
    ssize_t ret;

    if (!dev->serial_fp)
        return -ENODEV;

    kbuf = kmalloc(count, GFP_KERNEL);
    if (!kbuf)
        return -ENOMEM;

    ret = serial_recv_raw(dev->serial_fp, kbuf, count, 500); // 500ms 超时
    if (ret > 0)
    {
        if (copy_to_user(buf, kbuf, ret))
            ret = -EFAULT;
    }
    kfree(kbuf);
    return ret;
}

static const struct file_operations sw831_screen_fops = {
    .owner = THIS_MODULE,
    .open = screen_open,
    .release = screen_release,
    .write = screen_write,
    .read = screen_read,
};

/**
 * sw831_screen_create_cdev - 创建 /dev/sw831_screen 字符设备
 * @dev: 音频设备结构体
 *
 * 成功返回 0，失败返回负值。会在 /dev 下生成节点，应用层通过读写该节点
 * 控制串口屏。
 */
int sw831_screen_create_cdev(struct sw831_audio_dev *dev)
{
    int ret;

    /* 分配设备号 */
    ret = alloc_chrdev_region(&sw831_screen_devno, 0, 1, "sw831_screen");
    if (ret < 0)
    {
        dev_err(&dev->pdev->dev, "alloc_chrdev_region failed for screen\n");
        return ret;
    }

    cdev_init(&sw831_screen_cdev, &sw831_screen_fops);
    sw831_screen_cdev.owner = THIS_MODULE;
    ret = cdev_add(&sw831_screen_cdev, sw831_screen_devno, 1);
    if (ret < 0)
    {
        dev_err(&dev->pdev->dev, "cdev_add failed for screen\n");
        goto err_unregister;
    }

    sw831_screen_class = class_create(THIS_MODULE, "sw831_screen");
    if (IS_ERR(sw831_screen_class))
    {
        ret = PTR_ERR(sw831_screen_class);
        goto err_del_cdev;
    }

    sw831_screen_device = device_create(sw831_screen_class, NULL,
                                        sw831_screen_devno, dev,
                                        "sw831_screen");
    if (IS_ERR(sw831_screen_device))
    {
        ret = PTR_ERR(sw831_screen_device);
        goto err_destroy_class;
    }

    screen_dev = dev; /* 记录全局设备指针，供 open 回调使用 */
    dev_info(&dev->pdev->dev, "/dev/sw831_screen created\n");
    return 0;

err_destroy_class:
    class_destroy(sw831_screen_class);
err_del_cdev:
    cdev_del(&sw831_screen_cdev);
err_unregister:
    unregister_chrdev_region(sw831_screen_devno, 1);
    return ret;
}

/**
 * sw831_screen_destroy_cdev - 销毁 /dev/sw831_screen 设备
 */
void sw831_screen_destroy_cdev(void)
{
    if (sw831_screen_device)
    {
        device_destroy(sw831_screen_class, sw831_screen_devno);
        sw831_screen_device = NULL;
    }
    if (sw831_screen_class)
    {
        class_destroy(sw831_screen_class);
        sw831_screen_class = NULL;
    }
    cdev_del(&sw831_screen_cdev);
    unregister_chrdev_region(sw831_screen_devno, 1);
    screen_dev = NULL;
}

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("SW831 Serial Screen (DGUS) Interface");
MODULE_AUTHOR("Developer");