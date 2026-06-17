/**
 * spi_i2c_test.c - 通过 SPI 切换 I2C MUX，读写 ES8311 寄存器，for test SPI & I2C & ES8311 driver
 *
 * 功能概述：
 *   1. 使用 SPI 接口切换 FPGA 内部的 I2C 多路选择器，
 *      选择 0~9 通道中的一路。
 *   2. 切换后，通过 I2C 总线读取该通道上 ES8311 的芯片 ID（应为 0x8311）。
 *   3. 支持一次性扫描所有 10 个通道，输出每个通道的 ID 和状态。
 *   4. 额外支持：读取 FPGA 版本/日期、设置 I2C MUX 通道、控制继电器、读取增益寄存器、单通道测试等。
 *
 * 硬件依赖：
 *   - CH341F 等 USB 转 SPI/I2C 芯片，已加载 spidev 和 i2c-dev 驱动
 *   - SPI 设备节点：/dev/spidev0.0（可根据实际修改宏 SPI_DEVICE），lsmod | grep -E "ch341|spi_ch341"，lsusb | grep -i "ch34"，ls -l /dev/spidev* 例如：/dev/spidev0.0
 *   - I2C 总线节点：/dev/i2c-N（程序支持自动探测或手动指定），lsmod | grep -E "i2c_ch341|ch341"，lsusb | grep -i "ch34"，i2cdetect -l / i2c-tools
 *
 * 编译：gcc -o spi_i2c_test spi_i2c_test.c
 * 运行：sudo ./spi_i2c_test [选项]
 *
 * 选项说明：
 *   -s           一次性扫描所有通道的 ES8311 ID（核心功能）
 *   -m <ch>      设置 I2C MUX 通道（0-9），写入 FPGA 寄存器 0x0010
 *   -r <mask>    控制继电器掩码（0-0x3FF），写入 FPGA 寄存器 0x0020
 *   -g           读取增益寄存器 0x0015（显示通道号和增益值）
 *   -e <ch>      测试单个通道的 ES8311（读取 ID，可选设置音量）
 *   -d <vol>     设置 DAC 音量（0-255），与 -e 配合使用
 *   -b <bus>     指定 I2C 总线号（如 1 代表 /dev/i2c-1），不指定则自动探测
 *   -v           详细输出（打印调试信息）
 *   -h           显示帮助
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <linux/spi/spidev.h>
#include <linux/i2c-dev.h>
#include <errno.h>
#include <getopt.h>

/* ========================== 硬件配置宏 ========================== */
/* SPI 设备节点：根据实际系统修改，通常为 /dev/spidev0.0 */
#define SPI_DEVICE "/dev/spidev0.0"
// #define SPI_DEVICE "/dev/spidev0.1"
// #define SPI_DEVICE "/dev/spidev0.2"
/* SPI 模式 0 (CPOL=0, CPHA=0)，与 CH341F 硬件匹配 */
#define SPI_MODE 0
/* 每个 SPI 字为 8 位（字节传输），CH341F 只支持 8 位模式 */
#define SPI_BPW 8
/* SPI 时钟频率 1 MHz，可根据需要调整 */
#define SPI_SPEED 1000000

/* FPGA 寄存器地址（16 位，与驱动定义一致）*/
#define FPGA_REG_VER_NUM 0x0000  /* 版本号（只读）*/
#define FPGA_REG_VER_DATE 0x0005 /* 日期（只读）*/
#define FPGA_REG_I2C_MUX 0x0010  /* I2C MUX 通道选择（只写，低4位有效）*/
#define FPGA_REG_GAIN 0x0015     /* 增益（只读，低8位通道号，高8位增益值）*/
#define FPGA_REG_RELAY 0x0020    /* 继电器控制（只写，低4位，写入通道号）*/

/* ES8311 I2C 从机地址及寄存器 */
#define ES8311_I2C_ADDR 0x18 /* 7位地址 */
#define ES8311_CHIP_ID1 0xFD /* 芯片 ID 高字节（应为 0x83）*/
#define ES8311_CHIP_ID2 0xFE /* 芯片 ID 低字节（应为 0x11）*/

