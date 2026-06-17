/*
 * sw831_audio_test.c - 申威831 FPGA 音频驱动完整测试程序
 *
 * 功能覆盖：
 *   1. ALSA PCM 播放/录音（支持 WAV 和原始 PCM 格式）
 *   2. Mixer 控件增益设置（播放/录音音量）
 *   3. sysfs 信息查询（FPGA 版本号、构建日期、ES8311 芯片 ID、继电器掩码控制）
 *   4. /dev/sw831_dma 字符设备 DMA 验证 (H2C 发送, C2H 接收, 环回校验)
 *   5. /dev/sw831_screen 串口屏测试（版本读取、文本显示、触摸坐标）
 *
 * 编译：gcc -o sw831_audio_test sw831_audio_test.c -lasound -lm
 *
 * 用法示例：
 *   播放 WAV 文件到通道 2，增益 200，声卡 7：
 *     ./sw831_audio_test -D 7 -m playback -C 2 -g 200 -F test.wav
 *   录音 3 秒从通道 5，声卡 7：
 *     ./sw831_audio_test -D 7 -m capture -C 5 -d 3 -o rec
 *   查询 FPGA 版本：
 *     ./sw831_audio_test --version_num
 *   设置继电器掩码 0x3FF：
 *     ./sw831_audio_test -R 0x3FF
 *   发送 256 字节递增序列到 FPGA：
 *     ./sw831_audio_test --dma-test write --size 256
 *   从 FPGA 读取 256 字节并保存：
 *     ./sw831_audio_test --dma-test read --size 256 > data.bin
 *   环回验证（需硬件环回连接）：
 *     ./sw831_audio_test --dma-test verify --size 256 --file seq.bin
 *   读取屏幕 GUI 版本：
 *     ./sw831_audio_test --screen-test version
 *   在屏幕上显示文字（地址 0x1000）：
 *     ./sw831_audio_test --screen-test text --screen-text "Hello"
 *   读取触摸坐标：
 *     ./sw831_audio_test --screen-test touch
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>       // 长选项解析
#include <signal.h>       // 信号处理
#include <fcntl.h>        // 文件打开标志
#include <errno.h>
#include <alsa/asoundlib.h>   // ALSA 用户空间库
#include <dirent.h>       // 目录操作
#include <sys/stat.h>     // access()
#include <stdint.h>
#include <math.h>

/* ======================== 默认配置常量 ======================== */
#define DEFAULT_CARD       7       // 默认声卡编号（根据系统实际分配调整）
#define DEFAULT_GAIN       192     // 默认增益 (0-255, 对应约 0dB)
#define DEFAULT_DURATION   5       // 默认录音时长（秒）
#define DEFAULT_RATE       48000   // 默认采样率
#define DEFAULT_CHANNELS   2       // 默认声道数（原始 PCM 播放/录音时使用）
#define DEFAULT_BITS       16      // 默认位深
#define DMA_DEVICE_PATH    "/dev/sw831_dma"   // DMA 字符设备路径
#define SCREEN_DEVICE_PATH "/dev/sw831_screen" // 屏幕字符设备路径
#define DEFAULT_DMA_SIZE   256     // 默认 DMA 传输字节数

/* ======================== WAV 文件头结构体 ======================== */
typedef struct {
    char     chunkID[4];         /* "RIFF" */
    uint32_t chunkSize;          /* 文件总大小 - 8 */
    char     format[4];          /* "WAVE" */
    char     subchunk1ID[4];     /* "fmt " */
    uint32_t subchunk1Size;      /* 格式块长度 (通常 16) */
    uint16_t audioFormat;        /* 1 = PCM */
    uint16_t numChannels;        /* 声道数 */
    uint32_t sampleRate;         /* 采样率 */
    uint32_t byteRate;           /* 每秒字节数 */
    uint16_t blockAlign;         /* 每帧字节数 */
    uint16_t bitsPerSample;      /* 位深 */
    char     subchunk2ID[4];     /* "data" */
    uint32_t subchunk2Size;      /* 音频数据大小 */
} wav_header_t;

/* ======================== 测试参数结构体 ======================== */
typedef struct {
    int card;                   /* 声卡编号 */
    int mode;                   /* 0=播放, 1=录音, 2=继电器, 3=DMA测试, 4=屏幕测试 */
    int *channels;              /* 动态通道号数组 (支持 -C 多次指定) */
    int num_channels;           /* 通道数量 */
    int gain;                   /* 增益值 (0-255) */
    char *play_filename;        /* 播放文件路径 */
    char *rec_prefix;           /* 录音输出文件名前缀 */
    int duration;               /* 录音时长 (秒) */
    int raw_play;               /* 是否以原始 PCM 方式播放 (1:raw, 0:WAV) */
    int raw_output;             /* 是否输出原始 PCM (1:raw, 0:WAV) */
    unsigned int sample_rate;   /* 采样率 (Hz) */
    unsigned int channels_cap;  /* 声道数 (用于 raw 模式) */
    unsigned int bits;          /* 位深 (仅 raw 播放) */
    uint16_t relay_mask;        /* 继电器掩码 (0~0x3FF) */

    /* DMA 字符设备测试参数 */
    int    dma_test;            /* 是否启用 DMA 测试 (1:是) */
    char  *dma_cmd;             /* DMA 测试命令: "write", "read", "verify" */
    size_t dma_size;            /* 传输字节数 */
    char  *dma_file;            /* write/verify 模式下的输入文件路径 */

    /* 屏幕测试参数 */
    int    screen_test;         /* 是否执行屏幕测试 */
    char  *screen_cmd;          /* 屏幕测试命令: "version", "text", "touch" */
    char  *screen_text;         /* 屏幕写文本时使用的字符串 */
} test_params_t;

