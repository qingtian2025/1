/**
 * spi_fpga_test.c - 通过 SPI 读写 FPGA 寄存器（无 PCIe 版本，模式0），for test SPI driver only
 * 确认 CH341F 驱动已加载，出现 SPI 设备节点，lsmod | grep -E "ch341|spi_ch341"，lsusb | grep -i "ch34"，ls -l /dev/spidev* 例如：/dev/spidev0.0
 *
 * 功能：使用 SPI 8 位传输模式（每个字 1 字节），读写 FPGA 内部的 16 位寄存器。
 *     适用于 CH341F 等仅支持 8 位 SPI 模式的桥接芯片。
 *
 * 通信协议（与 FPGA 约定，小端字节序）：
 *   - 读操作：发送 4 字节（16 位命令字(0x8001) + 16 位地址），然后接收 2 字节（16 位数据）。
 *   - 写操作：发送 6 字节（16 位命令字(0x4001) + 16 位地址 + 16 位数据）。
 *
 * 命令字格式：
 *   - 读命令字：bit15=1, bit14=0, 低6位表示要读取的 16 位数据个数（通常为 1）。
 *   - 写命令字：bit15=0, bit14=1, 低6位表示要写入的 16 位数据个数（通常为 1）。
 *
 * 编译: gcc -o spi_fpga_test spi_fpga_test.c
 * 运行: sudo ./spi_fpga_test
 *
 * 使用内核自带的 spidev_test 工具（需要编译，源码在内核 tools/spi/ 目录）工具手动测试
 * # 构造读版本号的原始数据（根据协议：0x8001 + 0x0000）
 * # 发送 4 字节，接收 4 字节
 * ./spidev_test -D /dev/spidev0.0 -s 1000000 -v -p "\x01\x80\x00\x00"
 * 注意字节序：\x01\x80 是命令字 0x8001 的小端表示（低字节0x01，高字节0x80）。如果返回数据最后两个字节非零，则说明读成功
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/spi/spidev.h>

/* ======================== SPI 设备及参数配置 ======================== */
#define SPI_DEVICE "/dev/spidev0.0" /* SPI 设备节点，实际根据硬件连接调整 */
#define SPI_MODE 0                  /* SPI 模式0：CPOL=0, CPHA=0（空闲低电平，第一个边沿采样）*/
#define SPI_BPW 8                   /* 每个 SPI 字为 8 位（字节传输）*/
#define SPI_SPEED 1000000           /* SPI 时钟频率 1 MHz */

/* FPGA 寄存器地址 */
#define REG_VERSION 0x0000 /* 版本号（只读）*/
#define REG_DATE 0x0005    /* 日期（只读）*/
#define REG_RELAY 0x0020   /* 继电器掩码（只写）*/

/* ======================== 协议辅助函数 ======================== */

/**
 * 构建读命令字
 * @param count 要读取的 16 位数据个数（1~63）
 * @return 16 位命令字，小端序将在发送时拆分
 */
static inline uint16_t build_read_cmd(uint8_t count)
{
    return 0x80 | (count & 0x3F);
}

/**
 * 构建写命令字
 * @param count 要写入的 16 位数据个数（1~63）
 * @return 16 位命令字
 */
static inline uint16_t build_write_cmd(uint8_t count)
{
    return 0x40 | (count & 0x3F);
}

/* ======================== SPI 读写函数（8位传输，16位寄存器） ======================== */

/**
 * 写入一个 16 位寄存器
 * @param fd   SPI 设备文件描述符
 * @param addr 16 位寄存器地址
 * @param val  要写入的 16 位值
 * @return 0 成功，-1 失败
 */
int spi_write_reg16(int fd, uint16_t addr, uint16_t val)
{
    uint8_t tx[6]; /* 发送缓冲区，共 6 字节 */
    uint16_t cmd;

    cmd = build_write_cmd(1); /* 写入 1 个 16 位数据 */

    /* 小端序填充（低字节在前）*/
    tx[0] = cmd & 0xFF;         /* 命令字低字节 */
    tx[1] = (cmd >> 8) & 0xFF;  /* 命令字高字节 */
    tx[2] = addr & 0xFF;        /* 地址低字节 */
    tx[3] = (addr >> 8) & 0xFF; /* 地址高字节 */
    tx[4] = val & 0xFF;         /* 数据低字节 */
    tx[5] = (val >> 8) & 0xFF;  /* 数据高字节 */

    /* 构造 SPI 传输结构 */
    struct spi_ioc_transfer tr = {
        .tx_buf = (unsigned long)tx, /* 发送缓冲区指针 */
        .len = 6,                    /* 总字节数 */
        .speed_hz = SPI_SPEED,
        .bits_per_word = SPI_BPW, /* 8 位传输 */
    };

    /* 执行 SPI 传输（全双工，但此处不关心接收数据）*/
    if (ioctl(fd, SPI_IOC_MESSAGE(1), &tr) < 1)
    {
        perror("SPI write failed");
        return -1;
    }
    return 0;
}

