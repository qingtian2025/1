/**
 * usb_audio_test.c - 通用 USB 音频设备测试程序，for test CJC6811A/CJC6822A driver
 *
 * 功能：
 *   1. 播放模式：播放本地 WAV 文件或原始 PCM 文件到扬声器
 *   2. 录音模式：录制麦克风输入，保存为 WAV 或原始 PCM 文件
 *   3. 回声模式：实时将麦克风音频从扬声器播放（简单回声）
 *
 * 编译：gcc -o usb_audio_test usb_audio_test.c -lasound -lm
 *
 * 使用示例：
 *   # 播放 WAV 文件
 *   ./usb_audio_test -m play -f rec.wav -C 1
 *
 *   # 播放原始 PCM 文件（必须指定采样率、声道数、位深）
 *   ./usb_audio_test -m play --raw -f rec.pcm -r 48000 -C 1 -c 1 -b 16
 *
 *   # 录音 5 秒保存为 WAV
 *   ./usb_audio_test -m record -o rec.wav -d 5 -C 1 -c 1 -r 48000
 *
 *   # 录音 5 秒保存为原始 PCM
 *   ./usb_audio_test -m record -o rec.pcm -d 5 -t pcm -r 48000 -C 1 -c 1
 *
 *   # 回声测试 10 秒
 *   ./usb_audio_test -m echo -d 10 -C 1
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <getopt.h>
#include <signal.h>
#include <math.h>
#include <alsa/asoundlib.h>

/* 全局标志，用于 Ctrl+C 退出 */
static volatile int keep_running = 1;

/* WAV 文件头结构（44 字节标准 PCM 格式）*/
typedef struct
{
    char chunkID[4];              /* "RIFF" */
    unsigned int chunkSize;       /* 文件总长度 - 8 */
    char format[4];               /* "WAVE" */
    char subchunk1ID[4];          /* "fmt " */
    unsigned int subchunk1Size;   /* 16 (PCM) */
    unsigned short audioFormat;   /* 1 = PCM */
    unsigned short numChannels;   /* 声道数 */
    unsigned int sampleRate;      /* 采样率 */
    unsigned int byteRate;        /* 每秒字节数 */
    unsigned short blockAlign;    /* 块对齐 */
    unsigned short bitsPerSample; /* 位深 */
    char subchunk2ID[4];          /* "data" */
    unsigned int subchunk2Size;   /* 音频数据大小（字节）*/
} wav_header_t;

/* 信号处理函数 */
static void signal_handler(int sig)
{
    (void)sig;
    keep_running = 0;
}

/* ======================== 原始 PCM 播放 ======================== */

/**
 * 播放原始 PCM 文件到指定的 PCM 设备
 * @param pcm: 已打开并配置好的 PCM 句柄
 * @param filename: PCM 文件路径
 * @param sample_rate: 采样率（Hz）
 * @param channels: 声道数（1 或 2）
 * @param bits_per_sample: 位深（16 或 24）
 * @return 0 成功，负数失败
 */
