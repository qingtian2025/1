/**
 * jx_audio_test.c - 应用层接口测试程序
 *
 * 演示如何使用 jx_audio 库进行音频播放、录音以及串口屏控制。
 * 编译：gcc -o jx_audio_test jx_audio_test.c -ljx_audio -lm
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <math.h>
#include "jx_audio.h"

#define SAMPLE_RATE 48000
#define DURATION    2
#define PLAY_CH     0
#define CAPTURE_CH  5

/**
 * generate_sine - 生成正弦波样本（16位有符号小端）
 * @buf:    输出缓冲区
 * @frames: 帧数
 * @freq:   频率（Hz）
 */
static void generate_sine(short *buf, int frames, int freq)
{
    double phase = 0.0;
    double step = 2.0 * M_PI * freq / SAMPLE_RATE;
    for (int i = 0; i < frames; i++) {
        buf[i] = (short)(32767 * sin(phase));
        phase += step;
        if (phase >= 2.0 * M_PI)
            phase -= 2.0 * M_PI;
    }
}

int main(int argc, char *argv[])
{
    short play_buf[SAMPLE_RATE * DURATION];
    short rec_buf[SAMPLE_RATE * DURATION];
    int ret;

    /* 根据实际系统调整声卡编号，例如 dmesg 显示 Card number: 7 */
    int card_num = 7;
    jx_audio_init(card_num);

    /* 设置采样率 */
    jx_audio_set_samplerate(48000);

    /* 设置增益 */
    jx_audio_set_gain(PLAY_CH, 0, 0.0f);   // 播放增益 0dB
    jx_audio_set_gain(CAPTURE_CH, 1, 6.0f); // 录音增益 6dB

    /* 单独控制路由：通道0切换到2/4线，通道5切换到3.5mm */
    jx_audio_set_route(0, 1);
    jx_audio_set_route(5, 0);
    printf("Route mask after individual control: 0x%03X\n", jx_audio_get_route_mask());

    /* 全局切换（可选） */
    // jx_audio_set_route_all(1);

    /* ---------- 播放测试 ---------- */
    generate_sine(play_buf, SAMPLE_RATE * DURATION, 1000);
    printf("Playing...\n");
    ret = jx_audio_play(PLAY_CH, (unsigned char *)play_buf, sizeof(play_buf));
    if (ret < 0)
        printf("Play error\n");
    else
        printf("Playback completed, %d bytes\n", ret);

    /* ---------- 录音测试 ---------- */
    printf("Recording...\n");
    ret = jx_audio_capture(CAPTURE_CH, (unsigned char *)rec_buf, sizeof(rec_buf));
    if (ret < 0) {
        printf("Capture error\n");
    } else {
        FILE *fp = fopen("rec.pcm", "wb");
        fwrite(rec_buf, 1, ret, fp);
        fclose(fp);
        printf("Capture completed, %d bytes saved to rec.pcm\n", ret);
    }

    /* ---------- 串口屏操作示例 ---------- */
    /*
    jx_display_set_page(0);
    jx_display_write_text(0x1000, "SW831 Ready");
    uint16_t touch_x, touch_y;
    if (jx_display_read_touch(&touch_x, &touch_y) > 0)
        printf("Touch at (%u, %u)\n", touch_x, touch_y);
    */

    jx_audio_exit();
    return 0;
}