/* ======================== 信号处理 ======================== */
static volatile int keep_running = 1;

/**
 * signal_handler - 捕获 SIGINT (Ctrl+C) 设置退出标志
 * @sig: 信号编号 (未使用)
 * 用于在播放/录音循环中优雅退出
 */
static void signal_handler(int sig) {
    (void)sig;
    keep_running = 0;
}

/* ======================== sysfs 辅助函数 ======================== */

/**
 * find_sysfs_path - 在 /sys/bus/pci/devices/ 下查找指定属性的完整路径
 * @attr: 属性文件名 (如 "fpga_ver_num")
 * @access_mode: 访问权限 (R_OK / W_OK)
 * 返回: 完整路径字符串 (需调用者 free)，失败返回 NULL
 */
static char *find_sysfs_path(const char *attr, int access_mode) {
    DIR *dir;
    struct dirent *entry;
    char path[256];
    char *found = NULL;

    dir = opendir("/sys/bus/pci/devices");
    if (!dir) { perror("opendir"); return NULL; }
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;   // 跳过 . 和 ..
        // 构造完整路径: /sys/bus/pci/devices/xxxx:xx:xx.x/属性
        snprintf(path, sizeof(path), "/sys/bus/pci/devices/%s/%s",
                 entry->d_name, attr);
        if (access(path, access_mode) == 0) {
            found = strdup(path);                // 找到，复制路径
            break;
        }
    }
    closedir(dir);
    return found;
}

/**
 * read_sysfs_attr - 读取 sysfs 属性值
 * @attr: 属性名
 * @buf:  输出缓冲区
 * @size: 缓冲区大小
 * 返回: 0 成功, -1 失败
 */
static int read_sysfs_attr(const char *attr, char *buf, size_t size) {
    char *path = find_sysfs_path(attr, R_OK);
    if (!path) return -1;
    FILE *fp = fopen(path, "r");
    free(path);
    if (!fp) return -1;
    int ret = (fgets(buf, size, fp) != NULL) ? 0 : -1;
    fclose(fp);
    return ret;
}

/**
 * write_sysfs_attr - 写入 sysfs 属性值
 * @attr:  属性名
 * @value: 要写入的字符串
 * 返回: 0 成功, -1 失败
 */
static int write_sysfs_attr(const char *attr, const char *value) {
    char *path = find_sysfs_path(attr, W_OK);
    if (!path) return -1;
    FILE *fp = fopen(path, "w");
    free(path);
    if (!fp) return -1;
    int ret = (fprintf(fp, "%s", value) > 0) ? 0 : -1;
    fclose(fp);
    return ret;
}

/* ======================== sysfs 信息查询功能 ======================== */

/* 读取并打印 FPGA 版本号 */
static int test_fpga_version(void) {
    char buf[64];
    if (read_sysfs_attr("fpga_ver_num", buf, sizeof(buf)) == 0)
        printf("FPGA version num: %s", buf);
    else
        fprintf(stderr, "Failed to read FPGA version num\n");
    return 0;
}

/* 读取并打印 FPGA 构建日期 */
static int test_fpga_date(void) {
    char buf[64];
    if (read_sysfs_attr("fpga_ver_date", buf, sizeof(buf)) == 0)
        printf("FPGA build date: %s", buf);
    else
        fprintf(stderr, "Failed to read FPGA build date\n");
    return 0;
}

/**
 * test_es8311_id - 读取指定通道的 ES8311 芯片 ID
 * @channel: 通道号 0~9
 * 先通过 sysfs 选择通道，再读取 ID 并打印
 */
static int test_es8311_id(int channel) {
    char buf[32], val[8];
    if (channel < 0 || channel >= 10) {
        fprintf(stderr, "Channel must be 0-9\n");
        return -1;
    }
    snprintf(val, sizeof(val), "%d", channel);
    // 写入 es8311_channel 属性选择通道
    if (write_sysfs_attr("es8311_channel", val) < 0) {
        fprintf(stderr, "Failed to set ES8311 channel\n");
        return -1;
    }
    if (read_sysfs_attr("es8311_id", buf, sizeof(buf)) == 0)
        printf("ES8311 ID on channel %d: %s", channel, buf);
    else
        fprintf(stderr, "Failed to read ES8311 ID\n");
    return 0;
}

/**
 * test_relay - 设置继电器掩码
 * @mask: 10 位掩码，bit0~9 对应通道 0~9
 * 通过写入 sysfs "relay" 属性控制继电器
 */
static int test_relay(uint16_t mask) {
    char val[16];
    snprintf(val, sizeof(val), "%u", mask);
    if (write_sysfs_attr("relay", val) == 0)
        printf("Relay mask 0x%03X (%u) applied\n", mask, mask);
    else
        fprintf(stderr, "Failed to write relay mask\n");
    return 0;
}

/* ======================== ALSA Mixer 增益设置 ======================== */

/**
 * set_mixer_gain - 通过 ALSA mixer 设置指定通道的播放或录音增益
 * @card:       声卡编号
 * @channel:    通道号
 * @gain:       增益值 (0-255)
 * @is_playback: 1=播放增益, 0=录音增益
 * 返回: 0 成功, 负值错误
 */