/* ========================== 全局变量 ========================== */
static int verbose = 1; /* 详细输出标志 */
static int spi_fd = -1; /* SPI 设备文件描述符 */
static int i2c_fd = -1; /* I2C 设备文件描述符（仅当需要 I2C 操作时打开）*/

/* ========================== SPI 辅助函数 ========================== */

/**
 * 构建读命令字（16 位）
 * 协议：bit7=1, bit6=0, 低6位表示要读取的 16 位数据个数
 * @param count 要读取的 16 位数据个数（1~63）
 * @return 16 位命令字（小端序将在发送时拆分）
 */
static inline uint16_t build_read_cmd(uint8_t count)
{
    return 0x80 | (count & 0x3F);
}

/**
 * 构建写命令字（16 位）
 * 协议：bit7=0, bit6=1, 低6位表示要写入的 16 位数据个数
 * @param count 要写入的 16 位数据个数（1~63）
 * @return 16 位命令字
 */
static inline uint16_t build_write_cmd(uint8_t count)
{
    return 0x40 | (count & 0x3F);
}

/**
 * 初始化 SPI 设备：打开设备节点并配置模式、位宽、速度
 * @return 0 成功，-1 失败
 */
static int spi_init(void)
{
    spi_fd = open(SPI_DEVICE, O_RDWR);
    if (spi_fd < 0)
    {
        perror("Failed to open SPI device");
        return -1;
    }
    /* 设置 SPI 模式 */
    uint8_t mode = SPI_MODE;
    if (ioctl(spi_fd, SPI_IOC_WR_MODE, &mode) < 0)
    {
        perror("Failed to set SPI mode");
        close(spi_fd);
        return -1;
    }
    /* 设置位宽（8 位）*/
    uint8_t bpw = SPI_BPW;
    if (ioctl(spi_fd, SPI_IOC_WR_BITS_PER_WORD, &bpw) < 0)
    {
        perror("Failed to set bits per word");
        close(spi_fd);
        return -1;
    }
    /* 设置时钟频率 */
    uint32_t speed = SPI_SPEED;
    if (ioctl(spi_fd, SPI_IOC_WR_MAX_SPEED_HZ, &speed) < 0)
    {
        perror("Failed to set SPI speed");
        close(spi_fd);
        return -1;
    }
    if (verbose)
        printf("SPI initialized: %s, mode=%d, bpw=%d, speed=%d\n",
               SPI_DEVICE, SPI_MODE, SPI_BPW, SPI_SPEED);
    return 0;
}

/**
 * 原始 SPI 写函数：发送任意字节数据（全双工，但不关心接收）
 * @param tx_buf 发送缓冲区指针
 * @param len    字节数
 * @return 0 成功，-1 失败
 */
static int spi_write_raw(const uint8_t *tx_buf, size_t len)
{
    struct spi_ioc_transfer tr = {
        .tx_buf = (unsigned long)tx_buf,
        .len = len,
        .speed_hz = SPI_SPEED,
        .bits_per_word = SPI_BPW,
    };
    if (ioctl(spi_fd, SPI_IOC_MESSAGE(1), &tr) < 1)
    {
        perror("SPI write failed");
        return -1;
    }
    return 0;
}

/**
 * 向 FPGA 写入一个 16 位寄存器（小端字节序）
 * @param addr 16 位寄存器地址
 * @param val  要写入的 16 位值
 * @return 0 成功，-1 失败
 */
static int spi_write_reg16(uint16_t addr, uint16_t val)
{
    int i;
    uint8_t tx[6]; /* 命令字2 + 地址2 + 数据2 */
    uint16_t cmd = build_write_cmd(1);
    /* 小端填充：低字节在前 */
    tx[0] = (cmd >> 8) & 0xFF;
    tx[1] = cmd & 0xFF;
    tx[2] = (addr >> 8) & 0xFF;
    tx[3] = addr & 0xFF;
    tx[4] = (val >> 8) & 0xFF;
    tx[5] = val & 0xFF;
    printf("SPI write TX: ");
    for (i = 0; i < 6; i++)
    {
        printf("0x%02X ", tx[i]);
    }
    printf("\n");
    return spi_write_raw(tx, 6);
}

