/* SPDX-License-Identifier: GPL-2.0 */
/*
 * sw831_control.c - ALSA Mixer 控件实现
 *
 * 功能：
 *   为每个 ES8311 通道提供独立的音量控制：
 *     - 播放通道（0~4）："ChX Playback Volume"，控制 DAC 音量。
 *     - 录音通道（5~9）："ChX Capture Volume"，控制 ADC 音量。
 *
 * 控件值范围：0~255，对应 ES8311 硬件音量寄存器（0~255，线性或对数，由 ES8311 内部映射）。
 *
 * 注意：音量设置会立即通过 I2C 写入对应的 ES8311 芯片，而不只是缓存。
 */

#include "sw831_audio.h"

/* 音量控件信息回调：定义值范围 0~255 */
static int sw831_vol_info(struct snd_kcontrol *kcontrol,
                          struct snd_ctl_elem_info *uinfo)
{
    uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
    uinfo->count = 1;
    uinfo->value.integer.min = 0;
    uinfo->value.integer.max = 255;
    return 0;
}
/* 开关控件信息 */
static int sw831_switch_info(struct snd_kcontrol *kcontrol,
                             struct snd_ctl_elem_info *uinfo)
{
    uinfo->type = SNDRV_CTL_ELEM_TYPE_BOOLEAN;
    uinfo->count = 1;
    uinfo->value.integer.min = 0;
    uinfo->value.integer.max = 1;
    return 0;
}

/* 整数范围控件信息（最大值由 private_value 给出）*/
static int sw831_range_info(struct snd_kcontrol *kcontrol,
                            struct snd_ctl_elem_info *uinfo)
{
    uinfo->type = SNDRV_CTL_ELEM_TYPE_INTEGER;
    uinfo->count = 1;
    uinfo->value.integer.min = 0;
    uinfo->value.integer.max = kcontrol->private_value;
    return 0;
}

/* 播放音量 get 回调：从设备缓存中读取当前音量，避免频繁 I2C 读取 */
static int sw831_playback_vol_get(struct snd_kcontrol *kcontrol,
                                  struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value; /* 控件私有值存储通道号 */
    if (dev->es8311_devices[ch])
        ucontrol->value.integer.value[0] = dev->es8311_devices[ch]->dac_volume;
    else
        ucontrol->value.integer.value[0] = 0xC0; /* 默认值 -6dB */
    return 0;
}

/* 播放音量 put 回调：调用 es8311_set_dac_volume 通过 I2C 写入硬件 */
static int sw831_playback_vol_put(struct snd_kcontrol *kcontrol,
                                  struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    unsigned int vol = ucontrol->value.integer.value[0];
    if (vol > 255)
        vol = 255;
    return es8311_set_dac_volume(dev, ch, vol);
}

/* 录音音量 get 回调 */
static int sw831_capture_vol_get(struct snd_kcontrol *kcontrol,
                                 struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    if (dev->es8311_devices[ch])
        ucontrol->value.integer.value[0] = dev->es8311_devices[ch]->adc_volume;
    else
        ucontrol->value.integer.value[0] = 0xC0;
    return 0;
}

/* 录音音量 put 回调 */
static int sw831_capture_vol_put(struct snd_kcontrol *kcontrol,
                                 struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    unsigned int vol = ucontrol->value.integer.value[0];
    if (vol > 255)
        vol = 255;
    return es8311_set_adc_volume(dev, ch, vol);
}

/* ------------------------ ADC PGA 增益控件 ------------------------ */
static int sw831_adc_pga_get(struct snd_kcontrol *kcontrol,
                             struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    u8 val;
    if (es8311_read_reg(dev, ch, ES8311_SYSTEM_REG14, &val) == 0)
        ucontrol->value.integer.value[0] = val & 0x0F;
    else
        ucontrol->value.integer.value[0] = 0;
    return 0;
}
static int sw831_adc_pga_put(struct snd_kcontrol *kcontrol,
                             struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    unsigned int gain = ucontrol->value.integer.value[0];
    return es8311_set_adc_pga_gain(dev, ch, gain);
}

