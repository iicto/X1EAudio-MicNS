/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAudioDsp.c — Yoga Slim 7x (4x WSA8845) 纯 C99 双精度 4 通道音频 DSP V2.1 引擎实现
 */
#include "X1EAudioDsp.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define X1E_SQRT1_2 0.70710678118654752440

/* SoundSource 同款 10 段 ISO 图形均衡器中心频率 */
static const double kGeqFreqHz[X1E_DSP_GEQ_BANDS] = {
    32.0, 64.0, 125.0, 250.0, 500.0, 1000.0, 2000.0, 4000.0, 8000.0, 16000.0
};

/* ---- 数学与防爆音辅助函数 ----------------------------------------------- */

static inline double clampd(double v, double lo, double hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline double db_to_lin(double db) {
    return pow(10.0, db / 20.0);
}

static inline int16_t double_to_s16(double v) {
    v *= 32767.0;
    if (v > 32767.0) return 32767;
    if (v < -32768.0) return -32768;
    return (int16_t)lrint(v);
}

/* ---- 双精度 RBJ Biquad 系数计算 ----------------------------------------- */

static void biquad_set_identity(X1EBiquad *bq) {
    bq->b0 = 1.0; bq->b1 = 0.0; bq->b2 = 0.0;
    bq->a1 = 0.0; bq->a2 = 0.0;
}

static void biquad_reset(X1EBiquad *bq) {
    bq->z1 = 0.0;
    bq->z2 = 0.0;
}

static void biquad_set_lpf(X1EBiquad *bq, double fs, double fc, double q) {
    const double w0 = 2.0 * M_PI * clampd(fc, 10.0, fs * 0.45) / fs;
    const double cw = cos(w0);
    const double sw = sin(w0);
    const double alpha = sw / (2.0 * clampd(q, 0.1, 20.0));
    const double a0 = 1.0 + alpha;
    bq->b0 = ((1.0 - cw) * 0.5) / a0;
    bq->b1 = (1.0 - cw) / a0;
    bq->b2 = ((1.0 - cw) * 0.5) / a0;
    bq->a1 = (-2.0 * cw) / a0;
    bq->a2 = (1.0 - alpha) / a0;
}

static void biquad_set_hpf(X1EBiquad *bq, double fs, double fc, double q) {
    const double w0 = 2.0 * M_PI * clampd(fc, 10.0, fs * 0.45) / fs;
    const double cw = cos(w0);
    const double sw = sin(w0);
    const double alpha = sw / (2.0 * clampd(q, 0.1, 20.0));
    const double a0 = 1.0 + alpha;
    bq->b0 = ((1.0 + cw) * 0.5) / a0;
    bq->b1 = -(1.0 + cw) / a0;
    bq->b2 = ((1.0 + cw) * 0.5) / a0;
    bq->a1 = (-2.0 * cw) / a0;
    bq->a2 = (1.0 - alpha) / a0;
}

/* 0 dB 峰值增益带通滤波器（用于提取超低音能量供虚拟低音谐波合成） */
static void biquad_set_bpf(X1EBiquad *bq, double fs, double fc, double q) {
    const double w0 = 2.0 * M_PI * clampd(fc, 15.0, fs * 0.45) / fs;
    const double cw = cos(w0);
    const double sw = sin(w0);
    const double alpha = sw / (2.0 * clampd(q, 0.2, 10.0));
    const double a0 = 1.0 + alpha;
    bq->b0 = alpha / a0;
    bq->b1 = 0.0;
    bq->b2 = -alpha / a0;
    bq->a1 = (-2.0 * cw) / a0;
    bq->a2 = (1.0 - alpha) / a0;
}

static void biquad_set_peaking_raw(X1EBiquad *bq, double fs, double fc, double q, double gain_db) {
    if (fabs(gain_db) < 0.05) {
        biquad_set_identity(bq);
        return;
    }
    const double A  = pow(10.0, clampd(gain_db, -12.0, 12.0) / 40.0);
    const double w0 = 2.0 * M_PI * clampd(fc, 20.0, fs * 0.45) / fs;
    const double cw = cos(w0);
    const double sw = sin(w0);
    const double alpha = sw / (2.0 * clampd(q, 0.25, 12.0));
    const double a0 = 1.0 + alpha / A;
    bq->b0 = (1.0 + alpha * A) / a0;
    bq->b1 = (-2.0 * cw) / a0;
    bq->b2 = (1.0 - alpha * A) / a0;
    bq->a1 = (-2.0 * cw) / a0;
    bq->a2 = (1.0 - alpha / A) / a0;
}

static void biquad_set_eq(X1EBiquad *bq, double fs, const X1EEqBand *band) {
    if (!band || band->type == X1E_EQ_OFF || fabsf(band->gain_db) < 0.05f) {
        biquad_set_identity(bq);
        return;
    }
    const double fc = clampd(band->freq_hz, 20.0, fs * 0.45);
    const double q  = clampd(band->q, 0.2, 12.0);
    const double g  = clampd(band->gain_db, -12.0, 9.0);
    const double A  = pow(10.0, g / 40.0);
    const double w0 = 2.0 * M_PI * fc / fs;
    const double cw = cos(w0);
    const double sw = sin(w0);

    if (band->type == X1E_EQ_PEAKING) {
        const double alpha = sw / (2.0 * q);
        const double a0 = 1.0 + alpha / A;
        bq->b0 = (1.0 + alpha * A) / a0;
        bq->b1 = (-2.0 * cw) / a0;
        bq->b2 = (1.0 - alpha * A) / a0;
        bq->a1 = (-2.0 * cw) / a0;
        bq->a2 = (1.0 - alpha / A) / a0;
    } else if (band->type == X1E_EQ_LOW_SHELF) {
        const double alpha = sw / (2.0 * q);
        const double s2 = 2.0 * sqrt(A) * alpha;
        const double a0 = (A + 1.0) + (A - 1.0) * cw + s2;
        bq->b0 = (A * ((A + 1.0) - (A - 1.0) * cw + s2)) / a0;
        bq->b1 = (2.0 * A * ((A - 1.0) - (A + 1.0) * cw)) / a0;
        bq->b2 = (A * ((A + 1.0) - (A - 1.0) * cw - s2)) / a0;
        bq->a1 = (-2.0 * ((A - 1.0) + (A + 1.0) * cw)) / a0;
        bq->a2 = ((A + 1.0) + (A - 1.0) * cw - s2) / a0;
    } else if (band->type == X1E_EQ_HIGH_SHELF) {
        const double alpha = sw / (2.0 * q);
        const double s2 = 2.0 * sqrt(A) * alpha;
        const double a0 = (A + 1.0) - (A - 1.0) * cw + s2;
        bq->b0 = (A * ((A + 1.0) + (A - 1.0) * cw + s2)) / a0;
        bq->b1 = (-2.0 * A * ((A - 1.0) + (A + 1.0) * cw)) / a0;
        bq->b2 = (A * ((A + 1.0) + (A - 1.0) * cw - s2)) / a0;
        bq->a1 = (2.0 * ((A - 1.0) - (A + 1.0) * cw)) / a0;
        bq->a2 = ((A + 1.0) - (A - 1.0) * cw - s2) / a0;
    } else {
        biquad_set_identity(bq);
    }
}

/* Direct Form II Transposed 单样本滤波（内置防次正规数清零） */
static inline double biquad_step(X1EBiquad *bq, double x) {
    const double y = bq->b0 * x + bq->z1;
    double z1 = bq->b1 * x - bq->a1 * y + bq->z2;
    double z2 = bq->b2 * x - bq->a2 * y;
    if (fabs(z1) < 1e-24) z1 = 0.0;
    if (fabs(z2) < 1e-24) z2 = 0.0;
    bq->z1 = z1;
    bq->z2 = z2;
    return y;
}

static inline double branch_step(X1EBranchFilter *br, double x) {
    x = biquad_step(&br->hpf[0], x);
    x = biquad_step(&br->hpf[1], x);
    if (br->use_lpf) {
        x = biquad_step(&br->lpf[0], x);
        x = biquad_step(&br->lpf[1], x);
    }
    for (uint32_t i = 0; i < br->eq_count; ++i) {
        x = biquad_step(&br->eq[i], x);
    }
    return x * br->gain_lin;
}

/* 心理声学虚拟低音单样本合成：提取 45~115 Hz -> 2/3 次温暖谐波 -> 95~260 Hz 净化 */
static inline double bass_harm_step(X1EBassHarmState *bh, double x) {
    const double sub = biquad_step(&bh->sub_bpf, x);
    const double d   = clampd(sub * 3.8, -4.0, 4.0);
    const double t   = tanh(d);
    const double raw_harm = 1.25 * (t * t) + 0.60 * (t - 0.50 * d);
    double h = biquad_step(&bh->harm_hpf, raw_harm);
    h = biquad_step(&bh->harm_lpf, h);
    return clampd(h, -0.75, 0.75);
}

static void set_geq(X1EDspConfig *cfg,
                    float b0, float b1, float b2, float b3, float b4,
                    float b5, float b6, float b7, float b8, float b9) {
    cfg->geq_db[0] = b0; cfg->geq_db[1] = b1; cfg->geq_db[2] = b2; cfg->geq_db[3] = b3; cfg->geq_db[4] = b4;
    cfg->geq_db[5] = b5; cfg->geq_db[6] = b6; cfg->geq_db[7] = b7; cfg->geq_db[8] = b8; cfg->geq_db[9] = b9;
}

/* ---- 13 套仿 SoundSource 专业预设定义（全部基于 Yoga 实听校准“厚低音 + 柔高音”物理底座） ---- */

void x1e_dsp_preset_config(X1EDspConfig *cfg, X1EDspPresetId preset) {
    if (!cfg) return;
    memset(cfg, 0, sizeof(*cfg));
    cfg->preset_id = (uint32_t)preset;
    /* 新版 unified-20261226 内核已按 SoundWire unique_id 硬件对齐 [LW, LT, RW, RT]，默认直通 [0, 1, 2, 3]
     * （如使用旧版未对齐内核，执行 `x1e-audio-dsp swap-wt on` 切回 [1, 0, 3, 2]） */
    cfg->channel_map[0] = 0u; /* 物理槽位 0 <- 左低音 */
    cfg->channel_map[1] = 1u; /* 物理槽位 1 <- 左高音 */
    cfg->channel_map[2] = 2u; /* 物理槽位 2 <- 右低音 */
    cfg->channel_map[3] = 3u; /* 物理槽位 3 <- 右高音 */
    cfg->solo_channel   = -1;

    /* V2.2 AI 降噪麦克风默认参数（默认开启 100% RNNoise、0 dB 增益、双麦平均） */
    cfg->mic_ns_enable   = 1u;
    cfg->mic_ns_strength = 1.0f;
    cfg->mic_gain_db     = 0.0f;
    cfg->mic_vad_gate    = 0u;
    cfg->mic_mute        = 0u;
    cfg->mic_mix_mode    = 0u;

    /* 统一物理声学底座：压柔高音(-3.5 dB / 分频点 1900 Hz) + 厚实低音(95 Hz / +4.0 dB) */
    cfg->preamp_db             = 0.5f;
    cfg->stereo_width          = 1.22f;
    cfg->bass_harm_mix         = 0.34f;
    cfg->loudness_enable       = 1u;
    cfg->drc_enable            = 1u;
    cfg->drc_thresh_db         = -22.0f;
    cfg->drc_ratio             = 2.3f;
    cfg->drc_knee_db           = 6.0f;
    cfg->drc_makeup_db         = 9.5f;
    cfg->tweeter_drc_makeup_db = 5.0f; /* 双段 DRC 下高音补偿比低音低 4.5 dB，消除刺耳 */
    cfg->woofer_hpf_hz         = 96.0f;
    cfg->crossover_hz          = 1900.0f;
    cfg->woofer_gain_db        = 4.0f;
    cfg->tweeter_gain_db       = -3.5f;
    cfg->woofer_eq_count       = 2u;
    cfg->woofer_eq[0]          = (X1EEqBand){ X1E_EQ_PEAKING, 150.0f, 1.0f,  2.8f };
    cfg->woofer_eq[1]          = (X1EEqBand){ X1E_EQ_PEAKING, 460.0f, 1.4f, -1.6f };
    cfg->tweeter_eq_count      = 2u;
    cfg->tweeter_eq[0]         = (X1EEqBand){ X1E_EQ_PEAKING,    2800.0f, 1.1f,  0.6f };
    cfg->tweeter_eq[1]         = (X1EEqBand){ X1E_EQ_HIGH_SHELF, 9000.0f, 0.71f, -2.5f };

    switch (preset) {
    case X1E_DSP_PRESET_MACBOOK:
        /* MacBook Pro 暖厚参考（推荐默认）：饱满厚实低频 + 温润丝滑高音 + 自然宽广声场 */
        cfg->stereo_width          = 1.24f;
        cfg->bass_harm_mix         = 0.36f;
        cfg->drc_thresh_db         = -22.0f;
        cfg->drc_ratio             = 2.3f;
        cfg->drc_makeup_db         = 9.5f;
        cfg->tweeter_drc_makeup_db = 5.2f;
        cfg->woofer_hpf_hz         = 95.0f;
        cfg->crossover_hz          = 1900.0f;
        cfg->woofer_gain_db        = 4.2f;
        cfg->tweeter_gain_db       = -3.5f;
        set_geq(cfg, 2.0f, 2.5f, 1.8f, 0.4f, -0.6f, 0.2f, 0.6f, 0.2f, -0.8f, -1.2f);
        break;

    case X1E_DSP_PRESET_CINEMA:
        /* 杜比全景影院（校准版）：彻底压柔高音、大幅加厚影院低潜 + 宽阔环绕声场 + 清晰对白 */
        cfg->preamp_db             = 0.8f;
        cfg->stereo_width          = 1.38f;
        cfg->bass_harm_mix         = 0.40f;
        cfg->drc_thresh_db         = -24.0f;
        cfg->drc_ratio             = 2.6f;
        cfg->drc_makeup_db         = 10.5f;
        cfg->tweeter_drc_makeup_db = 5.5f;
        cfg->woofer_hpf_hz         = 94.0f;
        cfg->crossover_hz          = 1950.0f;
        cfg->woofer_gain_db        = 4.5f;
        cfg->tweeter_gain_db       = -3.5f;
        set_geq(cfg, 2.5f, 3.0f, 2.0f, 0.5f, -0.8f, 0.6f, 1.2f, 0.4f, -0.8f, -1.5f);
        break;

    case X1E_DSP_PRESET_LOUD:
        /* 仿 SoundSource Magic Boost 魔力增响：2 ms 预读限幅护航下的最大无损响度，低音不单薄、高音不刺耳 */
        cfg->preamp_db             = 1.8f;
        cfg->stereo_width          = 1.28f;
        cfg->bass_harm_mix         = 0.38f;
        cfg->drc_thresh_db         = -27.0f;
        cfg->drc_ratio             = 3.2f;
        cfg->drc_makeup_db         = 12.5f;
        cfg->tweeter_drc_makeup_db = 7.5f;
        cfg->woofer_hpf_hz         = 108.0f; /* 满响度下略收紧超低频防振膜拍边 */
        cfg->crossover_hz          = 1900.0f;
        cfg->woofer_gain_db        = 4.8f;
        cfg->tweeter_gain_db       = -2.8f;
        set_geq(cfg, 1.5f, 2.5f, 2.0f, 0.8f, -0.5f, 0.8f, 1.2f, 0.5f, -0.8f, -1.5f);
        break;

    case X1E_DSP_PRESET_NIGHT:
        /* 深夜低噪影院：温柔压平爆炸枪声大动态、提亮轻声对白、强化小音量等响度 */
        cfg->preamp_db             = 0.5f;
        cfg->stereo_width          = 1.15f;
        cfg->bass_harm_mix         = 0.28f;
        cfg->drc_thresh_db         = -28.0f;
        cfg->drc_ratio             = 3.6f;
        cfg->drc_makeup_db         = 10.5f;
        cfg->tweeter_drc_makeup_db = 6.5f;
        cfg->woofer_hpf_hz         = 112.0f;
        cfg->crossover_hz          = 1850.0f;
        cfg->woofer_gain_db        = 2.8f;
        cfg->tweeter_gain_db       = -3.8f;
        set_geq(cfg, -2.0f, 0.5f, 1.0f, 0.5f, 0.0f, 1.2f, 1.8f, 0.2f, -1.5f, -2.5f);
        break;

    case X1E_DSP_PRESET_MUSIC:
        /* Hi-Fi 原声音乐：轻度压缩保留原始动态起伏 + 温润低音 + 细腻顺滑高频 */
        cfg->preamp_db             = 0.0f;
        cfg->stereo_width          = 1.12f;
        cfg->bass_harm_mix         = 0.20f;
        cfg->drc_thresh_db         = -18.0f;
        cfg->drc_ratio             = 1.6f;
        cfg->drc_makeup_db         = 5.8f;
        cfg->tweeter_drc_makeup_db = 2.0f;
        cfg->woofer_hpf_hz         = 95.0f;
        cfg->crossover_hz          = 1850.0f;
        cfg->woofer_gain_db        = 3.2f;
        cfg->tweeter_gain_db       = -3.8f;
        set_geq(cfg, 1.0f, 1.5f, 1.0f, 0.2f, -0.4f, 0.0f, 0.4f, 0.5f, 0.0f, -0.6f);
        break;

    case X1E_DSP_PRESET_BASS_BOOST:
        /* 重低音增强（Bass Booster）：澎湃低频冲击 + 温暖谐波下潜 + 柔和丝滑高音 */
        cfg->preamp_db             = 0.8f;
        cfg->stereo_width          = 1.25f;
        cfg->bass_harm_mix         = 0.43f;
        cfg->drc_thresh_db         = -23.0f;
        cfg->drc_ratio             = 2.4f;
        cfg->drc_makeup_db         = 11.2f;
        cfg->tweeter_drc_makeup_db = 4.5f;
        cfg->woofer_hpf_hz         = 90.0f;
        cfg->crossover_hz          = 2000.0f;
        cfg->woofer_gain_db        = 5.2f;
        cfg->tweeter_gain_db       = -4.2f;
        set_geq(cfg, 4.0f, 4.8f, 3.2f, 1.2f, -0.8f, 0.0f, 0.4f, 0.0f, -0.8f, -1.2f);
        break;

    case X1E_DSP_PRESET_POP:
        /* 现代流行 Pop：弹性鼓点 + 抓耳甜美人声 + 轻盈空气感 */
        cfg->stereo_width          = 1.26f;
        cfg->bass_harm_mix         = 0.32f;
        cfg->drc_thresh_db         = -21.0f;
        cfg->drc_ratio             = 2.2f;
        cfg->drc_makeup_db         = 9.2f;
        cfg->tweeter_drc_makeup_db = 5.2f;
        cfg->woofer_hpf_hz         = 96.0f;
        cfg->crossover_hz          = 1900.0f;
        cfg->woofer_gain_db        = 4.0f;
        cfg->tweeter_gain_db       = -3.2f;
        set_geq(cfg, 1.5f, 2.8f, 2.0f, 0.5f, -0.8f, 1.2f, 1.8f, 1.0f, 0.2f, -0.5f);
        break;

    case X1E_DSP_PRESET_VOICE:
        /* 清澈人声 / 播客会议：突出 1k~3k Hz 人声磁性质感，收紧低频浑浊，久听不累 */
        cfg->preamp_db             = 0.8f;
        cfg->stereo_width          = 1.00f;
        cfg->bass_harm_mix         = 0.0f;
        cfg->loudness_enable       = 0u;
        cfg->drc_thresh_db         = -23.0f;
        cfg->drc_ratio             = 2.6f;
        cfg->drc_makeup_db         = 8.0f;
        cfg->tweeter_drc_makeup_db = 6.2f;
        cfg->woofer_hpf_hz         = 135.0f;
        cfg->crossover_hz          = 1800.0f;
        cfg->woofer_gain_db        = 1.2f;
        cfg->tweeter_gain_db       = -2.2f;
        set_geq(cfg, -3.5f, -2.5f, -1.5f, -1.0f, 0.5f, 2.2f, 2.8f, 1.2f, -1.2f, -2.5f);
        break;

    case X1E_DSP_PRESET_CLASSICAL:
        /* 古典交响 / 爵士：极低压缩保留大动态、自然厅堂宽声场、温润弦乐木质共鸣 */
        cfg->preamp_db             = 0.0f;
        cfg->stereo_width          = 1.28f;
        cfg->bass_harm_mix         = 0.16f;
        cfg->drc_thresh_db         = -15.0f;
        cfg->drc_ratio             = 1.35f;
        cfg->drc_makeup_db         = 4.5f;
        cfg->tweeter_drc_makeup_db = 1.5f;
        cfg->woofer_hpf_hz         = 92.0f;
        cfg->crossover_hz          = 1850.0f;
        cfg->woofer_gain_db        = 3.4f;
        cfg->tweeter_gain_db       = -3.6f;
        set_geq(cfg, 1.2f, 1.8f, 1.2f, 0.6f, 0.2f, 0.0f, 0.2f, 0.8f, 0.6f, -0.4f);
        break;

    case X1E_DSP_PRESET_ELECTRONIC:
        /* 电音舞曲 EDM / R&B：强劲底鼓冲击 + 宽阔合成器立体声场 */
        cfg->preamp_db             = 0.8f;
        cfg->stereo_width          = 1.40f;
        cfg->bass_harm_mix         = 0.42f;
        cfg->drc_thresh_db         = -23.0f;
        cfg->drc_ratio             = 2.5f;
        cfg->drc_makeup_db         = 10.8f;
        cfg->tweeter_drc_makeup_db = 5.4f;
        cfg->woofer_hpf_hz         = 92.0f;
        cfg->crossover_hz          = 1950.0f;
        cfg->woofer_gain_db        = 4.8f;
        cfg->tweeter_gain_db       = -3.4f;
        set_geq(cfg, 3.5f, 4.2f, 2.5f, 0.2f, -1.2f, 0.4f, 1.2f, 1.4f, 0.5f, -0.4f);
        break;

    case X1E_DSP_PRESET_GAMING:
        /* 游戏听声辨位：宽声场突出脚步声与换弹细节 + 紧致干脆的爆炸低频 */
        cfg->preamp_db             = 0.8f;
        cfg->stereo_width          = 1.42f;
        cfg->bass_harm_mix         = 0.30f;
        cfg->drc_thresh_db         = -24.0f;
        cfg->drc_ratio             = 2.6f;
        cfg->drc_makeup_db         = 9.8f;
        cfg->tweeter_drc_makeup_db = 6.2f;
        cfg->woofer_hpf_hz         = 100.0f;
        cfg->crossover_hz          = 1850.0f;
        cfg->woofer_gain_db        = 3.8f;
        cfg->tweeter_gain_db       = -2.6f;
        set_geq(cfg, 1.5f, 2.2f, 1.0f, -0.5f, -0.8f, 0.8f, 2.2f, 2.5f, 0.8f, -1.0f);
        break;

    case X1E_DSP_PRESET_SOFT_TREBLE:
        /* 护耳柔高音：专为高频敏感听众调校，深度柔化齿音毛刺，久听不累 */
        cfg->stereo_width          = 1.18f;
        cfg->bass_harm_mix         = 0.34f;
        cfg->drc_thresh_db         = -22.0f;
        cfg->drc_ratio             = 2.2f;
        cfg->drc_makeup_db         = 9.5f;
        cfg->tweeter_drc_makeup_db = 3.5f;
        cfg->woofer_hpf_hz         = 95.0f;
        cfg->crossover_hz          = 2050.0f;
        cfg->woofer_gain_db        = 4.4f;
        cfg->tweeter_gain_db       = -5.2f;
        set_geq(cfg, 2.0f, 2.5f, 1.8f, 0.8f, 0.0f, 0.2f, -0.4f, -1.8f, -3.2f, -4.5f);
        break;

    case X1E_DSP_PRESET_BYPASS:
        /* 原始直通对照：不做分频/EQ/DRC/虚拟低音/预读延迟，便于 1 秒 A/B 盲听对比 */
        cfg->bypass                = 1u;
        cfg->preamp_db             = 0.0f;
        cfg->stereo_width          = 1.0f;
        cfg->bass_harm_mix         = 0.0f;
        cfg->loudness_enable       = 0u;
        cfg->drc_enable            = 0u;
        cfg->drc_thresh_db         = -18.0f;
        cfg->drc_ratio             = 1.0f;
        cfg->drc_knee_db           = 6.0f;
        cfg->drc_makeup_db         = 0.0f;
        cfg->tweeter_drc_makeup_db = 0.0f;
        cfg->woofer_hpf_hz         = 120.0f;
        cfg->crossover_hz          = 1600.0f;
        cfg->woofer_gain_db        = 0.0f;
        cfg->tweeter_gain_db       = 0.0f;
        cfg->woofer_eq_count       = 0u;
        cfg->tweeter_eq_count      = 0u;
        break;

    case X1E_DSP_PRESET_BALANCED:
    default:
        /* 日常均衡（兼容旧默认名）：同样已校准压柔高音与饱满低音 */
        cfg->preset_id             = X1E_DSP_PRESET_BALANCED;
        cfg->stereo_width          = 1.20f;
        cfg->bass_harm_mix         = 0.30f;
        cfg->drc_thresh_db         = -21.0f;
        cfg->drc_ratio             = 2.1f;
        cfg->drc_makeup_db         = 8.5f;
        cfg->tweeter_drc_makeup_db = 4.2f;
        cfg->woofer_hpf_hz         = 98.0f;
        cfg->crossover_hz          = 1900.0f;
        cfg->woofer_gain_db        = 3.8f;
        cfg->tweeter_gain_db       = -3.5f;
        set_geq(cfg, 1.5f, 2.0f, 1.4f, 0.2f, -0.5f, 0.2f, 0.5f, 0.0f, -0.8f, -1.2f);
        break;
    }
}

void x1e_dsp_sanitize_config(X1EDspConfig *cfg) {
    if (!cfg) return;
    if (cfg->preset_id > X1E_DSP_PRESET_SOFT_TREBLE) cfg->preset_id = X1E_DSP_PRESET_MACBOOK;
    cfg->bypass                = cfg->bypass ? 1u : 0u;
    cfg->preamp_db             = clampf(cfg->preamp_db, -18.0f, 9.0f);
    cfg->stereo_width          = clampf(cfg->stereo_width, 0.0f, 1.6f);
    for (uint32_t i = 0; i < X1E_DSP_GEQ_BANDS; ++i) {
        cfg->geq_db[i]         = clampf(cfg->geq_db[i], -12.0f, 12.0f);
    }
    cfg->bass_harm_mix         = clampf(cfg->bass_harm_mix, 0.0f, 0.45f);
    cfg->loudness_enable       = cfg->loudness_enable ? 1u : 0u;
    cfg->drc_enable            = cfg->drc_enable ? 1u : 0u;
    cfg->drc_thresh_db         = clampf(cfg->drc_thresh_db, -36.0f, -3.0f);
    cfg->drc_ratio             = clampf(cfg->drc_ratio, 1.0f, 8.0f);
    cfg->drc_knee_db           = clampf(cfg->drc_knee_db, 0.5f, 12.0f);
    cfg->drc_makeup_db         = clampf(cfg->drc_makeup_db, -6.0f, 14.0f);
    cfg->tweeter_drc_makeup_db = clampf(cfg->tweeter_drc_makeup_db, -6.0f, 14.0f);
    /* 硬性扬声器保护边界：低音次声波高通 >= 80 Hz，高音分频点 >= 800 Hz */
    cfg->woofer_hpf_hz         = clampf(cfg->woofer_hpf_hz, 80.0f, 300.0f);
    cfg->crossover_hz          = clampf(cfg->crossover_hz, 800.0f, 4000.0f);
    cfg->woofer_gain_db        = clampf(cfg->woofer_gain_db, -18.0f, 6.0f);
    cfg->tweeter_gain_db       = clampf(cfg->tweeter_gain_db, -18.0f, 3.0f);

    if (cfg->woofer_eq_count > X1E_DSP_MAX_EQ_BANDS) cfg->woofer_eq_count = X1E_DSP_MAX_EQ_BANDS;
    if (cfg->tweeter_eq_count > X1E_DSP_MAX_EQ_BANDS) cfg->tweeter_eq_count = X1E_DSP_MAX_EQ_BANDS;
    for (uint32_t i = 0; i < cfg->woofer_eq_count; ++i) {
        cfg->woofer_eq[i].freq_hz = clampf(cfg->woofer_eq[i].freq_hz, 60.0f, 16000.0f);
        cfg->woofer_eq[i].q       = clampf(cfg->woofer_eq[i].q, 0.25f, 10.0f);
        cfg->woofer_eq[i].gain_db = clampf(cfg->woofer_eq[i].gain_db, -12.0f, 9.0f);
    }
    for (uint32_t i = 0; i < cfg->tweeter_eq_count; ++i) {
        cfg->tweeter_eq[i].freq_hz = clampf(cfg->tweeter_eq[i].freq_hz, 500.0f, 18000.0f);
        cfg->tweeter_eq[i].q       = clampf(cfg->tweeter_eq[i].q, 0.25f, 10.0f);
        cfg->tweeter_eq[i].gain_db = clampf(cfg->tweeter_eq[i].gain_db, -12.0f, 9.0f);
    }

    for (uint32_t i = 0; i < 4u; ++i) {
        if (cfg->channel_map[i] > 3u) cfg->channel_map[i] = (uint8_t)i;
    }
    if (cfg->solo_channel < -1 || cfg->solo_channel > 3) cfg->solo_channel = -1;

    /* V2.2 麦克风热调参数安全边界强钳位 */
    cfg->mic_ns_enable   = cfg->mic_ns_enable ? 1u : 0u;
    cfg->mic_ns_strength = clampf(cfg->mic_ns_strength, 0.0f, 1.0f);
    cfg->mic_gain_db     = clampf(cfg->mic_gain_db, -6.0f, 18.0f);
    cfg->mic_vad_gate    = cfg->mic_vad_gate ? 1u : 0u;
    cfg->mic_mute        = cfg->mic_mute ? 1u : 0u;
    if (cfg->mic_mix_mode > 3u) cfg->mic_mix_mode = 0u;
}

/* ---- 极简零堆分配 JSON 配置解析器 --------------------------------------- */

typedef struct {
    const char *p;
    const char *end;
} JsonCur;

static void j_skip_ws(JsonCur *c) {
    while (c->p < c->end && (*c->p == ' ' || *c->p == '\t' || *c->p == '\r' || *c->p == '\n'))
        c->p++;
}

static bool j_consume(JsonCur *c, char ch) {
    j_skip_ws(c);
    if (c->p < c->end && *c->p == ch) {
        c->p++;
        return true;
    }
    return false;
}

static bool j_read_string(JsonCur *c, char *buf, size_t cap) {
    j_skip_ws(c);
    if (c->p >= c->end || *c->p != '"') return false;
    c->p++;
    size_t n = 0;
    while (c->p < c->end) {
        char ch = *c->p++;
        if (ch == '"') {
            if (cap > 0) buf[n < cap ? n : cap - 1] = '\0';
            return true;
        }
        if (ch == '\\' && c->p < c->end) {
            ch = *c->p++;
        }
        if (n + 1 < cap) buf[n++] = ch;
    }
    return false;
}

static bool j_read_number(JsonCur *c, double *out) {
    j_skip_ws(c);
    if (c->p >= c->end) return false;
    char tmp[64];
    size_t n = 0;
    const char *s = c->p;
    if (s < c->end && (*s == '-' || *s == '+')) {
        if (n + 1 < sizeof(tmp)) tmp[n++] = *s;
        s++;
    }
    bool saw_digit = false;
    while (s < c->end && (isdigit((unsigned char)*s) || *s == '.' || *s == 'e' || *s == 'E' || *s == '-' || *s == '+')) {
        if (isdigit((unsigned char)*s)) saw_digit = true;
        if (n + 1 < sizeof(tmp)) tmp[n++] = *s;
        s++;
    }
    if (!saw_digit) return false;
    tmp[n] = '\0';
    char *ep = NULL;
    double v = strtod(tmp, &ep);
    if (!ep || ep == tmp) return false;
    c->p = c->p + (size_t)(ep - tmp);
    *out = v;
    return true;
}

static bool j_read_bool_or_int(JsonCur *c, int *out) {
    j_skip_ws(c);
    if (c->p + 4 <= c->end && memcmp(c->p, "true", 4) == 0) {
        c->p += 4; *out = 1; return true;
    }
    if (c->p + 5 <= c->end && memcmp(c->p, "false", 5) == 0) {
        c->p += 5; *out = 0; return true;
    }
    double v = 0.0;
    if (j_read_number(c, &v)) {
        *out = (int)lrint(v);
        return true;
    }
    return false;
}

static bool j_skip_value(JsonCur *c, int depth) {
    if (depth > 8) return false;
    j_skip_ws(c);
    if (c->p >= c->end) return false;
    char ch = *c->p;
    if (ch == '"') {
        char dummy[4];
        return j_read_string(c, dummy, sizeof(dummy));
    }
    if (ch == '{') {
        c->p++;
        if (j_consume(c, '}')) return true;
        for (;;) {
            char key[8];
            if (!j_read_string(c, key, sizeof(key))) return false;
            if (!j_consume(c, ':')) return false;
            if (!j_skip_value(c, depth + 1)) return false;
            if (j_consume(c, '}')) return true;
            if (!j_consume(c, ',')) return false;
        }
    }
    if (ch == '[') {
        c->p++;
        if (j_consume(c, ']')) return true;
        for (;;) {
            if (!j_skip_value(c, depth + 1)) return false;
            if (j_consume(c, ']')) return true;
            if (!j_consume(c, ',')) return false;
        }
    }
    if (c->p + 4 <= c->end && (memcmp(c->p, "true", 4) == 0 || memcmp(c->p, "null", 4) == 0)) {
        c->p += 4; return true;
    }
    if (c->p + 5 <= c->end && memcmp(c->p, "false", 5) == 0) {
        c->p += 5; return true;
    }
    double num = 0.0;
    return j_read_number(c, &num);
}

static bool parse_eq_array(JsonCur *c, X1EEqBand *bands, uint32_t *out_count) {
    if (!j_consume(c, '[')) return false;
    uint32_t cnt = 0;
    if (j_consume(c, ']')) {
        *out_count = 0;
        return true;
    }
    for (;;) {
        if (!j_consume(c, '{')) return false;
        X1EEqBand b = { X1E_EQ_PEAKING, 1000.0f, 1.0f, 0.0f };
        if (!j_consume(c, '}')) {
            for (;;) {
                char key[32];
                if (!j_read_string(c, key, sizeof(key))) return false;
                if (!j_consume(c, ':')) return false;
                if (strcmp(key, "type") == 0) {
                    char tstr[32];
                    if (!j_read_string(c, tstr, sizeof(tstr))) return false;
                    if (strcmp(tstr, "peaking") == 0) b.type = X1E_EQ_PEAKING;
                    else if (strcmp(tstr, "low_shelf") == 0) b.type = X1E_EQ_LOW_SHELF;
                    else if (strcmp(tstr, "high_shelf") == 0) b.type = X1E_EQ_HIGH_SHELF;
                    else b.type = X1E_EQ_OFF;
                } else if (strcmp(key, "freq_hz") == 0) {
                    double v = 1000.0;
                    if (!j_read_number(c, &v)) return false;
                    b.freq_hz = (float)v;
                } else if (strcmp(key, "q") == 0) {
                    double v = 1.0;
                    if (!j_read_number(c, &v)) return false;
                    b.q = (float)v;
                } else if (strcmp(key, "gain_db") == 0) {
                    double v = 0.0;
                    if (!j_read_number(c, &v)) return false;
                    b.gain_db = (float)v;
                } else {
                    if (!j_skip_value(c, 1)) return false;
                }
                if (j_consume(c, '}')) break;
                if (!j_consume(c, ',')) return false;
            }
        }
        if (cnt < X1E_DSP_MAX_EQ_BANDS) bands[cnt++] = b;
        if (j_consume(c, ']')) break;
        if (!j_consume(c, ',')) return false;
    }
    *out_count = cnt;
    return true;
}

static bool preset_from_name(const char *name, X1EDspPresetId *out_id) {
    if (strcmp(name, "macbook")     == 0) { *out_id = X1E_DSP_PRESET_MACBOOK;     return true; }
    if (strcmp(name, "balanced")    == 0) { *out_id = X1E_DSP_PRESET_BALANCED;    return true; }
    if (strcmp(name, "cinema")      == 0) { *out_id = X1E_DSP_PRESET_CINEMA;      return true; }
    if (strcmp(name, "magic-boost") == 0 ||
        strcmp(name, "loud")        == 0) { *out_id = X1E_DSP_PRESET_LOUD;        return true; }
    if (strcmp(name, "night")       == 0) { *out_id = X1E_DSP_PRESET_NIGHT;       return true; }
    if (strcmp(name, "music")       == 0) { *out_id = X1E_DSP_PRESET_MUSIC;       return true; }
    if (strcmp(name, "bass-boost")  == 0) { *out_id = X1E_DSP_PRESET_BASS_BOOST;  return true; }
    if (strcmp(name, "pop")         == 0) { *out_id = X1E_DSP_PRESET_POP;         return true; }
    if (strcmp(name, "vocal")       == 0 ||
        strcmp(name, "voice")       == 0) { *out_id = X1E_DSP_PRESET_VOICE;       return true; }
    if (strcmp(name, "classical")   == 0) { *out_id = X1E_DSP_PRESET_CLASSICAL;   return true; }
    if (strcmp(name, "electronic")  == 0) { *out_id = X1E_DSP_PRESET_ELECTRONIC;  return true; }
    if (strcmp(name, "gaming")      == 0) { *out_id = X1E_DSP_PRESET_GAMING;      return true; }
    if (strcmp(name, "soft-treble") == 0) { *out_id = X1E_DSP_PRESET_SOFT_TREBLE; return true; }
    if (strcmp(name, "bypass")      == 0) { *out_id = X1E_DSP_PRESET_BYPASS;      return true; }
    return false;
}

/* 两遍扫描：第一遍优先读取 preset 基线，第二遍叠加覆盖细粒度字段 */
bool x1e_dsp_parse_json(const char *json, size_t len, X1EDspConfig *out_cfg) {
    if (!json || !len || !out_cfg) return false;
    X1EDspConfig cfg;
    x1e_dsp_preset_config(&cfg, X1E_DSP_PRESET_MACBOOK);

    /* 第一遍：寻找顶层 "preset" 以初始化对应基线预设 */
    JsonCur c1 = { json, json + len };
    if (!j_consume(&c1, '{')) return false;
    if (!j_consume(&c1, '}')) {
        for (;;) {
            char key[48];
            if (!j_read_string(&c1, key, sizeof(key))) return false;
            if (!j_consume(&c1, ':')) return false;
            if (strcmp(key, "preset") == 0) {
                char pname[32];
                if (!j_read_string(&c1, pname, sizeof(pname))) return false;
                X1EDspPresetId pid = X1E_DSP_PRESET_MACBOOK;
                if (preset_from_name(pname, &pid)) {
                    x1e_dsp_preset_config(&cfg, pid);
                }
            } else {
                if (!j_skip_value(&c1, 0)) return false;
            }
            if (j_consume(&c1, '}')) break;
            if (!j_consume(&c1, ',')) return false;
        }
    }

    bool saw_drc_makeup = false;
    bool saw_tweeter_drc_makeup = false;

    /* 第二遍：按顺序叠加覆盖所有自定义参数 */
    JsonCur c2 = { json, json + len };
    if (!j_consume(&c2, '{')) return false;
    if (!j_consume(&c2, '}')) {
        for (;;) {
            char key[48];
            if (!j_read_string(&c2, key, sizeof(key))) return false;
            if (!j_consume(&c2, ':')) return false;

            if (strcmp(key, "preset") == 0) {
                char dummy[32];
                if (!j_read_string(&c2, dummy, sizeof(dummy))) return false;
            } else if (strcmp(key, "bypass") == 0) {
                int v = 0; if (!j_read_bool_or_int(&c2, &v)) return false;
                cfg.bypass = v ? 1u : 0u;
            } else if (strcmp(key, "preamp_db") == 0) {
                double v = 0; if (!j_read_number(&c2, &v)) return false;
                cfg.preamp_db = (float)v;
            } else if (strcmp(key, "stereo_width") == 0) {
                double v = 1.0; if (!j_read_number(&c2, &v)) return false;
                cfg.stereo_width = (float)v;
            } else if (strcmp(key, "geq_db") == 0) {
                if (!j_consume(&c2, '[')) return false;
                for (uint32_t i = 0; i < X1E_DSP_GEQ_BANDS; ++i) cfg.geq_db[i] = 0.0f;
                if (!j_consume(&c2, ']')) {
                    uint32_t idx = 0;
                    for (;;) {
                        double v = 0.0;
                        if (!j_read_number(&c2, &v)) return false;
                        if (idx < X1E_DSP_GEQ_BANDS) cfg.geq_db[idx] = (float)v;
                        idx++;
                        if (j_consume(&c2, ']')) break;
                        if (!j_consume(&c2, ',')) return false;
                    }
                }
            } else if (strcmp(key, "bass_harm_mix") == 0) {
                double v = 0.0; if (!j_read_number(&c2, &v)) return false;
                cfg.bass_harm_mix = (float)v;
            } else if (strcmp(key, "loudness_enable") == 0) {
                int v = 1; if (!j_read_bool_or_int(&c2, &v)) return false;
                cfg.loudness_enable = v ? 1u : 0u;
            } else if (strcmp(key, "drc_enable") == 0) {
                int v = 1; if (!j_read_bool_or_int(&c2, &v)) return false;
                cfg.drc_enable = v ? 1u : 0u;
            } else if (strcmp(key, "drc_thresh_db") == 0) {
                double v = -22.0; if (!j_read_number(&c2, &v)) return false;
                cfg.drc_thresh_db = (float)v;
            } else if (strcmp(key, "drc_ratio") == 0) {
                double v = 2.2; if (!j_read_number(&c2, &v)) return false;
                cfg.drc_ratio = (float)v;
            } else if (strcmp(key, "drc_knee_db") == 0) {
                double v = 6.0; if (!j_read_number(&c2, &v)) return false;
                cfg.drc_knee_db = (float)v;
            } else if (strcmp(key, "drc_makeup_db") == 0) {
                double v = 0.0; if (!j_read_number(&c2, &v)) return false;
                cfg.drc_makeup_db = (float)v;
                saw_drc_makeup = true;
            } else if (strcmp(key, "tweeter_drc_makeup_db") == 0) {
                double v = 0.0; if (!j_read_number(&c2, &v)) return false;
                cfg.tweeter_drc_makeup_db = (float)v;
                cfg.tweeter_drc_custom = 1u;
                saw_tweeter_drc_makeup = true;
            } else if (strcmp(key, "woofer_hpf_hz") == 0) {
                double v = 96.0; if (!j_read_number(&c2, &v)) return false;
                cfg.woofer_hpf_hz = (float)v;
            } else if (strcmp(key, "crossover_hz") == 0) {
                double v = 1900.0; if (!j_read_number(&c2, &v)) return false;
                cfg.crossover_hz = (float)v;
            } else if (strcmp(key, "woofer_gain_db") == 0) {
                double v = 4.0; if (!j_read_number(&c2, &v)) return false;
                cfg.woofer_gain_db = (float)v;
            } else if (strcmp(key, "tweeter_gain_db") == 0) {
                double v = -3.5; if (!j_read_number(&c2, &v)) return false;
                cfg.tweeter_gain_db = (float)v;
            } else if (strcmp(key, "solo_channel") == 0) {
                int v = -1; if (!j_read_bool_or_int(&c2, &v)) return false;
                cfg.solo_channel = (int8_t)v;
            } else if (strcmp(key, "channel_map") == 0) {
                if (!j_consume(&c2, '[')) return false;
                for (uint32_t i = 0; i < 4u; ++i) {
                    double v = (double)i;
                    if (!j_read_number(&c2, &v)) return false;
                    cfg.channel_map[i] = (uint8_t)clampd(v, 0.0, 3.0);
                    if (i < 3u && !j_consume(&c2, ',')) return false;
                }
                if (!j_consume(&c2, ']')) return false;
            } else if (strcmp(key, "woofer_eq") == 0) {
                if (!parse_eq_array(&c2, cfg.woofer_eq, &cfg.woofer_eq_count)) return false;
            } else if (strcmp(key, "tweeter_eq") == 0) {
                if (!parse_eq_array(&c2, cfg.tweeter_eq, &cfg.tweeter_eq_count)) return false;
            } else if (strcmp(key, "mic_ns_enable") == 0) {
                int v = 1; if (!j_read_bool_or_int(&c2, &v)) return false;
                cfg.mic_ns_enable = v ? 1u : 0u;
            } else if (strcmp(key, "mic_ns_strength") == 0) {
                double v = 1.0; if (!j_read_number(&c2, &v)) return false;
                cfg.mic_ns_strength = (float)v;
            } else if (strcmp(key, "mic_gain_db") == 0) {
                double v = 0.0; if (!j_read_number(&c2, &v)) return false;
                cfg.mic_gain_db = (float)v;
            } else if (strcmp(key, "mic_vad_gate") == 0) {
                int v = 0; if (!j_read_bool_or_int(&c2, &v)) return false;
                cfg.mic_vad_gate = v ? 1u : 0u;
            } else if (strcmp(key, "mic_mute") == 0) {
                int v = 0; if (!j_read_bool_or_int(&c2, &v)) return false;
                cfg.mic_mute = v ? 1u : 0u;
            } else if (strcmp(key, "mic_mix_mode") == 0) {
                j_skip_ws(&c2);
                if (c2.p < c2.end && *c2.p == '"') {
                    char mode_str[16];
                    if (!j_read_string(&c2, mode_str, sizeof(mode_str))) return false;
                    if (strcmp(mode_str, "ch0") == 0 || strcmp(mode_str, "left") == 0) cfg.mic_mix_mode = 1u;
                    else if (strcmp(mode_str, "ch1") == 0 || strcmp(mode_str, "right") == 0) cfg.mic_mix_mode = 2u;
                    else if (strcmp(mode_str, "diff") == 0) cfg.mic_mix_mode = 3u;
                    else cfg.mic_mix_mode = 0u;
                } else {
                    int v = 0; if (!j_read_bool_or_int(&c2, &v)) return false;
                    cfg.mic_mix_mode = (v >= 0 && v <= 3) ? (uint32_t)v : 0u;
                }
            } else {
                if (!j_skip_value(&c2, 0)) return false;
            }

            if (j_consume(&c2, '}')) break;
            if (!j_consume(&c2, ',')) return false;
        }
    }

    /* 若只手调了 drc_makeup_db 而未单设高音补偿，则按 Yoga 实听 -4.5 dB 压柔比例自动联动 */
    if (saw_drc_makeup && !saw_tweeter_drc_makeup) {
        cfg.tweeter_drc_makeup_db = cfg.drc_makeup_db - 4.5f;
    }

    x1e_dsp_sanitize_config(&cfg);
    *out_cfg = cfg;
    return true;
}

/* ---- DSP 状态初始化与系数重算 ------------------------------------------- */

static void rebuild_branch_filters(X1EBranchFilter *br, double fs,
                                   double hpf_hz, double lpf_hz, bool use_lpf,
                                   float gain_db, const X1EEqBand *eqs, uint32_t eq_count) {
    biquad_set_hpf(&br->hpf[0], fs, hpf_hz, X1E_SQRT1_2);
    biquad_set_hpf(&br->hpf[1], fs, hpf_hz, X1E_SQRT1_2);
    br->use_lpf = use_lpf;
    if (use_lpf) {
        biquad_set_lpf(&br->lpf[0], fs, lpf_hz, X1E_SQRT1_2);
        biquad_set_lpf(&br->lpf[1], fs, lpf_hz, X1E_SQRT1_2);
    } else {
        biquad_set_identity(&br->lpf[0]);
        biquad_set_identity(&br->lpf[1]);
    }
    br->eq_count = eq_count > X1E_DSP_MAX_EQ_BANDS ? X1E_DSP_MAX_EQ_BANDS : eq_count;
    for (uint32_t i = 0; i < X1E_DSP_MAX_EQ_BANDS; ++i) {
        if (i < br->eq_count) biquad_set_eq(&br->eq[i], fs, &eqs[i]);
        else biquad_set_identity(&br->eq[i]);
    }
    br->gain_lin = db_to_lin(gain_db);
}

static void reset_branch_state(X1EBranchFilter *br) {
    biquad_reset(&br->hpf[0]);
    biquad_reset(&br->hpf[1]);
    biquad_reset(&br->lpf[0]);
    biquad_reset(&br->lpf[1]);
    for (uint32_t i = 0; i < X1E_DSP_MAX_EQ_BANDS; ++i) biquad_reset(&br->eq[i]);
}

static void reset_lookahead_limiter(X1ELookaheadLimiter *lm) {
    memset(lm->ring, 0, sizeof(lm->ring));
    memset(lm->bucket_max, 0, sizeof(lm->bucket_max));
    lm->pos = 0u;
    lm->gain = 1.0;
}

void x1e_dsp_reset_state(X1EDspState *st) {
    if (!st) return;
    st->side_lp_state = 0.0;
    for (int ch = 0; ch < 2; ++ch) {
        for (uint32_t b = 0; b < X1E_DSP_GEQ_BANDS; ++b) {
            biquad_reset(&st->geq[ch][b]);
        }
        biquad_reset(&st->bass_harm[ch].sub_bpf);
        biquad_reset(&st->bass_harm[ch].harm_hpf);
        biquad_reset(&st->bass_harm[ch].harm_lpf);
        reset_branch_state(&st->woofer[ch]);
        reset_branch_state(&st->tweeter[ch]);
    }
    st->w_drc_env = 0.0;
    st->t_drc_env = 0.0;
    for (int i = 0; i < 4; ++i) {
        reset_lookahead_limiter(&st->lim[i]);
        st->ch_peak[i] = 0.0f;
    }
    /* 触发 5 ms 淡入以消除切换或断点瞬间的咔哒声 */
    st->fade_total = (uint32_t)(st->sample_rate * 0.005);
    if (st->fade_total < 16u) st->fade_total = 16u;
    st->fade_rem = st->fade_total;
}

void x1e_dsp_apply_config(X1EDspState *st, const X1EDspConfig *cfg, uint32_t gen) {
    if (!st || !cfg) return;
    X1EDspConfig clean = *cfg;
    x1e_dsp_sanitize_config(&clean);

    /* 判断是否为大切换（初次初始化、切 preset、开关 bypass、切物理映射或单通道定位）：
     * 若仅为菜单栏实时拖动滑块/10 段 EQ 微调，则保留延迟线状态实现 0 断音连续丝滑调音！ */
    const bool structural_change =
        (!st->initialized) ||
        (st->cfg.preset_id != clean.preset_id) ||
        (st->cfg.bypass != clean.bypass) ||
        (st->cfg.solo_channel != clean.solo_channel) ||
        (memcmp(st->cfg.channel_map, clean.channel_map, 4u) != 0);

    st->cfg = clean;
    st->applied_gen = gen;
    st->preamp_lin = db_to_lin(clean.preamp_db);

    uint16_t mask = 0u;
    for (uint32_t b = 0; b < X1E_DSP_GEQ_BANDS; ++b) {
        const double g = (double)clean.geq_db[b];
        if (fabs(g) >= 0.05) {
            mask |= (uint16_t)(1u << b);
            for (int ch = 0; ch < 2; ++ch) {
                biquad_set_peaking_raw(&st->geq[ch][b], st->sample_rate, kGeqFreqHz[b], 1.41421356, g);
            }
        } else {
            for (int ch = 0; ch < 2; ++ch) {
                biquad_set_identity(&st->geq[ch][b]);
                biquad_reset(&st->geq[ch][b]);
            }
        }
    }
    st->geq_active_mask = mask;

    for (int ch = 0; ch < 2; ++ch) {
        biquad_set_bpf(&st->bass_harm[ch].sub_bpf,  st->sample_rate, 72.0,  0.85);
        biquad_set_hpf(&st->bass_harm[ch].harm_hpf, st->sample_rate, 95.0,  X1E_SQRT1_2);
        biquad_set_lpf(&st->bass_harm[ch].harm_lpf, st->sample_rate, 260.0, X1E_SQRT1_2);

        rebuild_branch_filters(&st->woofer[ch], st->sample_rate,
                               clean.woofer_hpf_hz, clean.crossover_hz, true,
                               clean.woofer_gain_db, clean.woofer_eq, clean.woofer_eq_count);
        rebuild_branch_filters(&st->tweeter[ch], st->sample_rate,
                               clean.crossover_hz, 0.0, false,
                               clean.tweeter_gain_db, clean.tweeter_eq, clean.tweeter_eq_count);
    }

    st->initialized = true;
    if (structural_change) {
        x1e_dsp_reset_state(st);
    }
}

void x1e_dsp_init(X1EDspState *st, double sample_rate, const X1EDspConfig *cfg) {
    if (!st) return;
    memset(st, 0, sizeof(*st));
    st->sample_rate = (sample_rate >= 8000.0 && sample_rate <= 192000.0) ? sample_rate : 48000.0;

    st->side_lp_coeff    = exp(-2.0 * M_PI * 250.0 / st->sample_rate);
    st->vol_smooth_coeff = exp(-1.0 / (st->sample_rate * 0.030));
    st->vol_smooth       = 0.7;

    st->w_drc_atk = exp(-1.0 / (st->sample_rate * 0.010));
    st->w_drc_rel = exp(-1.0 / (st->sample_rate * 0.140));
    st->t_drc_atk = exp(-1.0 / (st->sample_rate * 0.006));
    st->t_drc_rel = exp(-1.0 / (st->sample_rate * 0.100));

    st->lim_atk_coeff = exp(-1.0 / (st->sample_rate * 0.0005));
    st->lim_rel_coeff = exp(-1.0 / (st->sample_rate * 0.055));

    X1EDspConfig def;
    if (cfg) def = *cfg;
    else x1e_dsp_preset_config(&def, X1E_DSP_PRESET_MACBOOK);
    x1e_dsp_apply_config(st, &def, 1u);
}

/* ---- 实时音频样本处理核心（零堆分配、零锁） ----------------------------- */

static inline void apply_band_drc(double *env, double atk, double rel,
                                  double thresh, double ratio, double knee, double makeup_db,
                                  double *l, double *r) {
    if (ratio <= 1.01) return;
    const double al = fabs(*l);
    const double ar = fabs(*r);
    const double peak = al > ar ? al : ar;
    const double c = (peak > *env) ? atk : rel;
    *env = c * (*env) + (1.0 - c) * peak;
    if (*env < 1e-18) *env = 0.0;

    const double env_db = 20.0 * log10(*env + 1e-12);
    const double half_k = knee * 0.5;
    double gr_db = 0.0;
    if (env_db > thresh + half_k) {
        gr_db = (env_db - thresh) * (1.0 - 1.0 / ratio);
    } else if (env_db > thresh - half_k) {
        const double t = env_db - thresh + half_k;
        gr_db = (1.0 - 1.0 / ratio) * (t * t) / (2.0 * knee);
    }
    const double g = db_to_lin(makeup_db - gr_db);
    *l *= g;
    *r *= g;
}

static inline double apply_lookahead_limiter(X1EDspState *st, uint32_t ch, double x) {
    X1ELookaheadLimiter *lm = &st->lim[ch];
    const uint32_t pos = lm->pos;
    const double delayed = lm->ring[pos];
    lm->ring[pos] = x;

    const uint32_t b = pos / X1E_DSP_LOOKAHEAD_BUCKET_N;
    const uint32_t base = b * X1E_DSP_LOOKAHEAD_BUCKET_N;
    double bmax = 0.0;
    for (uint32_t j = 0; j < X1E_DSP_LOOKAHEAD_BUCKET_N; ++j) {
        const double a = fabs(lm->ring[base + j]);
        if (a > bmax) bmax = a;
    }
    lm->bucket_max[b] = bmax;
    lm->pos = (pos + 1u) % X1E_DSP_LOOKAHEAD_SAMPLES;

    double win_peak = 0.0;
    for (uint32_t k = 0; k < X1E_DSP_LOOKAHEAD_BUCKETS; ++k) {
        if (lm->bucket_max[k] > win_peak) win_peak = lm->bucket_max[k];
    }

    const double ceiling = 0.96;
    const double target_g = (win_peak > ceiling) ? (ceiling / win_peak) : 1.0;
    const double c = (target_g < lm->gain) ? st->lim_atk_coeff : st->lim_rel_coeff;
    lm->gain = c * lm->gain + (1.0 - c) * target_g;
    if (target_g < 0.999) st->limiter_hits++;

    double y = delayed * lm->gain;

    const double soft_start = 0.955;
    const double hard_max   = 0.985;
    const double ay = fabs(y);
    if (ay > soft_start) {
        const double over = ay - soft_start;
        const double span = hard_max - soft_start;
        const double shaped = soft_start + span * tanh(over / span);
        y = (y >= 0.0) ? shaped : -shaped;
        st->limiter_hits++;
    }
    return y;
}

void x1e_dsp_process_4ch(X1EDspState *st, const float *in_stereo, uint32_t frames,
                         float gain, int16_t *out_4ch) {
    if (!st || !in_stereo || !out_4ch || !frames) return;
    double pk[4] = { 0.0, 0.0, 0.0, 0.0 };
    const double vol = (double)clampf(gain, 0.0f, 1.0f);
    const bool bypass = (st->cfg.bypass != 0u);
    const uint16_t geq_mask = st->geq_active_mask;
    const double width = (double)st->cfg.stereo_width;
    const bool do_width = (fabs(width - 1.0) > 1e-4);
    const double harm_mix = (double)st->cfg.bass_harm_mix;
    const bool do_harm = (harm_mix > 1e-4);
    const bool do_loud = (st->cfg.loudness_enable != 0u);
    const bool do_drc  = (st->cfg.drc_enable != 0u && st->cfg.drc_ratio > 1.01f);
    const int8_t solo = st->cfg.solo_channel;

    for (uint32_t i = 0; i < frames; ++i) {
        double l = (double)in_stereo[2u * i + 0u];
        double r = (double)in_stereo[2u * i + 1u];

        st->vol_smooth = st->vol_smooth_coeff * st->vol_smooth + (1.0 - st->vol_smooth_coeff) * vol;

        double fade = 1.0;
        if (st->fade_rem > 0u) {
            fade = 1.0 - ((double)st->fade_rem / (double)st->fade_total);
            st->fade_rem--;
        }

        double raw4[4];
        if (bypass) {
            const double gl = l * vol * fade;
            const double gr = r * vol * fade;
            raw4[0] = clampd(gl, -0.977, 0.977);
            raw4[1] = raw4[0];
            raw4[2] = clampd(gr, -0.977, 0.977);
            raw4[3] = raw4[2];
        } else {
            /* 1. 前级增益 + 仿 SoundSource 10 段图形 EQ（仅运行非零频段） */
            l *= st->preamp_lin;
            r *= st->preamp_lin;
            if (geq_mask != 0u) {
                for (uint32_t b = 0; b < X1E_DSP_GEQ_BANDS; ++b) {
                    if (geq_mask & (uint16_t)(1u << b)) {
                        l = biquad_step(&st->geq[0][b], l);
                        r = biquad_step(&st->geq[1][b], r);
                    }
                }
            }

            /* 2. 频带分离声场拓宽（<250 Hz 居中收敛，>250 Hz 宽声场） */
            if (do_width) {
                const double mid  = 0.5 * (l + r);
                const double side = 0.5 * (l - r);
                st->side_lp_state = st->side_lp_coeff * st->side_lp_state + (1.0 - st->side_lp_coeff) * side;
                if (fabs(st->side_lp_state) < 1e-24) st->side_lp_state = 0.0;
                const double side_lo = st->side_lp_state;
                const double side_hi = side - side_lo;
                const double side_out = 0.75 * side_lo + width * side_hi;
                l = mid + side_out;
                r = mid - side_out;
            }

            /* 3. 音量联动动态等响度系数 */
            double loud_w_lin = 1.0;
            double loud_t_lin = 1.0;
            double harm_eff   = harm_mix;
            double w_thresh_adj = 0.0;
            if (do_loud) {
                if (st->vol_smooth < 0.45) {
                    const double lf = (0.45 - st->vol_smooth) / 0.45;
                    loud_w_lin = db_to_lin(2.4 * lf);
                    loud_t_lin = db_to_lin(0.8 * lf);
                    harm_eff   = clampd(harm_mix * (1.0 + 0.30 * lf), 0.0, 0.48);
                } else if (st->vol_smooth > 0.80) {
                    const double hf = (st->vol_smooth - 0.80) / 0.20;
                    loud_w_lin   = db_to_lin(-1.0 * hf);
                    w_thresh_adj = -1.5 * hf;
                }
            }

            /* 4. 心理声学虚拟低音：提取 45~115 Hz 合成温暖 95~260 Hz 谐波，仅混入低音支路 */
            double wl_in = l;
            double wr_in = r;
            if (do_harm) {
                wl_in += harm_eff * bass_harm_step(&st->bass_harm[0], l);
                wr_in += harm_eff * bass_harm_step(&st->bass_harm[1], r);
            }

            /* 5. 严格 4 阶 LR4 分频与独立扬声器 EQ */
            double wl = branch_step(&st->woofer[0],  wl_in);
            double tl = branch_step(&st->tweeter[0], l);
            double wr = branch_step(&st->woofer[1],  wr_in);
            double tr = branch_step(&st->tweeter[1], r);

            /* 6. 高低音分频双段独立软膝 DRC（零互相抽吸） */
            if (do_drc) {
                apply_band_drc(&st->w_drc_env, st->w_drc_atk, st->w_drc_rel,
                               (double)st->cfg.drc_thresh_db + w_thresh_adj,
                               (double)st->cfg.drc_ratio, (double)st->cfg.drc_knee_db,
                               (double)st->cfg.drc_makeup_db, &wl, &wr);
                apply_band_drc(&st->t_drc_env, st->t_drc_atk, st->t_drc_rel,
                               (double)st->cfg.drc_thresh_db,
                               (double)st->cfg.drc_ratio, (double)st->cfg.drc_knee_db,
                               (double)st->cfg.tweeter_drc_makeup_db, &tl, &tr);
            }

            const double vf = vol * fade;
            raw4[0] = wl * vf * loud_w_lin;
            raw4[1] = tl * vf * loud_t_lin;
            raw4[2] = wr * vf * loud_w_lin;
            raw4[3] = tr * vf * loud_t_lin;

            /* 7. 4 通道独立 2 ms 预读真峰值零毛刺限幅 */
            for (uint32_t c = 0; c < 4u; ++c) {
                raw4[c] = apply_lookahead_limiter(st, c, raw4[c]);
            }
        }

        /* 8. 按 channel_map 映射物理槽位并支持单通道定位 */
        for (uint32_t slot = 0; slot < 4u; ++slot) {
            double sample = raw4[st->cfg.channel_map[slot] & 3u];
            if (solo >= 0 && (int)slot != (int)solo) {
                sample = 0.0;
            }
            const double a = fabs(sample);
            if (a > pk[slot]) pk[slot] = a;
            out_4ch[4u * i + slot] = double_to_s16(sample);
        }
    }

    for (uint32_t c = 0; c < 4u; ++c) {
        st->ch_peak[c] = (float)clampd(pk[c], 0.0, 1.0);
    }
}

void x1e_dsp_process_2ch_fallback(X1EDspState *st, const float *in_stereo, uint32_t frames,
                                  float gain, int16_t *out_2ch) {
    if (!st || !in_stereo || !out_2ch || !frames) return;
    double pk[2] = { 0.0, 0.0 };
    const double vol = (double)clampf(gain, 0.0f, 1.0f);
    const bool bypass = (st->cfg.bypass != 0u);
    const uint16_t geq_mask = st->geq_active_mask;
    const double width = (double)st->cfg.stereo_width;
    const bool do_width = (fabs(width - 1.0) > 1e-4);
    const bool do_drc = (st->cfg.drc_enable != 0u && st->cfg.drc_ratio > 1.01f);

    for (uint32_t i = 0; i < frames; ++i) {
        double l = (double)in_stereo[2u * i + 0u];
        double r = (double)in_stereo[2u * i + 1u];
        double fade = 1.0;
        if (st->fade_rem > 0u) {
            fade = 1.0 - ((double)st->fade_rem / (double)st->fade_total);
            st->fade_rem--;
        }
        if (bypass) {
            l = clampd(l * vol * fade, -0.977, 0.977);
            r = clampd(r * vol * fade, -0.977, 0.977);
        } else {
            l *= st->preamp_lin;
            r *= st->preamp_lin;
            if (geq_mask != 0u) {
                for (uint32_t b = 0; b < X1E_DSP_GEQ_BANDS; ++b) {
                    if (geq_mask & (uint16_t)(1u << b)) {
                        l = biquad_step(&st->geq[0][b], l);
                        r = biquad_step(&st->geq[1][b], r);
                    }
                }
            }
            if (do_width) {
                const double mid  = 0.5 * (l + r);
                const double side = 0.5 * (l - r);
                st->side_lp_state = st->side_lp_coeff * st->side_lp_state + (1.0 - st->side_lp_coeff) * side;
                const double side_out = 0.75 * st->side_lp_state + width * (side - st->side_lp_state);
                l = mid + side_out;
                r = mid - side_out;
            }
            if (do_drc) {
                apply_band_drc(&st->w_drc_env, st->w_drc_atk, st->w_drc_rel,
                               (double)st->cfg.drc_thresh_db, (double)st->cfg.drc_ratio,
                               (double)st->cfg.drc_knee_db, (double)st->cfg.drc_makeup_db, &l, &r);
            }
            l = apply_lookahead_limiter(st, 0u, l * vol * fade);
            r = apply_lookahead_limiter(st, 2u, r * vol * fade);
        }
        if (fabs(l) > pk[0]) pk[0] = fabs(l);
        if (fabs(r) > pk[1]) pk[1] = fabs(r);
        out_2ch[2u * i + 0u] = double_to_s16(l);
        out_2ch[2u * i + 1u] = double_to_s16(r);
    }
    st->ch_peak[0] = (float)clampd(pk[0], 0.0, 1.0);
    st->ch_peak[1] = st->ch_peak[0];
    st->ch_peak[2] = (float)clampd(pk[1], 0.0, 1.0);
    st->ch_peak[3] = st->ch_peak[2];
}