/**
 * 从 FPGA 读取一个 16 位寄存器
 * @param addr 16 位寄存器地址
 * @param val  输出读取到的值
 * @return 0 成功，-1 失败
 */
static int spi_read_reg16(uint16_t addr, uint16_t *val)
{
    uint8_t tx[4]; /* 命令字2 + 地址2 */
    uint8_t rx[2]; /* 接收数据2字节 */
    uint16_t cmd = build_read_cmd(1);
    tx[0] = (cmd >> 8) & 0xFF;
    tx[1] = cmd & 0xFF;
    tx[2] = (addr >> 8) & 0xFF;
    tx[3] = addr & 0xFF;
    struct spi_ioc_transfer tr = {
        .tx_buf = (unsigned long)tx,
        .rx_buf = (unsigned long)rx,
        .len = 4,
        .speed_hz = SPI_SPEED,
        .bits_per_word = SPI_BPW,
    };
    if (ioctl(spi_fd, SPI_IOC_MESSAGE(1), &tr) < 1)
    {
        perror("SPI read failed");
        return -1;
    }
    *val = (rx[1] << 8) | rx[0]; /* 小端组合：高字节左移8位 + 低字节 */
    return 0;
}

/**
 * 通过 SPI 读取 16 位寄存器（方案一：写地址 + 读数据）
 * @param addr 16 位寄存器地址
 * @param val  输出读取的值
 * @return 0 成功，-1 失败
 */
int spi_read_reg16_v1(uint16_t addr, uint16_t *val)
{
    uint8_t tx_addr[4]; /* 写地址的命令：命令字 + 地址 */
    uint8_t rx_data[2]; /* 接收数据 2 字节 */
    uint16_t cmd = build_read_cmd(1);
    struct spi_ioc_transfer tr[2];
    int ret;

    /* 步骤1：发送地址（写命令字 + 地址，无 rx_buf） */
    tx_addr[0] = (cmd >> 8) & 0xFF;
    tx_addr[1] = cmd & 0xFF;
    tx_addr[2] = (addr >> 8) & 0xFF;
    tx_addr[3] = addr & 0xFF;
    memset(&tr[0], 0, sizeof(tr[0]));
    tr[0].tx_buf = (unsigned long)tx_addr;
    tr[0].len = 4;
    tr[0].speed_hz = SPI_SPEED;
    tr[0].bits_per_word = SPI_BPW;

    /* 步骤2：读取数据（发送填充字节维持时钟，同时接收数据） */
    memset(&tr[1], 0, sizeof(tr[1]));
    tr[1].rx_buf = (unsigned long)rx_data;
    tr[1].len = 2;
    tr[1].speed_hz = SPI_SPEED;
    tr[1].bits_per_word = SPI_BPW;

    /* 执行两个传输（CS 在整个过程中保持低电平） */
    ret = ioctl(spi_fd, SPI_IOC_MESSAGE(2), tr);
    if (ret < 2)
    {
        perror("SPI read failed");
        return -1;
    }

    *val = (rx_data[1] << 8) | rx_data[0];
    return 0;
}

/**
 * 通过 SPI 读取 16 位寄存器（方案二：合并传输）
 * @param addr 16 位寄存器地址
 * @param val  输出读取的值
 * @return 0 成功，-1 失败
 */
