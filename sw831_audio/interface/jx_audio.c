/**
 * jx_audio.c - 申威831音频驱动封装库实现
 *
 * 编译动态库：
 *   gcc -fPIC -c jx_audio.c -o jx_audio.o
 *   gcc -shared -o libjx_audio.so jx_audio.o -lasound
 *
 * 依赖：ALSA 用户态库 (libasound)，系统命令 amixer
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/select.h>
#include <stdint.h>
#include <alsa/asoundlib.h>
#include "jx_audio.h"

/* ========================= 硬件配置常量 ========================= */

#define PLAYBACK_CH_START 0
#define PLAYBACK_CH_END   4
#define CAPTURE_CH_START  5
#define CAPTURE_CH_END    9
#define TOTAL_CHANNELS    10

#define DEFAULT_SAMPLE_RATE  48000
#define DEFAULT_CHANNELS     1       /* 单声道 */
#define DEFAULT_PERIOD_SIZE  1024    /* 帧数 */

/* 迪文帧协议常量 */
#define DGUS_HEAD_H     0x5A
#define DGUS_HEAD_L     0xA5
#define CMD_WRITE_VP    0x82
#define CMD_READ_VP     0x83
#define CMD_SET_PAGE    0x84
#define CMD_WRITE_TEXT  0x98
#define CMD_READ_FIFO   0x81

/* ========================= 全局静态变量 ========================= */

static snd_pcm_t *playback_handles[PLAYBACK_CH_END - PLAYBACK_CH_START + 1] = {NULL};
static snd_pcm_t *capture_handles[CAPTURE_CH_END - CAPTURE_CH_START + 1] = {NULL};
static int current_rate = DEFAULT_SAMPLE_RATE;
static int current_route_mask = 0; /* 当前路由掩码，bit0~9对应通道0~9，1=2/4线，0=3.5mm */
static int card_num = 0;           /* 声卡编号，由 jx_audio_init 设置 */
static int screen_fd = -1;         /* 串口屏设备文件描述符，初始化时打开 */

/* ========================= 内部辅助函数 ========================= */

/**
 * open_pcm_device - 打开指定通道的 PCM 设备
 * @channel: 通道号
 * @stream:  0 = 播放, 1 = 录音
 * @return 0 成功，负值失败
 */
