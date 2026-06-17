/**
 * jx_audio.h - 申威831音频驱动封装库头文件
 *
 * 该库提供：
 *   - 多通道播放/录音
 *   - 增益调节
 *   - 音频路由切换
 *   - 采样率设置
 *   - 迪文串口屏控制（页面切换、文本显示、变量读写、触摸读取、背光调节）
 *
 * 编译链接：使用 -ljx_audio 并确保 libjx_audio.so 在库路径中。
 */

#ifndef JX_AUDIO_H
#define JX_AUDIO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ==================== 音频控制接口 ==================== */

/**
 * jx_audio_init - 初始化音频库（必须在使用其他函数前调用一次）
 * @card: ALSA 声卡编号（例如 7）
 * 该函数会初始化内部数据结构，并尝试打开串口屏设备（若失败不影响音频功能）。
 * @return 0 成功，负值失败
 */
int jx_audio_init(int card);

/**
 * jx_audio_exit - 反初始化，释放资源（程序退出前调用）
 */
void jx_audio_exit(void);

/**
 * jx_audio_play - 向指定通道播放音频数据
 * @channel: 通道号（0~4，有效）
 * @buf:     音频数据缓冲区（16位有符号小端 PCM，单声道）
 * @len:     缓冲区长度（字节）
 * @return 实际写入的字节数，负值表示错误
 */
int jx_audio_play(int channel, const unsigned char *buf, int len);

/**
 * jx_audio_capture - 从指定通道录音
 * @channel: 通道号（5~9，有效）
 * @buf:     存放录音数据的缓冲区
 * @len:     缓冲区长度（字节）
 * @return 实际读取的字节数，负值表示错误
 */
int jx_audio_capture(int channel, unsigned char *buf, int len);

/**
 * jx_audio_set_gain - 设置指定通道的增益
 * @channel: 通道号（0~9）
 * @dir:     0 = 播放增益，1 = 录音增益
 * @gain:    增益值（分贝），播放范围：-13 ~ 3 dB，录音范围：-3 ~ 13 dB
 * @return 0 成功，负值失败
 */
int jx_audio_set_gain(int channel, int dir, float gain);

/**
 * jx_audio_set_route - 单独控制指定通道的路由（不影响其他通道）
 * @channel: 通道号 0~9
 * @mode:    0 = 切换到3.5mm接口，1 = 切换到2/4线接口
 * @return 0 成功，负值失败
 */
int jx_audio_set_route(int channel, int mode);

/**
 * jx_audio_set_route_all - 全局切换所有通道
 * @mode: 0 = 全部3.5mm，1 = 全部2/4线
 * @return 0 成功，负值失败
 */
int jx_audio_set_route_all(int mode);

/**
 * jx_audio_set_route_mask - 掩码控制继电器
 * @mask: bit0~bit9 对应通道0~9，1 = 2/4线，0 = 3.5mm
 * @return 0 成功，负值失败
 */
int jx_audio_set_route_mask(int mask);

/**
 * jx_audio_get_route_mask - 获取当前路由掩码
 * @return 掩码值 (0~0x3FF)
 */
int jx_audio_get_route_mask(void);

/**
 * jx_audio_set_samplerate - 设置全局采样率（所有通道共用，默认48kHz）
 * @rate: 采样率，支持 16000, 32000, 48000
 * @return 0 成功，负值失败
 */
int jx_audio_set_samplerate(int rate);

/* ==================== 迪文串口屏控制接口 ==================== */

/**
 * jx_display_set_page - 切换屏幕页面
 * @page_id: 页面 ID (0~255，对应 DGUS 工程配置)
 * @return 0 成功，<0 失败
 */
int jx_display_set_page(uint16_t page_id);

/**
 * jx_display_write_text - 在指定变量地址显示 ASCII 字符串
 * @addr: 文本控件的变量地址（VP）
 * @str:  要显示的字符串，以 '\0' 结尾
 * @return 0 成功，<0 失败
 */
int jx_display_write_text(uint16_t addr, const char *str);

/**
 * jx_display_write_vp - 向变量存储器写入多字数据
 * @addr:     起始变量地址
 * @data:     16 位字数组
 * @word_len: 字数（不是字节数）
 * @return 0 成功，<0 失败
 */
int jx_display_write_vp(uint16_t addr, const uint16_t *data, unsigned int word_len);

/**
 * jx_display_read_vp - 从变量存储器读取多字数据
 * @addr:     起始变量地址
 * @word_len: 要读取的字数
 * @buf:      输出缓冲区，存放读取到的字（由调用者分配）
 * @return 实际读取的字数，<0 失败
 */
int jx_display_read_vp(uint16_t addr, unsigned int word_len, uint16_t *buf);

/**
 * jx_display_read_touch - 读取触摸屏按下的坐标（一次）
 * @x: 输出 X 坐标（可为 NULL）
 * @y: 输出 Y 坐标（可为 NULL）
 * @return 1 表示有触摸事件，0 表示无触摸，<0 失败
 */
int jx_display_read_touch(uint16_t *x, uint16_t *y);

/**
 * jx_display_set_brightness - 设置屏幕背光亮度（0~100）
 * @brightness: 亮度百分比
 * @return 0 成功，<0 失败
 */
int jx_display_set_brightness(uint8_t brightness);

#ifdef __cplusplus
}
#endif

#endif /* JX_AUDIO_H */