int spi_read_reg16_v2(uint16_t addr, uint16_t *val)
{
    uint8_t tx_buf[6]; /* 命令字(2) + 地址(2) + 填充(2) */
    uint8_t rx_buf[6]; /* 接收 6 字节（包含环回和有效数据） */
    uint16_t cmd = build_read_cmd(1);
    struct spi_ioc_transfer tr;
    int ret;
    int i;

    /* 构造发送缓冲区 */
    tx_buf[0] = (cmd >> 8) & 0xFF;
    tx_buf[1] = cmd & 0xFF;
    tx_buf[2] = (addr >> 8) & 0xFF;
    tx_buf[3] = addr & 0xFF;
    tx_buf[4] = 0x00; /* 填充字节1（可为任意值） */
    tx_buf[5] = 0x00; /* 填充字节2（可为任意值） */

    printf("SPI read TX: ");
    for (i = 0; i < 6; i++)
    {
        printf("0x%02X ", tx_buf[i]);
    }
    printf("\n");

    memset(&tr, 0, sizeof(tr));
    tr.tx_buf = (unsigned long)tx_buf;
    tr.rx_buf = (unsigned long)rx_buf;
    tr.len = 6; /* 发送 6 字节，同时接收 2 字节有效数据 */
    tr.speed_hz = SPI_SPEED;
    tr.bits_per_word = SPI_BPW;

    ret = ioctl(spi_fd, SPI_IOC_MESSAGE(1), &tr);
    if (ret < 1)
    {
        perror("SPI read failed");
        return -1;
    }

    printf("SPI read RX: ");
    for (i = 0; i < 6; i++)
    {
        printf("0x%02X ", rx_buf[i]);
    }
    printf("\n");

    /* 注意：接收到的 rx_buf 中，有效数据通常位于最后 2 字节，但具体位置取决于 FPGA 协议 */
    /* 假设 FPGA 在发送完地址后的第 2 个时钟周期开始返回数据，则 rx_buf[2] 和 rx_buf[3] 是有效数据 */
    /* 以下示例假设 rx_buf 前 4 字节是发送命令的环回，后 2 字节是有效数据 */
#if 0
    *val = (rx_buf[5] << 8) | rx_buf[4];  /* 根据实际波形调整索引 */
	printf("Combined value: 0x%04X (%d)\n", *val, *val);
#else
    *val = (rx_buf[4] << 8) | rx_buf[5]; /* 根据实际波形调整索引 */
    printf("Combined value: 0x%04X (%d)\n", *val, *val);
#endif
    return 0;
}

#if 0
/**
 * 模拟内核驱动中的 sw831_select_i2c_channel 函数
 * 通过 SPI 发送 2 字节命令：0x01 + 通道号（低4位），用于切换 FPGA 内部的 I2C MUX
 * @param channel 目标通道号（0~9）
 * @return 0 成功，-1 失败
 */
static int spi_select_i2c_channel(int channel)
{
    if (channel < 0 || channel > 9)
    {
        fprintf(stderr, "Invalid channel: %d\n", channel);
        return -1;
    }
    uint8_t cmd[2] = {0x01, (uint8_t)(channel & 0x0F)};
    return spi_write_raw(cmd, 2);
}
#endif

/**
 * 通过 SPI 切换 I2C MUX 通道（使用 16 位寄存器写协议）
 * @param channel 目标通道号（0~9）
 * @return 0 成功，-1 失败
 */
static int spi_select_i2c_channel(int channel)
{
    if (channel < 0 || channel > 9)
    {
        fprintf(stderr, "Invalid channel: %d\n", channel);
        return -1;
    }
    printf("select channel : %d\n", channel);
    // 向 FPGA 寄存器 0x0010 写入通道号（低 4 位有效）
    return spi_write_reg16(FPGA_REG_I2C_MUX, (uint16_t)(channel & 0x0F));
}

/* ========================== FPGA 寄存器解析函数 ========================== */
/**
 * 解析版本号寄存器（地址 0x0000）
 * @param ver   原始 16 位值
 * @param maj   输出主版本号（高8位）
 * @param min   输出次版本号（低8位）
 */
static void parse_version(uint16_t ver, uint8_t *maj, uint8_t *min)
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
static void parse_date(uint16_t date, int *y, int *m, int *d)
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
 * 解析增益寄存器（地址 0x0015）
 * @param g     原始 16 位值
 * @param ch    输出通道号（低8位）
 * @param val   输出增益值（高8位，0-255）
 */