static int set_mixer_gain(int card, int channel, int gain, int is_playback) {
    snd_mixer_t *mixer = NULL;
    snd_mixer_elem_t *elem;
    snd_mixer_selem_id_t *sid = NULL;
    int err;
    char mixer_name[32], ctl_name[64];

    // 构造 ALSA 控件名称，必须与驱动注册的名称一致
    if (is_playback)
        snprintf(ctl_name, sizeof(ctl_name), "Ch%d Playback Volume", channel);
    else
        snprintf(ctl_name, sizeof(ctl_name), "Ch%d Capture Volume", channel);

    sprintf(mixer_name, "hw:%d", card);
    if ((err = snd_mixer_open(&mixer, 0)) < 0) return err;
    if ((err = snd_mixer_attach(mixer, mixer_name)) < 0) goto close;
    if ((err = snd_mixer_selem_register(mixer, NULL, NULL)) < 0) goto close;
    if ((err = snd_mixer_load(mixer)) < 0) goto close;

    snd_mixer_selem_id_alloca(&sid);
    snd_mixer_selem_id_set_name(sid, ctl_name);
    snd_mixer_selem_id_set_index(sid, 0);
    elem = snd_mixer_find_selem(mixer, sid);
    if (!elem) { err = -ENOENT; goto close; }

    // 获取音量范围并设置值
    long min, max;
    if (is_playback)
        snd_mixer_selem_get_playback_volume_range(elem, &min, &max);
    else
        snd_mixer_selem_get_capture_volume_range(elem, &min, &max);
    long val = gain;
    if (val < min) val = min;
    if (val > max) val = max;

    if (is_playback)
        err = snd_mixer_selem_set_playback_volume_all(elem, val);
    else
        err = snd_mixer_selem_set_capture_volume_all(elem, val);
    if (err == 0)
        printf("Channel %d %s gain set to %ld\n", channel,
               is_playback ? "playback" : "capture", val);
close:
    snd_mixer_close(mixer);
    return err;
}

/* ======================== ALSA PCM 播放/录音核心实现 ======================== */

/**
 * play_wav_to_pcm - 播放 WAV 文件到指定 PCM 设备
 * @pcm:      已打开的 PCM 播放句柄
 * @filename: WAV 文件路径
 * 解析 WAV 头，配置硬件参数，循环读取数据并写入 PCM 设备
 * 返回: 0 成功, -1 失败
 */
static int play_wav_to_pcm(snd_pcm_t *pcm, const char *filename) {
    FILE *fp = fopen(filename, "rb");
    if (!fp) { perror("fopen"); return -1; }

    wav_header_t header;
    if (fread(&header, sizeof(header), 1, fp) != 1) {
        fprintf(stderr, "Failed to read WAV header\n");
        fclose(fp); return -1;
    }
    // 校验 RIFF 和 WAVE 标识
    if (memcmp(header.chunkID, "RIFF", 4) || memcmp(header.format, "WAVE", 4)) {
        fprintf(stderr, "Invalid WAV file\n");
        fclose(fp); return -1;
    }

    // 每帧字节数 = 声道数 * (位深/8)
    unsigned int frame_bytes = header.numChannels * (header.bitsPerSample / 8);
    int period_frames = 1024;  // 每次传输的帧数
    short *buf = malloc(period_frames * frame_bytes);
    if (!buf) { perror("malloc"); fclose(fp); return -1; }

    // 根据 WAV 头部配置硬件参数
    snd_pcm_hw_params_t *params;
    snd_pcm_hw_params_alloca(&params);
    snd_pcm_hw_params_any(pcm, params);
    snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, params,
            header.bitsPerSample == 16 ? SND_PCM_FORMAT_S16_LE : SND_PCM_FORMAT_S24_LE);
    snd_pcm_hw_params_set_channels(pcm, params, header.numChannels);
    unsigned int rate = header.sampleRate;
    snd_pcm_hw_params_set_rate_near(pcm, params, &rate, 0);
    if (snd_pcm_hw_params(pcm, params) < 0) {
        fprintf(stderr, "Failed to set hardware params\n");
        free(buf); fclose(fp); return -1;
    }

    snd_pcm_prepare(pcm);
    fseek(fp, 44, SEEK_SET);   // 跳过 WAV 头

    printf("Playing WAV (%u Hz, %u ch, %u bits)...\n",
           header.sampleRate, header.numChannels, header.bitsPerSample);
    signal(SIGINT, signal_handler);
    while (keep_running) {
        int frames = fread(buf, frame_bytes, period_frames, fp);
        if (frames <= 0) break;
        int err = snd_pcm_writei(pcm, buf, frames);
        if (err == -EPIPE) {   // XRUN 欠载
            fprintf(stderr, "XRUN, recovering...\n");
            snd_pcm_prepare(pcm);
            continue;
        } else if (err < 0) {
            fprintf(stderr, "Write error: %s\n", snd_strerror(err));
            break;
        }
    }
    snd_pcm_drain(pcm);        // 等待缓冲区排空
    free(buf); fclose(fp);
    printf("Playback finished.\n");
    return 0;
}

/**
 * play_raw_to_pcm - 播放原始 PCM 文件（无文件头）
 * @pcm:      已打开的 PCM 播放句柄
 * @filename: 原始 PCM 文件路径
 * @rate:     采样率
 * @channels: 声道数
 * @bits:     位深 (16 或 24)
 * 按照用户指定的参数配置硬件，并从头到尾读取文件播放
 * 返回: 0 成功, -1 失败
 */