/**
 * 读取一个 16 位寄存器
 * @param fd   SPI 设备文件描述符
 * @param addr 16 位寄存器地址
 * @param val  输出参数，存放读取到的 16 位值
 * @return 0 成功，-1 失败
 */
int spi_read_reg16(int fd, uint16_t addr, uint16_t *val)
{
    uint8_t tx[4]; /* 发送缓冲区：命令字2字节 + 地址2字节 */
    uint8_t rx[2]; /* 接收缓冲区：2字节数据 */
    uint16_t cmd;

    cmd = build_read_cmd(1); /* 读取 1 个 16 位数据 */

    /* 小端序填充发送数据 */
    tx[0] = cmd & 0xFF;
    tx[1] = (cmd >> 8) & 0xFF;
    tx[2] = addr & 0xFF;
    tx[3] = (addr >> 8) & 0xFF;

    /* 构造传输结构，同时发送和接收 */
    struct spi_ioc_transfer tr = {
        .tx_buf = (unsigned long)tx,
        .rx_buf = (unsigned long)rx,
        .len = 4,
        .speed_hz = SPI_SPEED,
        .bits_per_word = SPI_BPW,
    };

    if (ioctl(fd, SPI_IOC_MESSAGE(1), &tr) < 1)
    {
        perror("SPI read failed");
        return -1;
    }

    /* 将接收到的两个字节组合成 16 位小端值 */
    *val = (rx[1] << 8) | rx[0];
    return 0;
}

/* ======================== 辅助：解析 FPGA 日期寄存器 ======================== */

/**
 * 解析 FPGA 日期寄存器的位域
 * 寄存器位定义：
 *   bit0~bit4 : 日 (1~31)
 *   bit5~bit8 : 月 (1~12)
 *   bit9~bit15: 年 (0~127，实际年份 = 2000 + 年)
 */
void parse_date(uint16_t date, int *year, int *month, int *day)
{
    *day = date & 0x001F;                  /* 低 5 位 */
    *month = (date >> 5) & 0x000F;         /* 第5-8位 */
    *year = ((date >> 9) & 0x007F) + 2000; /* 高 7 位，加上基准年 */
}

/* ======================== 主函数：测试 FPGA 寄存器读写 ======================== */
int main(void)
{
    int fd;
    uint16_t version, date_val;
    int year, month, day;

    /* 1. 打开 SPI 设备节点 */
    fd = open(SPI_DEVICE, O_RDWR);
    if (fd < 0)
    {
        perror("Failed to open SPI device");
        return 1;
    }

    /* 2. 配置 SPI 模式、位宽、速度 */
    uint8_t mode = SPI_MODE;
    if (ioctl(fd, SPI_IOC_WR_MODE, &mode) < 0)
    {
        perror("Failed to set SPI mode");
        close(fd);
        return 1;
    }
    uint8_t bpw = SPI_BPW;
    if (ioctl(fd, SPI_IOC_WR_BITS_PER_WORD, &bpw) < 0)
    {
        perror("Failed to set bits per word");
        close(fd);
        return 1;
    }
    uint32_t speed = SPI_SPEED;
    if (ioctl(fd, SPI_IOC_WR_MAX_SPEED_HZ, &speed) < 0)
    {
        perror("Failed to set SPI speed");
        close(fd);
        return 1;
    }

    printf("SPI device %s configured: mode=%d, bits_per_word=%d, speed=%d Hz\n",
           SPI_DEVICE, SPI_MODE, SPI_BPW, SPI_SPEED);

    /* 3. 读取 FPGA 版本号*/
    if (spi_read_reg16(fd, REG_VERSION, &version) == 0)
    {
        printf("FPGA version: %d.%d\n", (version >> 8) & 0xFF, version & 0xFF);
    }
    else
    {
        fprintf(stderr, "Failed to read version\n");
        close(fd);
        return 1;
    }

    /* 4. 读取 FPGA 日期*/
    if (spi_read_reg16(fd, REG_DATE, &date_val) == 0)
    {
        parse_date(date_val, &year, &month, &day);
        printf("FPGA date: %04d-%02d-%02d\n", year, month, day);
    }
    else
    {
        fprintf(stderr, "Failed to read date\n");
        close(fd);
        return 1;
    }

    /* 5. （可选）测试写入继电器寄存器，默认注释以免误动作 */
    /*
    printf("Writing relay register (0x0020) with mask 0x3FF\n");
    if (spi_write_reg16(fd, REG_RELAY, 0x03FF) == 0) {
        printf("Write successful\n");
    } else {
        fprintf(stderr, "Write failed\n");
    }
    */

    close(fd);
    return 0;
}