static void parse_gain(uint16_t g, uint8_t *ch, uint8_t *val)
{
    *ch = g & 0xFF;
    *val = (g >> 8) & 0xFF;
}

/* ========================== I2C 相关函数 ========================== */

/**
 * 初始化 I2C 设备：打开指定总线，并设置 ES8311 从机地址
 * @param bus I2C 总线号（例如 1 对应 /dev/i2c-1）
 * @return 0 成功，-1 失败
 */
static int i2c_init(int bus)
{
    char path[32];
    snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
    i2c_fd = open(path, O_RDWR);
    if (i2c_fd < 0)
    {
        perror("Failed to open I2C device");
        return -1;
    }
    /* 设置从机地址 */
    if (ioctl(i2c_fd, I2C_SLAVE, ES8311_I2C_ADDR) < 0)
    {
        perror("Failed to set I2C slave address");
        close(i2c_fd);
        i2c_fd = -1;
        return -1;
    }
    if (verbose)
        printf("I2C bus %d initialized\n", bus);
    return 0;
}

/**
 * 从 ES8311 读取一个字节寄存器
 * @param reg 寄存器地址
 * @param val 输出读取的值
 * @return 0 成功，-1 失败
 */
static int i2c_read_reg(uint8_t reg, uint8_t *val)
{
    if (write(i2c_fd, &reg, 1) != 1)
    {
        perror("I2C write register address failed");
        return -1;
    }
    if (read(i2c_fd, val, 1) != 1)
    {
        perror("I2C read data failed");
        return -1;
    }
    return 0;
}

/**
 * 向 ES8311 写入一个字节寄存器
 * @param reg 寄存器地址
 * @param val 写入值
 * @return 0 成功，-1 失败
 */
static int i2c_write_reg(uint8_t reg, uint8_t val)
{
    uint8_t buf[2] = {reg, val};
    if (write(i2c_fd, buf, 2) != 2)
    {
        perror("I2C write failed");
        return -1;
    }
    return 0;
}

/**
 * 读取 ES8311 的 16 位芯片 ID
 * @param id 输出 ID（应为 0x8311）
 * @return 0 成功，-1 失败
 */
static int i2c_read_chip_id(uint16_t *id)
{
    uint8_t id1, id2;
    if (i2c_read_reg(ES8311_CHIP_ID1, &id1) < 0)
        return -1;
    if (i2c_read_reg(ES8311_CHIP_ID2, &id2) < 0)
        return -1;
    *id = (id1 << 8) | id2;
    return 0;
}

/**
 * 自动探测可用的 I2C 总线（通过通道 0 读取 ES8311 ID 来判别）
 * 遍历总线 0~9，尝试打开并读取寄存器 0x4C，若读到 0x83 则认为该总线连接了 FPGA 的 I2C 接口
 * @return 找到的总线号，-1 表示未找到
 */
static int find_i2c_bus(void)
{
    for (int bus = 0; bus < 12; bus++)
    {
        printf("Auto-detecting I2C bus %d\n", bus);
        char path[32];
        snprintf(path, sizeof(path), "/dev/i2c-%d", bus);
        int fd = open(path, O_RDWR);
        if (fd < 0)
            continue;
        if (ioctl(fd, I2C_SLAVE, ES8311_I2C_ADDR) < 0)
        {
            close(fd);
            continue;
        }
        uint8_t reg = ES8311_CHIP_ID1;
        uint8_t id1;
#if 0
	if (write(fd, &reg, 1) == 1 && read(fd, &id1, 1) == 1 && id1 == 0x83)
        {
            close(fd);
            if (verbose)
                printf("Auto-detected I2C bus %d\n", bus);
            return bus;
        }
#else
        int ret;
        ret = write(fd, &reg, 1);
        if (ret != 1)
        {
            perror("write register address failed");
            close(fd);
            continue;
        }
        ret = read(fd, &id1, 1);
        if (ret != 1)
        {
            perror("read chip id failed");
            close(fd);
            continue;
        }
        if (id1 == 0x83)
        {
            // success
            close(fd);
            if (verbose)
                printf("Auto-detected I2C bus %d\n", bus);
            return bus;
        }
        else
        {
            fprintf(stderr, "Unexpected chip id: 0x%02x (expected 0x83)\n", id1);
            close(fd);
            continue;
        }
#endif
        close(fd);
    }
    return -1;
}