static int play_raw_to_pcm(snd_pcm_t *pcm, const char *filename,
                           unsigned int rate, unsigned int channels, unsigned int bits) {
    FILE *fp = fopen(filename, "rb");
    if (!fp) { perror("fopen"); return -1; }
    size_t frame_bytes = channels * (bits / 8);
    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    size_t total_frames = fsize / frame_bytes;
    if (total_frames == 0) {
        fprintf(stderr, "Empty or invalid PCM file\n");
        fclose(fp); return -1;
    }

    int period_frames = 1024;
    short *buf = malloc(period_frames * frame_bytes);
    if (!buf) { perror("malloc"); fclose(fp); return -1; }

    snd_pcm_hw_params_t *params;
    snd_pcm_hw_params_alloca(&params);
    snd_pcm_hw_params_any(pcm, params);
    snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (bits == 16)
        snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S16_LE);
    else
        snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S24_LE);
    snd_pcm_hw_params_set_channels(pcm, params, channels);
    snd_pcm_hw_params_set_rate_near(pcm, params, &rate, 0);
    if (snd_pcm_hw_params(pcm, params) < 0) {
        fprintf(stderr, "Failed to set hardware params\n");
        free(buf); fclose(fp); return -1;
    }

    snd_pcm_prepare(pcm);
    printf("Playing raw PCM (%u Hz, %u ch, %u bits)...\n", rate, channels, bits);
    signal(SIGINT, signal_handler);
    size_t played = 0;
    while (keep_running && played < total_frames) {
        size_t to_read = (total_frames - played < (size_t)period_frames)
                         ? (total_frames - played) : period_frames;
        size_t n = fread(buf, frame_bytes, to_read, fp);
        if (n == 0) break;
        int err = snd_pcm_writei(pcm, buf, n);
        if (err == -EPIPE) {
            fprintf(stderr, "XRUN, recovering...\n");
            snd_pcm_prepare(pcm);
            continue;
        } else if (err < 0) {
            fprintf(stderr, "Write error: %s\n", snd_strerror(err));
            break;
        }
        played += err;
    }
    snd_pcm_drain(pcm);
    free(buf); fclose(fp);
    printf("Playback finished.\n");
    return 0;
}

/**
 * capture_to_file - 从 PCM 设备录音并保存到文件
 * @pcm:      已打开的 PCM 录音句柄
 * @duration: 录音时长（秒）
 * @filename: 输出文件名
 * @raw:      1=输出原始 PCM, 0=输出 WAV (含文件头)
 * @rate:     采样率（用于写 WAV 头）
 * @channels: 声道数（用于写 WAV 头）
 * 循环读取 PCM 数据并写入文件，按下 Ctrl+C 可提前结束
 * 返回: 0 成功, -1 失败
 */
static int capture_to_file(snd_pcm_t *pcm, int duration,
                           const char *filename, int raw,
                           unsigned int rate, unsigned int channels) {
    int period_frames = 1024;
    int total_frames = rate * duration;
    short *buf = malloc(period_frames * channels * sizeof(short));
    if (!buf) return -1;

    FILE *fp = fopen(filename, "wb");
    if (!fp) { free(buf); return -1; }

    // 如果不是 raw 模式，先写入 WAV 文件头
    if (!raw) {
        wav_header_t hdr = {0};
        memcpy(hdr.chunkID, "RIFF", 4);
        memcpy(hdr.format, "WAVE", 4);
        memcpy(hdr.subchunk1ID, "fmt ", 4);
        hdr.subchunk1Size = 16;
        hdr.audioFormat = 1;
        hdr.numChannels = channels;
        hdr.sampleRate = rate;
        hdr.byteRate = rate * channels * 2;
        hdr.blockAlign = channels * 2;
        hdr.bitsPerSample = 16;
        memcpy(hdr.subchunk2ID, "data", 4);
        hdr.subchunk2Size = total_frames * channels * 2;
        hdr.chunkSize = 36 + hdr.subchunk2Size;
        fwrite(&hdr, sizeof(hdr), 1, fp);
    }

    snd_pcm_prepare(pcm);
    printf("Capturing %d seconds (%d Hz, %u ch)...\n", duration, rate, channels);
    signal(SIGINT, signal_handler);
    int captured = 0;
    while (keep_running && captured < total_frames) {
        int to_read = period_frames;
        if (captured + to_read > total_frames)
            to_read = total_frames - captured;
        int err = snd_pcm_readi(pcm, buf, to_read);
        if (err == -EPIPE) {   // XRUN 过载
            fprintf(stderr, "XRUN, recovering...\n");
            snd_pcm_prepare(pcm);
            continue;
        } else if (err < 0) {
            fprintf(stderr, "Read error: %s\n", snd_strerror(err));
            break;
        }
        fwrite(buf, channels * 2, err, fp);
        captured += err;
    }

    // 若输出 WAV，修正文件头中的数据大小以反映实际录制的帧数
    if (!raw) {
        int data_size = captured * channels * 2;
        fseek(fp, 40, SEEK_SET);
        fwrite(&data_size, 4, 1, fp);
        fseek(fp, 4, SEEK_SET);
        int chunk_size = 36 + data_size;
        fwrite(&chunk_size, 4, 1, fp);
    }

    fclose(fp);
    free(buf);
    printf("Capture finished, saved to %s (%d frames)\n", filename, captured);
    return 0;
}