static int play_raw_to_pcm(snd_pcm_t *pcm, const char *filename,
                           unsigned int sample_rate, unsigned int channels,
                           unsigned int bits_per_sample)
{
    FILE *fp;
    size_t frame_size = channels * (bits_per_sample / 8);
    short *buffer; /* 使用 16 位缓冲区，24 位需特殊处理，简化处理为 16 位 */
    int period_frames = 1024;
    int err;
    size_t total_frames, frames_played = 0;
    long file_size;

    fp = fopen(filename, "rb");
    if (!fp)
    {
        perror("fopen");
        return -1;
    }

    /* 获取文件大小，计算总帧数 */
    fseek(fp, 0, SEEK_END);
    file_size = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    total_frames = file_size / frame_size;
    if (total_frames == 0)
    {
        fprintf(stderr, "PCM 文件为空或大小与参数不匹配\n");
        fclose(fp);
        return -1;
    }

    printf("PCM 信息: %u Hz, %u 声道, %u 位, 总帧数=%zu\n",
           sample_rate, channels, bits_per_sample, total_frames);

    /* 配置 PCM 硬件参数 */
    snd_pcm_hw_params_t *params;
    snd_pcm_hw_params_alloca(&params);
    snd_pcm_hw_params_any(pcm, params);
    snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (bits_per_sample == 16)
        snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S16_LE);
    else if (bits_per_sample == 24)
        snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S24_LE);
    else
    {
        fprintf(stderr, "不支持的位深: %u (仅支持 16 或 24)\n", bits_per_sample);
        fclose(fp);
        return -1;
    }
    snd_pcm_hw_params_set_channels(pcm, params, channels);
    unsigned int rate = sample_rate;
    snd_pcm_hw_params_set_rate_near(pcm, params, &rate, 0);
    if (snd_pcm_hw_params(pcm, params) < 0)
    {
        fprintf(stderr, "无法设置硬件参数\n");
        fclose(fp);
        return -1;
    }

    /* 分配缓冲区，使用 16 位通用类型（24 位数据需用 3 字节存储，简化用 4 字节？这里简单处理，假设 16 位）*/
    /* 为简化代码，仅处理 16 位，24 位需单独处理（可扩容缓冲区）。实际中 16 位最常见。*/
    if (bits_per_sample != 16)
    {
        fprintf(stderr, "注意：测试程序仅完整支持 16 位 PCM，24 位可能工作不正常\n");
    }
    buffer = malloc(period_frames * frame_size);
    if (!buffer)
    {
        perror("malloc");
        fclose(fp);
        return -1;
    }

    snd_pcm_prepare(pcm);
    printf("播放中... (按 Ctrl+C 停止)\n");

    while (keep_running && frames_played < total_frames)
    {
        size_t frames_to_read = period_frames;
        if (frames_played + frames_to_read > total_frames)
            frames_to_read = total_frames - frames_played;
        size_t bytes_to_read = frames_to_read * frame_size;
        size_t n = fread(buffer, 1, bytes_to_read, fp);
        if (n == 0)
            break;
        int frames = n / frame_size;
        err = snd_pcm_writei(pcm, buffer, frames);
        if (err == -EPIPE)
        {
            fprintf(stderr, "欠载，恢复中...\n");
            snd_pcm_prepare(pcm);
            continue;
        }
        else if (err < 0)
        {
            fprintf(stderr, "写入错误: %s\n", snd_strerror(err));
            break;
        }
        frames_played += err;
        printf("\r进度: %.1f%%", (float)frames_played / total_frames * 100);
        fflush(stdout);
    }
    printf("\n播放完成\n");

    snd_pcm_drain(pcm);
    free(buffer);
    fclose(fp);
    return 0;
}

/* ======================== WAV 播放 ======================== */

/**
 * 播放 WAV 文件到指定的 PCM 设备
 * @param pcm: 已打开并配置好的 PCM 句柄
 * @param filename: WAV 文件路径
 * @return 0 成功，负数失败
 */
static int play_wav_to_pcm(snd_pcm_t *pcm, const char *filename)
{
    FILE *fp;
    wav_header_t hdr;
    size_t frame_size;
    short *buffer;
    int period_frames = 1024;
    int err;
    size_t total_frames, frames_played = 0;

    fp = fopen(filename, "rb");
    if (!fp)
    {
        perror("fopen");
        return -1;
    }

    /* 读取 WAV 头 */
    if (fread(&hdr, sizeof(hdr), 1, fp) != 1)
    {
        fprintf(stderr, "读取 WAV 头失败\n");
        fclose(fp);
        return -1;
    }

    /* 校验 WAV 格式（必须是 RIFF/WAVE/PCM）*/
    if (memcmp(hdr.chunkID, "RIFF", 4) != 0 ||
        memcmp(hdr.format, "WAVE", 4) != 0 ||
        hdr.audioFormat != 1)
    {
        fprintf(stderr, "无效或非 PCM 格式的 WAV 文件\n");
        fclose(fp);
        return -1;
    }

    frame_size = hdr.numChannels * (hdr.bitsPerSample / 8);
    total_frames = hdr.subchunk2Size / frame_size;

    printf("WAV 信息: %u Hz, %u 声道, %u 位, 总帧数=%zu\n",
           hdr.sampleRate, hdr.numChannels, hdr.bitsPerSample, total_frames);

    /* 配置 PCM 硬件参数 */
    snd_pcm_hw_params_t *params;
    snd_pcm_hw_params_alloca(&params);
    snd_pcm_hw_params_any(pcm, params);
    snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, params,
                                 hdr.bitsPerSample == 16 ? SND_PCM_FORMAT_S16_LE : SND_PCM_FORMAT_S24_LE);
    snd_pcm_hw_params_set_channels(pcm, params, hdr.numChannels);
    unsigned int rate = hdr.sampleRate;
    snd_pcm_hw_params_set_rate_near(pcm, params, &rate, 0);
    if (snd_pcm_hw_params(pcm, params) < 0)
    {
        fprintf(stderr, "无法设置硬件参数\n");
        fclose(fp);
        return -1;
    }

    buffer = malloc(period_frames * frame_size);
    if (!buffer)
    {
        perror("malloc");
        fclose(fp);
        return -1;
    }

    /* 定位到音频数据开始（通常 WAV 头为 44 字节）*/
    fseek(fp, sizeof(hdr), SEEK_SET);
    snd_pcm_prepare(pcm);
    printf("播放中... (按 Ctrl+C 停止)\n");

    while (keep_running && frames_played < total_frames)
    {
        size_t frames_to_read = period_frames;
        if (frames_played + frames_to_read > total_frames)
            frames_to_read = total_frames - frames_played;
        size_t bytes_to_read = frames_to_read * frame_size;
        size_t n = fread(buffer, 1, bytes_to_read, fp);
        if (n == 0)
            break;
        int frames = n / frame_size;
        err = snd_pcm_writei(pcm, buffer, frames);
        if (err == -EPIPE)
        {
            fprintf(stderr, "欠载，恢复中...\n");
            snd_pcm_prepare(pcm);
            continue;
        }
        else if (err < 0)
        {
            fprintf(stderr, "写入错误: %s\n", snd_strerror(err));
            break;
        }
        frames_played += err;
        printf("\r进度: %.1f%%", (float)frames_played / total_frames * 100);
        fflush(stdout);
    }
    printf("\n播放完成\n");

    snd_pcm_drain(pcm);
    free(buffer);
    fclose(fp);
    return 0;
}