/* ========================== 核心功能实现 ========================== */

/**
 * 一次性扫描所有通道（0~9）的 ES8311 ID
 * 流程：依次通过 SPI 切换通道，然后通过 I2C 读取芯片 ID，打印结果
 */
static void scan_all_es8311_ids(void)
{
    printf("Scanning ES8311 on channels 0-9:\n");
    for (int ch = 0; ch <= 9; ch++)
    {
        /* 通过 SPI 切换 I2C MUX 到当前通道 */
        if (spi_select_i2c_channel(ch) < 0)
        {
            printf("Channel %d: SPI select failed\n", ch);
            continue;
        }
        /* 给 FPGA 内部 MUX 一点稳定时间（极短，最小化）*/
        usleep(100);
        uint16_t id;
        if (i2c_read_chip_id(&id) == 0)
        {
            printf("Channel %d: ID = 0x%04X %s\n", ch, id, (id == 0x8311) ? "(OK)" : "(bad)");
        }
        else
        {
            printf("Channel %d: I2C read failed\n", ch);
        }
    }
}

/**
 * 测试单个通道的 ES8311（读取 ID，可选设置 DAC 音量）
 * @param channel 目标通道号（0-9）
 * @param set_vol 是否设置音量（非 0 表示设置）
 * @param vol     音量值（0-255）
 * @return 0 成功，-1 失败
 */
static int test_one_channel(int channel, int set_vol, uint8_t vol)
{
    if (spi_select_i2c_channel(channel) < 0)
        return -1;
    usleep(100);
    uint16_t id;
    if (i2c_read_chip_id(&id) < 0)
        return -1;
    printf("Channel %d: ID = 0x%04X %s\n", channel, id, (id == 0x8311) ? "(valid)" : "(invalid)");

    return 0;
}