/**
 * play_on_channel - 在指定通道上执行播放操作
 * @card:    声卡编号
 * @channel: 通道号 0~4
 * @p:       测试参数结构体
 * 设置增益 -> 打开 PCM -> 根据 raw_play 标志调用 WAV 或 raw 播放函数
 * 返回: 0 成功, -1 失败
 */
static int play_on_channel(int card, int channel, test_params_t *p) {
    char device[32];
    snd_pcm_t *pcm = NULL;
    snprintf(device, sizeof(device), "hw:%d,%d", card, channel);
    if (p->play_filename == NULL) {
        fprintf(stderr, "No input file specified\n"); return -1;
    }
    if (set_mixer_gain(card, channel, p->gain, 1) < 0)
        return -1;
    int err = snd_pcm_open(&pcm, device, SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0) { fprintf(stderr, "Open PCM failed: %s\n", snd_strerror(err)); return err; }
    if (p->raw_play)
        err = play_raw_to_pcm(pcm, p->play_filename, p->sample_rate,
                              p->channels_cap, p->bits);
    else
        err = play_wav_to_pcm(pcm, p->play_filename);
    snd_pcm_close(pcm);
    return err;
}

/**
 * capture_on_channel - 在指定通道上执行录音操作
 * @card:    声卡编号
 * @channel: 通道号 5~9
 * @p:       测试参数结构体
 * 设置增益 -> 打开 PCM -> 配置硬件参数 -> 开始录音到文件
 * 返回: 0 成功, -1 失败
 */
static int capture_on_channel(int card, int channel, test_params_t *p) {
    char device[32];
    snd_pcm_t *pcm = NULL;
    snprintf(device, sizeof(device), "hw:%d,%d", card, channel);
    if (set_mixer_gain(card, channel, p->gain, 0) < 0)
        return -1;
    snd_pcm_hw_params_t *hw;
    int err = snd_pcm_open(&pcm, device, SND_PCM_STREAM_CAPTURE, 0);
    if (err < 0) { fprintf(stderr, "Open PCM failed: %s\n", snd_strerror(err)); return err; }
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm, hw);
    snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, hw, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(pcm, hw, p->channels_cap);
    unsigned int rate = p->sample_rate;
    snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, 0);
    snd_pcm_hw_params(pcm, hw);
    char outfile[256];
    const char *ext = p->raw_output ? "pcm" : "wav";
    snprintf(outfile, sizeof(outfile), "%s_ch%d.%s", p->rec_prefix, channel, ext);
    err = capture_to_file(pcm, p->duration, outfile, p->raw_output,
                          rate, p->channels_cap);
    snd_pcm_close(pcm);
    return err;
}

/* ======================== DMA 字符设备测试功能 ======================== */

/**
 * dma_write_test - 向 FPGA 发送数据 (H2C)
 * @size:   传输字节数
 * @buffer: 数据缓冲区
 * 打开 /dev/sw831_dma，写入数据触发 H2C DMA，传输后关闭设备
 * 返回: 0 成功, -1 失败
 */
static int dma_write_test(size_t size, const unsigned char *buffer) {
    int fd = open(DMA_DEVICE_PATH, O_RDWR);
    if (fd < 0) { perror("open " DMA_DEVICE_PATH); return -1; }
    ssize_t ret = write(fd, buffer, size);
    close(fd);
    if (ret < 0) { perror("write"); return -1; }
    if ((size_t)ret != size) {
        fprintf(stderr, "Short write: %zd/%zu\n", ret, size);
        return -1;
    }
    printf("H2C DMA write: %zu bytes sent\n", size);
    return 0;
}

/**
 * dma_read_test - 从 FPGA 读取数据 (C2H)
 * @size:   请求读取的字节数
 * @buffer: 接收缓冲区
 * 打开 /dev/sw831_dma，调用 read 触发 C2H DMA，返回实际读取的字节数
 * 返回: 实际读取的字节数，<0 表示失败
 */
static ssize_t dma_read_test(size_t size, unsigned char *buffer) {
    int fd = open(DMA_DEVICE_PATH, O_RDWR);
    if (fd < 0) { perror("open " DMA_DEVICE_PATH); return -1; }
    ssize_t ret = read(fd, buffer, size);
    close(fd);
    if (ret < 0) { perror("read"); return -1; }
    printf("C2H DMA read: %zd bytes received\n", ret);
    return ret;
}

/**
 * load_file_into_buffer - 将文件内容加载到内存缓冲区
 * @filename: 文件路径
 * @buf:      输出缓冲区
 * @maxlen:   缓冲区最大长度
 * 返回: 实际读取的字节数, 负值表示错误
 */
static ssize_t load_file_into_buffer(const char *filename,
                                     unsigned char *buf, size_t maxlen) {
    FILE *fp = fopen(filename, "rb");
    if (!fp) { perror("fopen"); return -1; }
    fseek(fp, 0, SEEK_END);
    long fsize = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (fsize <= 0 || (size_t)fsize > maxlen) {
        fprintf(stderr, "File size %ld exceeds limit %zu\n", fsize, maxlen);
        fclose(fp); return -2;
    }
    size_t n = fread(buf, 1, fsize, fp);
    fclose(fp);
    return (ssize_t)n;
}

/**
 * compare_buffers - 逐字节比较两个缓冲区
 * @a:   预期数据
 * @b:   实际数据
 * @len: 比较长度
 * 返回: 不一致的字节数 (0 表示完全一致)
 */