/* ------------------------ ALC 使能控件 ------------------------ */
static int sw831_alc_enable_get(struct snd_kcontrol *kcontrol,
                                struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    u8 val;
    if (es8311_read_reg(dev, ch, ES8311_ADC_REG18, &val) == 0)
        ucontrol->value.integer.value[0] = (val >> 7) & 1;
    else
        ucontrol->value.integer.value[0] = 0;
    return 0;
}
static int sw831_alc_enable_put(struct snd_kcontrol *kcontrol,
                                struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    bool enable = ucontrol->value.integer.value[0];
    return es8311_set_alc_enable(dev, ch, enable);
}

/* ------------------------ ALC 窗口大小控件 ------------------------ */
static int sw831_alc_winsize_get(struct snd_kcontrol *kcontrol,
                                 struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    u8 val;
    if (es8311_read_reg(dev, ch, ES8311_ADC_REG18, &val) == 0)
        ucontrol->value.integer.value[0] = val & 0x3F;
    else
        ucontrol->value.integer.value[0] = 0;
    return 0;
}
static int sw831_alc_winsize_put(struct snd_kcontrol *kcontrol,
                                 struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    unsigned int winsize = ucontrol->value.integer.value[0];
    return es8311_set_alc_winsize(dev, ch, winsize);
}

/* ------------------------ DRC 使能控件 ------------------------ */
static int sw831_drc_enable_get(struct snd_kcontrol *kcontrol,
                                struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    u8 val;
    if (es8311_read_reg(dev, ch, ES8311_DAC_REG34, &val) == 0)
        ucontrol->value.integer.value[0] = (val >> 7) & 1;
    else
        ucontrol->value.integer.value[0] = 0;
    return 0;
}
static int sw831_drc_enable_put(struct snd_kcontrol *kcontrol,
                                struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    bool enable = ucontrol->value.integer.value[0];
    return es8311_set_drc_enable(dev, ch, enable);
}

/* ------------------------ DRC 窗口大小控件 ------------------------ */
static int sw831_drc_winsize_get(struct snd_kcontrol *kcontrol,
                                 struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    u8 val;
    if (es8311_read_reg(dev, ch, ES8311_DAC_REG34, &val) == 0)
        ucontrol->value.integer.value[0] = val & 0x7F;
    else
        ucontrol->value.integer.value[0] = 0;
    return 0;
}
static int sw831_drc_winsize_put(struct snd_kcontrol *kcontrol,
                                 struct snd_ctl_elem_value *ucontrol)
{
    struct sw831_audio_dev *dev = snd_kcontrol_chip(kcontrol);
    int ch = kcontrol->private_value;
    unsigned int winsize = ucontrol->value.integer.value[0];
    return es8311_set_drc_winsize(dev, ch, winsize);
}
/*
 * 初始化所有 Mixer 控件
 * 为每个播放通道创建 "ChX Playback Volume"，为每个录音通道创建 "ChX Capture Volume"。
 */