/* ========================== 主函数 ========================== */
int main(int argc, char **argv)
{
    int opt;
    int i2c_bus = -1;      /* I2C 总线号（-1 表示未指定）*/
    int mux_channel = -1;  /* I2C MUX 通道设置 */
    int relay_mask = -1;   /* 继电器掩码 */
    int read_gain = 0;     /* 是否读取增益寄存器 */
    int scan = 0;          /* 是否扫描所有通道 */
    int es_channel = -1;   /* 单通道测试的通道号 */
    int set_vol = 0;       /* 是否设置音量 */
    uint8_t dac_vol = 200; /* 默认音量值 */

    static struct option long_options[] = {
        {"verbose", no_argument, 0, 'v'},
        {"scan", no_argument, 0, 's'},
        {"mux", required_argument, 0, 'm'},
        {"relay", required_argument, 0, 'r'},
        {"gain", no_argument, 0, 'g'},
        {"es8311", required_argument, 0, 'e'},
        {"volume", required_argument, 0, 'd'},
        {"i2c-bus", required_argument, 0, 'b'},
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0}};

    /* 解析命令行参数 */
    while ((opt = getopt_long(argc, argv, "vsm:r:ge:d:b:h", long_options, NULL)) != -1)
    {
        switch (opt)
        {
        case 'v':
            verbose = 1;
            break;
        case 's':
            scan = 1;
            break;
        case 'm':
            mux_channel = atoi(optarg);
            break;
        case 'r':
            relay_mask = strtol(optarg, NULL, 0);
            break;
        case 'g':
            read_gain = 1;
            break;
        case 'e':
            es_channel = atoi(optarg);
            break;
        case 'd':
            set_vol = 1;
            dac_vol = (uint8_t)atoi(optarg);
            break;
        case 'b':
            i2c_bus = atoi(optarg);
            break;
        case 'h':
            printf("Usage: %s [options]\n", argv[0]);
            printf("  -s                Scan all channels (once)\n");
            printf("  -m <ch>           Set I2C MUX channel (0-9)\n");
            printf("  -r <mask>         Set relay mask (0-0x3FF)\n");
            printf("  -g                Read gain register\n");
            printf("  -e <ch>           Test single ES8311 channel (0-9)\n");
            printf("  -d <vol>          Set DAC volume (0-255), use with -e\n");
            printf("  -b <bus>          I2C bus number (auto-detect if omitted)\n");
            printf("  -v                Verbose output\n");
            return 0;
        default:
            return 1;
        }
    }

    /* 初始化 SPI（必须）*/
    if (spi_init() < 0)
    {
        perror("SPI init");
        return 1;
    }

    /* 总是读取 FPGA 版本号和日期（作为基本健康检查）*/
    uint16_t ver, date;
    // if (spi_read_reg16(FPGA_REG_VER_NUM, &ver) == 0)
    // if (spi_read_reg16_v1(FPGA_REG_VER_NUM, &ver) == 0)
    if (spi_read_reg16_v2(FPGA_REG_VER_NUM, &ver) == 0)
    {
        uint8_t maj, min;
        parse_version(ver, &maj, &min);
        printf("FPGA version: %d.%d\n", maj, min);
    }
    else
    {
        printf("Failed to read FPGA version\n");
    }
    // if (spi_read_reg16(FPGA_REG_VER_DATE, &date) == 0)
    if (spi_read_reg16_v2(FPGA_REG_VER_DATE, &date) == 0)
    {
        int y, m, d;
        parse_date(date, &y, &m, &d);
        printf("FPGA date: %04d-%02d-%02d\n", y, m, d);
    }
    else
    {
        printf("Failed to read FPGA date\n");
    }

    /* 处理其他 SPI 命令（不依赖 I2C）*/
    if (mux_channel >= 0 && mux_channel <= 9)
    {
        if (spi_write_reg16(FPGA_REG_I2C_MUX, mux_channel & 0x0F) == 0)
            printf("I2C MUX set to channel %d\n", mux_channel);
        else
            fprintf(stderr, "Set I2C MUX failed\n");
    }
    if (relay_mask >= 0 && relay_mask <= 0x3FF)
    {
        if (spi_write_reg16(FPGA_REG_RELAY, relay_mask) == 0)
            printf("Relay set to 0x%03X\n", relay_mask);
        else
            fprintf(stderr, "Set relay failed\n");
    }
    if (read_gain)
    {
        uint16_t g;
        if (spi_read_reg16(FPGA_REG_GAIN, &g) == 0)
        {
            uint8_t ch, val;
            parse_gain(g, &ch, &val);
            printf("Gain: channel=%d, value=%d\n", ch, val);
        }
        else
        {
            fprintf(stderr, "Read gain failed\n");
        }
    }

    /* 如果需要 I2C 操作（扫描或单通道测试），则确定 I2C 总线并初始化 */
    if (scan || es_channel >= 0)
    {
        if (i2c_bus == -1)
        {
            i2c_bus = find_i2c_bus();
            if (i2c_bus < 0)
            {
                fprintf(stderr, "No I2C bus found. Please specify with -b.\n");
                goto cleanup;
            }
        }
        if (i2c_init(i2c_bus) < 0)
        {
            perror("I2C init");
            goto cleanup;
        }
    }

    /* 执行一次性扫描（核心功能）*/
    if (scan)
    {
        scan_all_es8311_ids();
        goto cleanup;
    }

    /* 单通道测试（可选）*/
    if (es_channel >= 0)
    {
        test_one_channel(es_channel, set_vol, dac_vol);
    }

cleanup:
    if (spi_fd >= 0)
        close(spi_fd);
    if (i2c_fd >= 0)
        close(i2c_fd);
    return 0;
}