static int compare_buffers(const unsigned char *a, const unsigned char *b, size_t len) {
    int mismatches = 0;
    for (size_t i = 0; i < len; i++) {
        if (a[i] != b[i]) {
            mismatches++;
            if (mismatches <= 10)  // 只打印前 10 个错误
                fprintf(stderr, "Mismatch at byte %zu: expected 0x%02x, got 0x%02x\n",
                        i, a[i], b[i]);
        }
    }
    return mismatches;
}

/**
 * execute_dma_test - 执行 DMA 测试（解析命令并调用相应子功能）
 * @params: 测试参数结构体
 * 支持三种模式:
 *   write  - 发送数据 (H2C)
 *   read   - 接收数据并输出到 stdout (C2H)
 *   verify - 先发后收，校验数据一致性 (需硬件环回)
 * 返回: 0 成功, 非 0 失败
 */
static int execute_dma_test(test_params_t *params) {
    size_t size = params->dma_size;
    const char *cmd = params->dma_cmd;
    unsigned char *txbuf = NULL, *rxbuf = NULL;
    int ret = 0;

    txbuf = malloc(size);
    if (!txbuf) { perror("malloc"); return -1; }

    if (strcmp(cmd, "write") == 0) {
        /* H2C 写测试 */
        if (params->dma_file) {
            ssize_t n = load_file_into_buffer(params->dma_file, txbuf, size);
            if (n < 0) { ret = -1; goto out; }
            size = (size_t)n;  // 使用实际文件大小
        } else {
            // 生成 0..255 递增序列作为默认测试数据
            for (size_t i = 0; i < size; i++)
                txbuf[i] = (unsigned char)(i & 0xFF);
            printf("Using default incremental pattern (0..255)\n");
        }
        ret = dma_write_test(size, txbuf);
    }
    else if (strcmp(cmd, "read") == 0) {
        /* C2H 读测试 */
        ssize_t n = dma_read_test(size, txbuf);
        if (n > 0)
            fwrite(txbuf, 1, n, stdout);  // 输出到标准输出，方便重定向到文件
        else
            ret = -1;
    }
    else if (strcmp(cmd, "verify") == 0) {
        /* 环回验证: 先发送，再接收，比较数据 */
        if (params->dma_file) {
            ssize_t n = load_file_into_buffer(params->dma_file, txbuf, size);
            if (n < 0) { ret = -1; goto out; }
            size = (size_t)n;
        } else {
            for (size_t i = 0; i < size; i++)
                txbuf[i] = (unsigned char)(i & 0xFF);
            printf("Using default incremental pattern (0..255)\n");
        }
        ret = dma_write_test(size, txbuf);
        if (ret != 0) goto out;

        usleep(100000);  // 等待 100ms 保证 FPGA 处理完成（可根据实际情况调整）
        rxbuf = malloc(size);
        if (!rxbuf) { perror("malloc"); ret = -1; goto out; }
        ssize_t rn = dma_read_test(size, rxbuf);
        if (rn < 0) { ret = -1; goto out; }

        int errors = compare_buffers(txbuf, rxbuf, (size_t)rn);
        if (errors == 0)
            printf("DMA verify PASSED: all %zd bytes match.\n", rn);
        else
            printf("DMA verify FAILED: %d/%zd mismatches.\n", errors, rn);
        ret = (errors == 0) ? 0 : -1;
    }
    else {
        fprintf(stderr, "Unknown DMA command: %s (use write/read/verify)\n", cmd);
        ret = -1;
    }
out:
    free(txbuf);
    free(rxbuf);
    return ret;
}

/* ======================== 串口屏测试功能（新增） ======================== */

/**
 * screen_test_read_version - 读取迪文屏 GUI 版本号
 * 向屏幕发送读版本命令 (5A A5 03 83 00 0F 01)，
 * 等待 200ms 后读取应答，若有效则打印版本号。
 */
static void screen_test_read_version(void) {
    int fd = open(SCREEN_DEVICE_PATH, O_RDWR);
    if (fd < 0) { perror("open " SCREEN_DEVICE_PATH); return; }

    uint8_t cmd[] = "\x5A\xA5\x03\x83\x00\x0F\x01";
    if (write(fd, cmd, sizeof(cmd)-1) != sizeof(cmd)-1) {
        perror("write"); close(fd); return;
    }

    uint8_t resp[16];
    usleep(200000); // 等待 200ms
    int n = read(fd, resp, sizeof(resp));
    if (n >= 7 && resp[0] == 0x5A && resp[1] == 0xA5 && resp[3] == 0x83) {
        uint16_t ver = (resp[4] << 8) | resp[5];
        printf("DGUS screen GUI version: %u\n", ver);
    } else {
        printf("No valid response from screen (timeout or not connected)\n");
    }
    close(fd);
}

/**
 * screen_test_write_text - 在屏幕指定地址显示字符串（默认地址 0x1000）
 * @text: 要显示的字符串
 */
static void screen_test_write_text(const char *text) {
    int fd = open(SCREEN_DEVICE_PATH, O_RDWR);
    if (fd < 0) { perror("open " SCREEN_DEVICE_PATH); return; }

    size_t len = strlen(text);
    uint8_t frame[256 + 4];
    frame[0] = 0x5A; frame[1] = 0xA5;
    frame[2] = len + 3;            // 长度 = 命令(1) + 地址(2) + 文本
    frame[3] = 0x98;               // 写文本命令
    frame[4] = 0x10;               // 地址高字节 (0x1000)
    frame[5] = 0x00;               // 地址低字节
    memcpy(frame + 6, text, len);

    if (write(fd, frame, len + 6) != (ssize_t)(len + 6))
        perror("write screen text");
    else
        printf("Sent text \"%s\" to screen\n", text);
    close(fd);
}