/**
 * 播放模式入口：根据是否为原始 PCM 选择相应函数
 * @param device: PCM 设备名
 * @param filename: 文件路径
 * @param raw: 是否为原始 PCM
 * @param rate: 采样率（原始模式必需）
 * @param channels: 声道数（原始模式必需）
 * @param bits: 位深（原始模式必需）
 * @return 0 成功，负数失败
 */
static int test_playback(const char *device, const char *filename, int raw,
                         unsigned int rate, unsigned int channels, unsigned int bits)
{
    snd_pcm_t *pcm;
    int err;

    err = snd_pcm_open(&pcm, device, SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0)
    {
        fprintf(stderr, "无法打开设备 %s: %s\n", device, snd_strerror(err));
        return -1;
    }

    if (raw)
    {
        err = play_raw_to_pcm(pcm, filename, rate, channels, bits);
    }
    else
    {
        err = play_wav_to_pcm(pcm, filename);
    }
    snd_pcm_close(pcm);
    return err;
}

/* ======================== 录音模式 ======================== */

/**
 * 录音模式：录制麦克风输入，保存为 WAV 或原始 PCM
 * @param device: PCM 设备名
 * @param duration: 录音时长（秒）
 * @param rate: 采样率
 * @param channels: 声道数
 * @param outfile: 输出文件名
 * @param output_raw: 1 表示输出原始 PCM，0 表示输出 WAV
 * @return 0 成功，负数失败
 */