int sw831_controls_init(struct sw831_audio_dev *dev)
{
    int i, err;
    struct snd_kcontrol_new control;

    for (i = 0; i < PLAYBACK_CHANNELS; i++)
    {
        char name[48];
        snprintf(name, sizeof(name), "Ch%d Playback Volume", i);
        memset(&control, 0, sizeof(control));
        control.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
        control.name = name;
        control.access = SNDRV_CTL_ELEM_ACCESS_READWRITE;
        control.info = sw831_vol_info;
        control.get = sw831_playback_vol_get;
        control.put = sw831_playback_vol_put;
        control.private_value = i; /* 传递通道号 */
        err = snd_ctl_add(dev->card, snd_ctl_new1(&control, dev));
        if (err < 0)
            return err;
    }
    for (i = PLAYBACK_CHANNELS; i < MAX_ES8311_CHANNELS; i++)
    {
        char name[48];
        snprintf(name, sizeof(name), "Ch%d Capture Volume", i);
        memset(&control, 0, sizeof(control));
        control.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
        control.name = name;
        control.access = SNDRV_CTL_ELEM_ACCESS_READWRITE;
        control.info = sw831_vol_info;
        control.get = sw831_capture_vol_get;
        control.put = sw831_capture_vol_put;
        control.private_value = i;
        err = snd_ctl_add(dev->card, snd_ctl_new1(&control, dev));
        if (err < 0)
            return err;
    }

    /* 为每个录音通道添加 ADC PGA 增益（0~10）*/
    for (i = PLAYBACK_CHANNELS; i < MAX_ES8311_CHANNELS; i++)
    {
        char name[48];
        snprintf(name, sizeof(name), "Ch%d ADC PGA Gain", i);
        memset(&control, 0, sizeof(control));
        control.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
        control.name = name;
        control.access = SNDRV_CTL_ELEM_ACCESS_READWRITE;
        control.info = sw831_range_info;
        control.get = sw831_adc_pga_get;
        control.put = sw831_adc_pga_put;
        control.private_value = 10; /* 最大值 10 */
        err = snd_ctl_add(dev->card, snd_ctl_new1(&control, dev));
        if (err < 0)
            return err;
    }

    /* ALC 控件（仅录音通道）*/
    for (i = PLAYBACK_CHANNELS; i < MAX_ES8311_CHANNELS; i++)
    {
        char name[48];
        snprintf(name, sizeof(name), "Ch%d ALC Enable", i);
        memset(&control, 0, sizeof(control));
        control.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
        control.name = name;
        control.access = SNDRV_CTL_ELEM_ACCESS_READWRITE;
        control.info = sw831_switch_info;
        control.get = sw831_alc_enable_get;
        control.put = sw831_alc_enable_put;
        control.private_value = i;
        err = snd_ctl_add(dev->card, snd_ctl_new1(&control, dev));
        if (err < 0)
            return err;

        snprintf(name, sizeof(name), "Ch%d ALC Window Size", i);
        memset(&control, 0, sizeof(control));
        control.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
        control.name = name;
        control.access = SNDRV_CTL_ELEM_ACCESS_READWRITE;
        control.info = sw831_range_info;
        control.get = sw831_alc_winsize_get;
        control.put = sw831_alc_winsize_put;
        control.private_value = 63;
        err = snd_ctl_add(dev->card, snd_ctl_new1(&control, dev));
        if (err < 0)
            return err;
    }

    /* DRC 控件（仅播放通道）*/
    for (i = 0; i < PLAYBACK_CHANNELS; i++)
    {
        char name[48];
        snprintf(name, sizeof(name), "Ch%d DRC Enable", i);
        memset(&control, 0, sizeof(control));
        control.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
        control.name = name;
        control.access = SNDRV_CTL_ELEM_ACCESS_READWRITE;
        control.info = sw831_switch_info;
        control.get = sw831_drc_enable_get;
        control.put = sw831_drc_enable_put;
        control.private_value = i;
        err = snd_ctl_add(dev->card, snd_ctl_new1(&control, dev));
        if (err < 0)
            return err;

        snprintf(name, sizeof(name), "Ch%d DRC Window Size", i);
        memset(&control, 0, sizeof(control));
        control.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
        control.name = name;
        control.access = SNDRV_CTL_ELEM_ACCESS_READWRITE;
        control.info = sw831_range_info;
        control.get = sw831_drc_winsize_get;
        control.put = sw831_drc_winsize_put;
        control.private_value = 127;
        err = snd_ctl_add(dev->card, snd_ctl_new1(&control, dev));
        if (err < 0)
            return err;
    }

    /* 可根据需要继续添加 ALC MaxLevel、MinLevel、DRC MaxLevel、MinLevel 等控件 */

    return 0;
}