/**
 * screen_test_touch - 读取一次触摸坐标并打印
 */
static void screen_test_touch(void) {
    int fd = open(SCREEN_DEVICE_PATH, O_RDWR);
    if (fd < 0) { perror("open " SCREEN_DEVICE_PATH); return; }

    // 读 FIFO 命令 (长度 1，命令 0x81)
    uint8_t cmd[] = "\x5A\xA5\x01\x81";
    if (write(fd, cmd, sizeof(cmd)-1) != sizeof(cmd)-1) {
        perror("write"); close(fd); return;
    }
    usleep(100000);

    uint8_t resp[8];
    int n = read(fd, resp, sizeof(resp));
    if (n >= 5 && resp[0] == 0x00) {
        uint16_t x = (resp[1] << 8) | resp[2];
        uint16_t y = (resp[3] << 8) | resp[4];
        printf("Touch at (%u, %u)\n", x, y);
    } else {
        printf("No touch detected\n");
    }
    close(fd);
}

/**
 * execute_screen_test - 根据参数执行对应的屏幕测试
 * @p: 测试参数结构体
 */
static void execute_screen_test(test_params_t *p) {
    if (strcmp(p->screen_cmd, "version") == 0)
        screen_test_read_version();
    else if (strcmp(p->screen_cmd, "text") == 0 && p->screen_text)
        screen_test_write_text(p->screen_text);
    else if (strcmp(p->screen_cmd, "touch") == 0)
        screen_test_touch();
    else
        fprintf(stderr, "Unknown screen command: %s (use version/text/touch)\n", p->screen_cmd);
}

/* ======================== 帮助信息 ======================== */
static void print_usage(const char *prog) {
    printf("Usage: %s [options]\n", prog);
    printf("Common options:\n");
    printf("  -D, --card <N>            声卡编号 (默认 %d)\n", DEFAULT_CARD);
    printf("  -C, --channel <N>         通道号 (可多次使用)\n");
    printf("  -g, --gain <0-255>        增益值 (默认 %d)\n", DEFAULT_GAIN);
    printf("\nAudio mode (原有):\n");
    printf("  -m, --mode <playback|capture>\n");
    printf("  -F, --file <filename>     播放文件\n");
    printf("  -o, --output <prefix>     录音输出前缀\n");
    printf("  -d, --duration <sec>      录音时长(秒, 默认 %d)\n", DEFAULT_DURATION);
    printf("  -r, --rate <Hz>           采样率 (默认 %d)\n", DEFAULT_RATE);
    printf("  -c, --channels <num>      声道数 (默认 %d)\n", DEFAULT_CHANNELS);
    printf("  -b, --bits <16|24>        位深 (默认 %d)\n", DEFAULT_BITS);
    printf("  -w, --raw                 将输入文件视为原始 PCM\n");
    printf("  -t, --type <wav|pcm>      录音输出格式 (默认 wav)\n");
    printf("\nSysfs query (原有):\n");
    printf("  -V, --version_num         读取 FPGA 版本号\n");
    printf("  -e, --version_date        读取 FPGA 构建日期\n");
    printf("  -i, --es8311 <N>          读取 ES8311 芯片 ID\n");
    printf("  -R, --relay <mask>        设置继电器掩码 (0~0x3FF)\n");
    printf("\nDMA char device test (原有):\n");
    printf("  -T, --dma-test <cmd>      DMA 测试命令: write / read / verify\n");
    printf("  -s, --size <bytes>        传输字节数 (默认 %d)\n", DEFAULT_DMA_SIZE);
    printf("  -f, --dma-file <file>     write/verify 模式下的数据文件\n");
    printf("\nScreen test (新增):\n");
    printf("  --screen-test version         读取屏幕 GUI 版本\n");
    printf("  --screen-test text --screen-text \"Hello\"  在屏幕显示文字\n");
    printf("  --screen-test touch           读取触摸坐标\n");
    printf("  -h, --help                    显示帮助\n");
}