static int test_capture(const char *device, int duration, int rate, int channels,
                        const char *outfile, int output_raw)
{
    snd_pcm_t *pcm;
    snd_pcm_hw_params_t *params;
    snd_pcm_uframes_t period_frames = 1024;
    short *buffer;
    FILE *fp;
    int total_frames = rate * duration;
    int frames_captured = 0;
    int err;

    err = snd_pcm_open(&pcm, device, SND_PCM_STREAM_CAPTURE, 0);
    if (err < 0)
    {
        fprintf(stderr, "无法打开设备 %s: %s\n", device, snd_strerror(err));
        return -1;
    }

    snd_pcm_hw_params_alloca(&params);
    snd_pcm_hw_params_any(pcm, params);
    err = snd_pcm_hw_params_set_access(pcm, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    if (err < 0)
        goto error;
    err = snd_pcm_hw_params_set_format(pcm, params, SND_PCM_FORMAT_S16_LE);
    if (err < 0)
        goto error;
    err = snd_pcm_hw_params_set_channels(pcm, params, channels);
    if (err < 0)
        goto error;
    err = snd_pcm_hw_params_set_rate_near(pcm, params, &rate, 0);
    if (err < 0)
        goto error;
    err = snd_pcm_hw_params_set_period_size_near(pcm, params, &period_frames, 0);
    if (err < 0)
        goto error;
    err = snd_pcm_hw_params(pcm, params);
    if (err < 0)
        goto error;

    buffer = malloc(period_frames * channels * sizeof(short));
    if (!buffer)
    {
        perror("malloc");
        err = -ENOMEM;
        goto error;
    }

    fp = fopen(outfile, "wb");
    if (!fp)
    {
        perror("fopen");
        err = -1;
        goto free_buffer;
    }

    /* 如果不是原始 PCM 输出，写入 WAV 头 */
    if (!output_raw)
    {
        unsigned int data_size = total_frames * channels * 2;
        unsigned int chunk_size = 36 + data_size;
        fwrite("RIFF", 1, 4, fp);
        fwrite(&chunk_size, 4, 1, fp);
        fwrite("WAVE", 1, 4, fp);
        fwrite("fmt ", 1, 4, fp);
        unsigned int fmt_size = 16;
        fwrite(&fmt_size, 4, 1, fp);
        unsigned short audio_fmt = 1;
        fwrite(&audio_fmt, 2, 1, fp);
        fwrite(&channels, 2, 1, fp);
        fwrite(&rate, 4, 1, fp);
        unsigned int byte_rate = rate * channels * 2;
        fwrite(&byte_rate, 4, 1, fp);
        unsigned short block_align = channels * 2;
        fwrite(&block_align, 2, 1, fp);
        unsigned short bits = 16;
        fwrite(&bits, 2, 1, fp);
        fwrite("data", 1, 4, fp);
        fwrite(&data_size, 4, 1, fp);
    }

    snd_pcm_prepare(pcm);
    printf("录音模式：%d Hz, %d 声道, %d 秒, 输出文件 %s\n", rate, channels, duration, outfile);
    if (output_raw)
        printf("格式: 原始 PCM (无文件头)\n");
    else
        printf("格式: WAV\n");
    printf("录音中... (按 Ctrl+C 停止)\n");
    signal(SIGINT, signal_handler);

    while (keep_running && frames_captured < total_frames)
    {
        int frames_to_read = period_frames;
        if (frames_captured + frames_to_read > total_frames)
            frames_to_read = total_frames - frames_captured;
        err = snd_pcm_readi(pcm, buffer, frames_to_read);
        if (err == -EPIPE)
        {
            fprintf(stderr, "过载，恢复中...\n");
            snd_pcm_prepare(pcm);
            continue;
        }
        else if (err < 0)
        {
            fprintf(stderr, "读取错误: %s\n", snd_strerror(err));
            break;
        }
        /* 直接写入原始 PCM 数据（无论哪种格式，音频数据都是相同的）*/
        fwrite(buffer, channels * 2, err, fp);
        frames_captured += err;
        printf("\r进度: %.1f%%", 100.0 * frames_captured / total_frames);
        fflush(stdout);
    }
    printf("\n录音完成\n");

    /* 如果是 WAV 输出，修正头部实际数据大小 */
    if (!output_raw)
    {
        unsigned int actual_data_size = frames_captured * channels * 2;
        unsigned int actual_chunk_size = 36 + actual_data_size;
        fseek(fp, 4, SEEK_SET);
        fwrite(&actual_chunk_size, 4, 1, fp);
        fseek(fp, 40, SEEK_SET);
        fwrite(&actual_data_size, 4, 1, fp);
    }

    fclose(fp);
    free(buffer);
    snd_pcm_close(pcm);
    return 0;

free_buffer:
    free(buffer);
error:
    fprintf(stderr, "PCM 错误: %s\n", snd_strerror(err));
    snd_pcm_close(pcm);
    return -1;
}

/* ======================== 回声模式（全双工） ======================== */

/**
 * 回声测试：同时录音和播放，实时将麦克风声音从扬声器输出
 * @param device: PCM 设备名
 * @param duration: 测试时长（秒）
 * @param rate: 采样率
 * @param channels: 声道数
 * @return 0 成功，负数失败
 */
static int test_echo(const char *device, int duration, int rate, int channels)
{
    snd_pcm_t *playback, *capture;
    snd_pcm_hw_params_t *params;
    snd_pcm_uframes_t period_frames = 1024;
    short *buffer;
    int total_frames = rate * duration;
    int frames_done = 0;
    int err;

    err = snd_pcm_open(&playback, device, SND_PCM_STREAM_PLAYBACK, 0);
    if (err < 0)
    {
        fprintf(stderr, "无法打开播放设备: %s\n", snd_strerror(err));
        return -1;
    }
    err = snd_pcm_open(&capture, device, SND_PCM_STREAM_CAPTURE, 0);
    if (err < 0)
    {
        fprintf(stderr, "无法打开录音设备: %s\n", snd_strerror(err));
        snd_pcm_close(playback);
        return -1;
    }

    snd_pcm_hw_params_alloca(&params);
    /* 设置播放参数 */
    snd_pcm_hw_params_any(playback, params);
    snd_pcm_hw_params_set_access(playback, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(playback, params, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(playback, params, channels);
    snd_pcm_hw_params_set_rate_near(playback, params, &rate, 0);
    snd_pcm_hw_params_set_period_size_near(playback, params, &period_frames, 0);
    err = snd_pcm_hw_params(playback, params);
    if (err < 0)
    {
        fprintf(stderr, "设置播放参数失败: %s\n", snd_strerror(err));
        goto error;
    }

    /* 设置录音参数（相同）*/
    snd_pcm_hw_params_any(capture, params);
    snd_pcm_hw_params_set_access(capture, params, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(capture, params, SND_PCM_FORMAT_S16_LE);
    snd_pcm_hw_params_set_channels(capture, params, channels);
    snd_pcm_hw_params_set_rate_near(capture, params, &rate, 0);
    snd_pcm_hw_params_set_period_size_near(capture, params, &period_frames, 0);
    err = snd_pcm_hw_params(capture, params);
    if (err < 0)
    {
        fprintf(stderr, "设置录音参数失败: %s\n", snd_strerror(err));
        goto error;
    }

    buffer = malloc(period_frames * channels * sizeof(short));
    if (!buffer)
    {
        perror("malloc");
        err = -ENOMEM;
        goto error;
    }

    snd_pcm_prepare(playback);
    snd_pcm_prepare(capture);
    printf("回声模式：%d Hz, %d 声道, %d 秒\n", rate, channels, duration);
    printf("对着麦克风说话，你将听到回声... (按 Ctrl+C 停止)\n");
    signal(SIGINT, signal_handler);

    while (keep_running && frames_done < total_frames)
    {
        int frames_to_do = period_frames;
        if (frames_done + frames_to_do > total_frames)
            frames_to_do = total_frames - frames_done;
        err = snd_pcm_readi(capture, buffer, frames_to_do);
        if (err == -EPIPE)
        {
            fprintf(stderr, "录音过载，恢复中...\n");
            snd_pcm_prepare(capture);
            continue;
        }
        else if (err < 0)
        {
            fprintf(stderr, "录音错误: %s\n", snd_strerror(err));
            break;
        }
        int frames_read = err;
        err = snd_pcm_writei(playback, buffer, frames_read);
        if (err == -EPIPE)
        {
            fprintf(stderr, "播放欠载，恢复中...\n");
            snd_pcm_prepare(playback);
            continue;
        }
        else if (err < 0)
        {
            fprintf(stderr, "播放错误: %s\n", snd_strerror(err));
            break;
        }
        frames_done += frames_read;
        printf("\r进度: %.1f%%", 100.0 * frames_done / total_frames);
        fflush(stdout);
    }
    printf("\n回声测试结束\n");

    snd_pcm_drain(playback);
    free(buffer);
    snd_pcm_close(playback);
    snd_pcm_close(capture);
    return 0;

error:
    snd_pcm_close(playback);
    snd_pcm_close(capture);
    return -1;
}

/* ======================== 帮助信息 ======================== */

static void print_usage(const char *prog)
{
    printf("用法: %s [选项]\n", prog);
    printf("选项:\n");
    printf("  -m, --mode <play|record|echo>  测试模式 (默认: play)\n");
    printf("  -d, --duration <sec>           测试时长 (仅 record/echo 模式，默认: 5)\n");
    printf("  -r, --rate <Hz>                采样率 (默认: 48000, 用于 record/echo 或 raw 播放)\n");
    printf("  -c, --channels <num>           声道数 (1 或 2，默认: 1，用于 record/echo 或 raw 播放)\n");
    printf("  -b, --bits <16|24>             位深 (仅 raw 播放模式必需，默认: 16)\n");
    printf("  -C, --card <num>               声卡号 (默认: 0, 将构造设备名 hw:<card>,0)\n");
    printf("  -f, --file <filename>          播放模式下的 WAV 或 PCM 文件路径\n");
    printf("  -o, --output <file>            录音输出文件名 (默认: test.wav)\n");
    printf("  -t, --type <wav|pcm>           录音输出格式 (默认: wav)\n");
    printf("      --raw                      将输入文件视为原始 PCM (无 WAV 头)，需配合 -r -c -b 使用\n");
    printf("  -h, --help                     显示帮助\n");
    printf("\n示例:\n");
    printf("  %s -m play -f music.wav                          # 播放 WAV 文件\n", prog);
    printf("  %s -m play --raw -f audio.pcm -r 48000 -c 2 -b 16  # 播放原始 PCM\n", prog);
    printf("  %s -m record -o rec.wav -d 5                      # 录音 5 秒为 WAV\n", prog);
    printf("  %s -m record -o rec.pcm -d 5 -t pcm               # 录音 5 秒为原始 PCM\n", prog);
    printf("  %s -m echo -d 10                                  # 回声测试 10 秒\n", prog);
}

static int raw_mode = 0;   // 播放时是否为原始 PCM
static int output_raw = 0; // 录音时是否输出原始 PCM (0=WAV, 1=PCM)
int main(int argc, char **argv)
{
    int mode = 0; // 0:play, 1:record, 2:echo
    int duration = 5;
    unsigned int rate = 48000;
    unsigned int channels = 1;
    unsigned int bits = 16;
    int card = 0;
    const char *filename = NULL;
    const char *outfile = "test.wav";

    static struct option long_options[] = {
        {"mode", required_argument, 0, 'm'},
        {"duration", required_argument, 0, 'd'},
        {"rate", required_argument, 0, 'r'},
        {"channels", required_argument, 0, 'c'},
        {"bits", required_argument, 0, 'b'},
        {"card", required_argument, 0, 'C'},
        {"file", required_argument, 0, 'f'},
        {"output", required_argument, 0, 'o'},
        {"type", required_argument, 0, 't'},
        {"raw", no_argument, 0, 'R'}, // 使用 'R' 作为选项字符
        {"help", no_argument, 0, 'h'},
        {0, 0, 0, 0}};
    int opt;
    int option_index = 0;
    while ((opt = getopt_long(argc, argv, "m:d:r:c:b:C:f:o:t:h", long_options, &option_index)) != -1)
    {
        switch (opt)
        {
        case 'm':
            if (strcmp(optarg, "play") == 0)
                mode = 0;
            else if (strcmp(optarg, "record") == 0)
                mode = 1;
            else if (strcmp(optarg, "echo") == 0)
                mode = 2;
            else
            {
                fprintf(stderr, "无效模式: %s\n", optarg);
                return 1;
            }
            break;
        case 'R':
            raw_mode = 1;
            break;
        case 'd':
            duration = atoi(optarg);
            break;
        case 'r':
            rate = atoi(optarg);
            break;
        case 'c':
            channels = atoi(optarg);
            break;
        case 'b':
            bits = atoi(optarg);
            break;
        case 'C':
            card = atoi(optarg);
            break;
        case 'f':
            filename = optarg;
            break;
        case 'o':
            outfile = optarg;
            break;
        case 't':
            if (strcmp(optarg, "wav") == 0)
                output_raw = 0;
            else if (strcmp(optarg, "pcm") == 0)
                output_raw = 1;
            else
            {
                fprintf(stderr, "无效格式: %s\n", optarg);
                return 1;
            }
            break;
        case 'h':
            print_usage(argv[0]);
            return 0;
        case 0: /* 长选项 --raw 已设置 raw_mode */
            break;
        default:
            print_usage(argv[0]);
            return 1;
        }
    }

    /* 构造 PCM 设备名 */
    char device[32];
    snprintf(device, sizeof(device), "hw:%d,0", card);

    /* 参数有效性检查 */
    if (channels != 1 && channels != 2)
    {
        fprintf(stderr, "声道数必须是 1 或 2\n");
        return 1;
    }
    if (mode == 0 && !filename)
    {
        fprintf(stderr, "播放模式需要指定 -f 参数\n");
        return 1;
    }
    if (mode == 0 && raw_mode && (rate == 0 || channels == 0))
    {
        fprintf(stderr, "原始 PCM 播放模式必须指定采样率 (-r)、声道数 (-c) 和位深 (-b)\n");
        return 1;
    }

    /* 执行对应测试 */
    switch (mode)
    {
    case 0:
        return test_playback(device, filename, raw_mode, rate, channels, bits);
    case 1:
        return test_capture(device, duration, rate, channels, outfile, output_raw);
    case 2:
        return test_echo(device, duration, rate, channels);
    default:
        fprintf(stderr, "无效模式\n");
        return 1;
    }
}