static int open_pcm_device(int channel, int stream)
{
    char dev_name[32];
    snd_pcm_t **handle_ptr;
    snd_pcm_hw_params_t *params;
    int err;

    if (stream == 0) { /* playback */
        if (channel < PLAYBACK_CH_START || channel > PLAYBACK_CH_END)
            return -EINVAL;
        handle_ptr = &playback_handles[channel - PLAYBACK_CH_START];
    } else { /* capture */
        if (channel < CAPTURE_CH_START || channel > CAPTURE_CH_END)
            return -EINVAL;
        handle_ptr = &capture_handles[channel - CAPTURE_CH_START];
    }

    /* 如果设备已打开，先关闭 */
    if (*handle_ptr != NULL) {
        snd_pcm_close(*handle_ptr);
        *handle_ptr = NULL;
    }

    /* 构造 ALSA 设备名：hw:card,channel */
    snprintf(dev_name, sizeof(dev_name), "hw:%d,%d", card_num, channel);
    err = snd_pcm_open(handle_ptr, dev_name,
                       stream == 0 ? SND_PCM_STREAM_PLAYBACK : SND_PCM_STREAM_CAPTURE,
                       0);
    if (err < 0) {
        fprintf(stderr, "Failed to open %s: %s\n", dev_name, snd_strerror(err));
        return err;
    }

    snd_pcm_hw_params_alloca(&params);
    snd_pcm_hw_params_any(*handle_ptr, params);
    snd_pcm_hw_params_set_access(*handle_ptr, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(*handle_ptr, params, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(*handle_ptr, params, DEFAULT_CHANNELS);
    unsigned int rate = current_rate;
    snd_pcm_hw_params_set_rate_near(*handle_ptr, params, &rate, 0);
    snd_pcm_uframes_t period_frames = DEFAULT_PERIOD_SIZE;
    snd_pcm_hw_params_set_period_size_near(*handle_ptr, params, &period_frames, 0);
    err = snd_pcm_hw_params(*handle_ptr, params);
    if (err < 0) {
        fprintf(stderr, "Failed to set hw params: %s\n", snd_strerror(err));
        snd_pcm_close(*handle_ptr);
        *handle_ptr = NULL;
        return err;
    }
    snd_pcm_prepare(*handle_ptr);
    return 0;
}

/**
 * gain_to_hw - 将分贝增益转换为 ES8311 寄存器值 (0-255)
 * @dir: 0 = 播放, 1 = 录音
 * @gain_db: 分贝值
 * @return 硬件增益值
 */
static int gain_to_hw(int dir, float gain_db)
{
    int hw;
    if (dir == 0) { /* playback: -13dB ~ 3dB */
        if (gain_db < -13) gain_db = -13;
        if (gain_db > 3)   gain_db = 3;
        hw = (int)((gain_db + 13) / 16.0 * 255);
    } else { /* capture: -3dB ~ 13dB */
        if (gain_db < -3) gain_db = -3;
        if (gain_db > 13) gain_db = 13;
        hw = (int)((gain_db + 3) / 16.0 * 255);
    }
    if (hw < 0)   hw = 0;
    if (hw > 255) hw = 255;
    return hw;
}

/**
 * set_relay_mask - 通过 sysfs 设置继电器掩码
 * @mask: 10 位掩码
 * @return 0 成功，-1 失败
 */
static int set_relay_mask(int mask)
{
    /* 注意：路径应根据实际设备位置调整，此处为示例路径 */
    const char *relay_path = "/sys/bus/pci/devices/0000:01:00.0/relay";
    int fd;
    char buf[16];
    snprintf(buf, sizeof(buf), "%d", mask & 0x3FF);
    fd = open(relay_path, O_WRONLY);
    if (fd < 0) return -1;
    if (write(fd, buf, strlen(buf)) != (ssize_t)strlen(buf)) {
        close(fd);
        return -1;
    }
    close(fd);
    current_route_mask = mask & 0x3FF;
    return 0;
}

/* ---------- 迪文屏底层操作 ---------- */

/**
 * dgus_send_frame - 构造并发送一帧迪文命令
 * @cmd:      命令字节
 * @data:     命令后的数据
 * @data_len: 数据长度（不含命令字节）
 * @return 0 成功，-1 失败
 */
static int dgus_send_frame(uint8_t cmd, const uint8_t *data, unsigned int data_len)
{
    uint8_t frame[256 + 4];
    if (screen_fd < 0) return -1;
    if (data_len + 4 > sizeof(frame)) return -1;

    frame[0] = DGUS_HEAD_H;
    frame[1] = DGUS_HEAD_L;
    frame[2] = data_len + 1;           /* 长度 = 数据长度 + 命令字节 */
    frame[3] = cmd;
    if (data_len > 0 && data != NULL)
        memcpy(frame + 4, data, data_len);

    ssize_t ret = write(screen_fd, frame, data_len + 4);
    return (ret == (ssize_t)(data_len + 4)) ? 0 : -1;
}

/**
 * raw_read - 从屏设备读取原始数据（带超时）
 * @buf:        接收缓冲区
 * @maxlen:     最大字节数
 * @timeout_ms: 超时时间（毫秒）
 * @return 实际读取字节数，0 表示超时，-1 失败
 */
static int raw_read(uint8_t *buf, unsigned int maxlen, unsigned int timeout_ms)
{
    fd_set rfds;
    struct timeval tv;
    if (screen_fd < 0) return -1;

    FD_ZERO(&rfds);
    FD_SET(screen_fd, &rfds);
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    if (select(screen_fd + 1, &rfds, NULL, NULL, &tv) <= 0)
        return 0;
    return read(screen_fd, buf, maxlen);
}

/* ==================== 公共 API 实现 ==================== */

/**
 * jx_audio_init - 初始化音频库（必须第一个调用）
 * @card: ALSA 声卡编号
 * @return 0 成功，-1 失败（但不影响音频功能）
 */
int jx_audio_init(int card)
{
    card_num = card;

    /* 尝试打开串口屏设备，如果失败不影响音频功能 */
    screen_fd = open("/dev/sw831_screen", O_RDWR);
    if (screen_fd < 0) {
        perror("Warning: /dev/sw831_screen open failed, screen control disabled");
    }
    return 0;
}

/**
 * jx_audio_exit - 释放所有资源
 */
void jx_audio_exit(void)
{
    /* 关闭串口屏 */
    if (screen_fd >= 0) {
        close(screen_fd);
        screen_fd = -1;
    }

    /* 关闭所有播放 PCM 设备 */
    for (int i = 0; i <= PLAYBACK_CH_END - PLAYBACK_CH_START; i++) {
        if (playback_handles[i])
            snd_pcm_close(playback_handles[i]);
    }
    /* 关闭所有录音 PCM 设备 */
    for (int i = 0; i <= CAPTURE_CH_END - CAPTURE_CH_START; i++) {
        if (capture_handles[i])
            snd_pcm_close(capture_handles[i]);
    }
}

int jx_audio_play(int channel, const unsigned char *buf, int len)
{
    snd_pcm_t *pcm;
    int frames = len / (DEFAULT_CHANNELS * 2);
    int err;

    if (channel < PLAYBACK_CH_START || channel > PLAYBACK_CH_END)
        return -EINVAL;

    if (playback_handles[channel - PLAYBACK_CH_START] == NULL) {
        err = open_pcm_device(channel, 0);
        if (err < 0) return err;
    }
    pcm = playback_handles[channel - PLAYBACK_CH_START];

    err = snd_pcm_writei(pcm, buf, frames);
    if (err == -EPIPE) {
        snd_pcm_prepare(pcm);
        err = snd_pcm_writei(pcm, buf, frames);
    }
    if (err < 0) {
        fprintf(stderr, "Write error: %s\n", snd_strerror(err));
        return err;
    }
    return err * DEFAULT_CHANNELS * 2;
}

int jx_audio_capture(int channel, unsigned char *buf, int len)
{
    snd_pcm_t *pcm;
    int frames = len / (DEFAULT_CHANNELS * 2);
    int err;

    if (channel < CAPTURE_CH_START || channel > CAPTURE_CH_END)
        return -EINVAL;

    if (capture_handles[channel - CAPTURE_CH_START] == NULL) {
        err = open_pcm_device(channel, 1);
        if (err < 0) return err;
    }
    pcm = capture_handles[channel - CAPTURE_CH_START];

    err = snd_pcm_readi(pcm, buf, frames);
    if (err == -EPIPE) {
        snd_pcm_prepare(pcm);
        err = snd_pcm_readi(pcm, buf, frames);
    }
    if (err < 0) {
        fprintf(stderr, "Read error: %s\n", snd_strerror(err));
        return err;
    }
    return err * DEFAULT_CHANNELS * 2;
}

int jx_audio_set_gain(int channel, int dir, float gain)
{
    char cmd[256];
    int hw_gain = gain_to_hw(dir, gain);

    if (dir == 0) {
        if (channel < PLAYBACK_CH_START || channel > PLAYBACK_CH_END)
            return -EINVAL;
        snprintf(cmd, sizeof(cmd), "amixer -c %d sset 'Ch%d Playback Volume' %d",
                 card_num, channel, hw_gain);
    } else {
        if (channel < CAPTURE_CH_START || channel > CAPTURE_CH_END)
            return -EINVAL;
        snprintf(cmd, sizeof(cmd), "amixer -c %d sset 'Ch%d Capture Volume' %d",
                 card_num, channel, hw_gain);
    }
    return system(cmd);
}

int jx_audio_set_route_all(int mode)
{
    int mask = (mode == 1) ? 0x3FF : 0x000;
    return set_relay_mask(mask);
}

int jx_audio_set_route_mask(int mask)
{
    return set_relay_mask(mask);
}

int jx_audio_set_route(int channel, int mode)
{
    if (channel < 0 || channel > 9) return -EINVAL;
    if (mode != 0 && mode != 1) return -EINVAL;
    int new_mask = current_route_mask;
    if (mode == 1)
        new_mask |= (1 << channel);
    else
        new_mask &= ~(1 << channel);
    return set_relay_mask(new_mask);
}

int jx_audio_get_route_mask(void)
{
    return current_route_mask;
}

int jx_audio_set_samplerate(int rate)
{
    if (rate != 16000 && rate != 32000 && rate != 48000)
        return -EINVAL;

    current_rate = rate;

    /* 重新打开所有已打开的 PCM 设备，以应用新采样率 */
    for (int ch = PLAYBACK_CH_START; ch <= PLAYBACK_CH_END; ch++) {
        if (playback_handles[ch - PLAYBACK_CH_START] != NULL) {
            snd_pcm_close(playback_handles[ch - PLAYBACK_CH_START]);
            playback_handles[ch - PLAYBACK_CH_START] = NULL;
            open_pcm_device(ch, 0);
        }
    }
    for (int ch = CAPTURE_CH_START; ch <= CAPTURE_CH_END; ch++) {
        if (capture_handles[ch - CAPTURE_CH_START] != NULL) {
            snd_pcm_close(capture_handles[ch - CAPTURE_CH_START]);
            capture_handles[ch - CAPTURE_CH_START] = NULL;
            open_pcm_device(ch, 1);
        }
    }
    return 0;
}

/* ==================== 迪文串口屏公共接口 ==================== */

int jx_display_set_page(uint16_t page_id)
{
    uint8_t data[2];
    data[0] = (page_id >> 8) & 0xFF;
    data[1] = page_id & 0xFF;
    return dgus_send_frame(CMD_SET_PAGE, data, 2);
}

int jx_display_write_text(uint16_t addr, const char *str)
{
    size_t len = strlen(str);
    uint8_t data[256];
    if (len + 2 > sizeof(data)) return -1;

    data[0] = (addr >> 8) & 0xFF;
    data[1] = addr & 0xFF;
    memcpy(data + 2, str, len);
    return dgus_send_frame(CMD_WRITE_TEXT, data, len + 2);
}

int jx_display_write_vp(uint16_t addr, const uint16_t *values, unsigned int word_len)
{
    uint8_t data[256];
    unsigned int i;
    if (word_len * 2 + 2 > sizeof(data)) return -1;

    data[0] = (addr >> 8) & 0xFF;
    data[1] = addr & 0xFF;
    for (i = 0; i < word_len; i++) {
        data[2 + i * 2]     = (values[i] >> 8) & 0xFF;
        data[2 + i * 2 + 1] = values[i] & 0xFF;
    }
    return dgus_send_frame(CMD_WRITE_VP, data, 2 + word_len * 2);
}

int jx_display_read_vp(uint16_t addr, unsigned int word_len, uint16_t *buf)
{
    uint8_t cmd_data[4];
    uint8_t recv[256];
    int ret;

    cmd_data[0] = (addr >> 8) & 0xFF;
    cmd_data[1] = addr & 0xFF;
    cmd_data[2] = (word_len >> 8) & 0xFF;
    cmd_data[3] = word_len & 0xFF;

    if (dgus_send_frame(CMD_READ_VP, cmd_data, 4) != 0)
        return -1;

    ret = raw_read(recv, sizeof(recv), 200);
    if (ret < 3 || recv[0] != 0x5A || recv[1] != 0xA5 || recv[3] != 0x83)
        return -1;

    unsigned int i;
    for (i = 0; i < word_len && (4 + i * 2 + 1) < ret; i++)
        buf[i] = (recv[4 + i * 2] << 8) | recv[4 + i * 2 + 1];
    return i;
}

int jx_display_read_touch(uint16_t *x, uint16_t *y)
{
    uint8_t recv[8];
    int ret;

    if (dgus_send_frame(CMD_READ_FIFO, NULL, 0) != 0)
        return -1;

    ret = raw_read(recv, sizeof(recv), 100);
    if (ret < 5) return 0;

    /* 状态字节 0x00 表示按下，0x01 表示松开 */
    if (recv[0] != 0x00)
        return 0;

    if (x) *x = (recv[1] << 8) | recv[2];
    if (y) *y = (recv[3] << 8) | recv[4];
    return 1;
}

int jx_display_set_brightness(uint8_t brightness)
{
    /* 背光变量地址通常为 0x0082，根据实际 DGUS 工程调整 */
    uint16_t val = brightness;
    return jx_display_write_vp(0x0082, &val, 1);
}