/* ======================== 主函数 ======================== */
int main(int argc, char **argv) {
    test_params_t params = {0};
    params.card = DEFAULT_CARD;
    params.mode = -1;               // 未选择模式
    params.gain = DEFAULT_GAIN;
    params.duration = DEFAULT_DURATION;
    params.sample_rate = DEFAULT_RATE;
    params.channels_cap = DEFAULT_CHANNELS;
    params.bits = DEFAULT_BITS;
    params.dma_size = DEFAULT_DMA_SIZE;

    // 长选项定义 (与短选项对应)
    static struct option long_options[] = {
        {"card",         required_argument, 0, 'D'},
        {"mode",         required_argument, 0, 'm'},
        {"channel",      required_argument, 0, 'C'},
        {"gain",         required_argument, 0, 'g'},
        {"file",         required_argument, 0, 'F'},
        {"output",       required_argument, 0, 'o'},
        {"duration",     required_argument, 0, 'd'},
        {"rate",         required_argument, 0, 'r'},
        {"channels",     required_argument, 0, 'c'},
        {"bits",         required_argument, 0, 'b'},
        {"type",         required_argument, 0, 't'},
        {"raw",          no_argument,       0, 'w'},
        {"version_num",  no_argument,       0, 'V'},
        {"version_date", no_argument,       0, 'e'},
        {"es8311",       required_argument, 0, 'i'},
        {"relay",        required_argument, 0, 'R'},
        {"dma-test",     required_argument, 0, 'T'},
        {"size",         required_argument, 0, 's'},
        {"dma-file",     required_argument, 0, 'f'},
        {"screen-test",  required_argument, 0, 'S'},  // 新增
        {"screen-text",  required_argument, 0, 'U'},  // 新增
        {"help",         no_argument,       0, 'h'},
        {0, 0, 0, 0}
    };

    int opt, option_index = 0;
    // 解析命令行参数
    while ((opt = getopt_long(argc, argv,
                              "D:m:C:g:F:o:d:r:c:b:t:wVei:R:T:s:f:S:U:h",
                              long_options, &option_index)) != -1) {
        switch (opt) {
        case 'D': params.card = atoi(optarg); break;
        case 'm':
            if (strcmp(optarg, "playback") == 0) params.mode = 0;
            else if (strcmp(optarg, "capture") == 0) params.mode = 1;
            else { fprintf(stderr, "Invalid mode\n"); return 1; }
            break;
        case 'C':  // 支持多次 -C 指定多个通道
            params.num_channels++;
            params.channels = realloc(params.channels,
                                      params.num_channels * sizeof(int));
            params.channels[params.num_channels - 1] = atoi(optarg);
            break;
        case 'g': params.gain = atoi(optarg); break;
        case 'F': params.play_filename = optarg; break;
        case 'o': params.rec_prefix = optarg; break;
        case 'd': params.duration = atoi(optarg); break;
        case 'r': params.sample_rate = atoi(optarg); break;
        case 'c': params.channels_cap = atoi(optarg); break;
        case 'b': params.bits = atoi(optarg); break;
        case 't':
            if (strcmp(optarg, "wav") == 0) params.raw_output = 0;
            else if (strcmp(optarg, "pcm") == 0) params.raw_output = 1;
            else { fprintf(stderr, "Invalid output type\n"); return 1; }
            break;
        case 'w': params.raw_play = 1; break;
        case 'V': test_fpga_version(); return 0;
        case 'e': test_fpga_date(); return 0;
        case 'i': test_es8311_id(atoi(optarg)); return 0;
        case 'R': {
            unsigned long val = strtoul(optarg, NULL, 0);
            if (val > 0x3FF) {
                fprintf(stderr, "Relay mask out of range\n"); return 1;
            }
            params.relay_mask = (uint16_t)val;
            params.mode = 2; break;
        }
        case 'T':
            params.dma_test = 1;
            params.dma_cmd = strdup(optarg);
            params.mode = 3; break;
        case 's': params.dma_size = strtoul(optarg, NULL, 0); break;
        case 'f': params.dma_file = optarg; break;
        case 'S':                               // 屏幕测试命令
            params.screen_test = 1;
            params.screen_cmd = strdup(optarg);
            params.mode = 4; break;
        case 'U':                               // 屏幕写文本字符串
            params.screen_text = strdup(optarg);
            break;
        case 'h': print_usage(argv[0]); return 0;
        default: print_usage(argv[0]); return 1;
        }
    }

    // 根据 mode 执行对应的测试
    if (params.mode == 4) {                     // 屏幕测试
        if (!params.screen_cmd) {
            fprintf(stderr, "Missing screen command\n"); return 1;
        }
        execute_screen_test(&params);
        return 0;
    }

    if (params.mode == 3) {                     // DMA 字符设备测试
        if (!params.dma_cmd) {
            fprintf(stderr, "Missing DMA command\n"); return 1;
        }
        return execute_dma_test(&params);
    }

    if (params.mode == 2) {                     // 继电器控制
        return test_relay(params.relay_mask);
    }

    if (params.mode == -1) {
        fprintf(stderr, "Please specify a mode (-m, -R, --dma-test, --screen-test, or query option)\n");
        return 1;
    }

    // 音频播放/录音模式
    if (params.num_channels == 0) {
        // 未指定通道时使用默认通道: 播放=0, 录音=5
        params.num_channels = 1;
        params.channels = malloc(sizeof(int));
        params.channels[0] = (params.mode == 0) ? 0 : 5;
        printf("No channel specified, using default %d\n", params.channels[0]);
    }

    int ret = 0;
    for (int i = 0; i < params.num_channels; i++) {
        int ch = params.channels[i];
        if (params.mode == 0) {                 // 播放
            if (ch < 0 || ch > 4) {
                fprintf(stderr, "Playback channel must be 0~4\n");
                ret = -1; break;
            }
            printf("\n===== Playback on channel %d =====\n", ch);
            if (play_on_channel(params.card, ch, &params) < 0) {
                ret = -1; break;
            }
        } else {                                // 录音
            if (ch < 5 || ch > 9) {
                fprintf(stderr, "Capture channel must be 5~9\n");
                ret = -1; break;
            }
            printf("\n===== Capture from channel %d =====\n", ch);
            if (capture_on_channel(params.card, ch, &params) < 0) {
                ret = -1; break;
            }
        }
        if (i < params.num_channels - 1)
            sleep(1);  // 通道间稍作延时，避免硬件冲突
    }

    free(params.channels);
    free(params.screen_cmd);
    free(params.screen_text);
    return ret;
}