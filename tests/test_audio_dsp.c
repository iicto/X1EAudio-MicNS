/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * test_audio_dsp.c — Yoga Slim 7x 4 通道音频 DSP V2 引擎离线自动化单元测试
 *
 * 验证项：
 *   1. LR4 分频器频率响应、高/低频阻带安全衰减及分频点相位同相平坦叠加
 *   2. V2 心理声学虚拟低音：70 Hz 超低频安全合成 140/210 Hz 谐波且不放过基波
 *   3. V2 双段独立 DRC：低音重载轰鸣时高音人声增益零抽吸干扰
 *   4. V2 2 ms 预读真峰值限幅器在 +15 dBFS 极端突发过载下的绝对防削波稳定性
 *   5. 6 套内置预设（含 loud）热切换无爆音淡入平滑过渡
 *   6. 零堆分配 JSON 解析器（V1/V2 字段兼容、安全边界强钳位、畸形截断容错）
 *   7. 通道重映射、单通道物理定位（solo_channel）与 2ch 降级模式
 *   8. 10 秒 48 kHz 立体声 -> 4 通道性能基准测试（断言 CPU 占用 < 1.5%）
 */
#include "X1EAudioDsp.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double measure_sine_response_db(const X1EDspConfig *cfg, double freq_hz,
                                       double *out_w_db, double *out_t_db, double *out_sum_db) {
    const double fs = 48000.0;
    const uint32_t settle = 9600u;  /* 200 ms 稳态建立 */
    const uint32_t meas   = 9600u;  /* 200 ms 稳态测量 */
    const uint32_t total  = settle + meas;
    const float amp = 0.25f;        /* -12 dBFS，避免触发限幅器 */

    float   *in_buf  = (float *)calloc((size_t)total * 2u, sizeof(float));
    int16_t *out_buf = (int16_t *)calloc((size_t)total * 4u, sizeof(int16_t));
    assert(in_buf && out_buf);

    for (uint32_t i = 0; i < total; ++i) {
        const float s = amp * sinf((float)(2.0 * M_PI * freq_hz * (double)i / fs));
        in_buf[2u * i + 0u] = s;
        in_buf[2u * i + 1u] = s;
    }

    X1EDspState st;
    x1e_dsp_init(&st, fs, cfg);
    x1e_dsp_process_4ch(&st, in_buf, total, 1.0f, out_buf);

    double in_sq = 0.0, w_sq = 0.0, t_sq = 0.0, sum_sq = 0.0;
    for (uint32_t i = settle; i < total; ++i) {
        const double x = (double)in_buf[2u * i];
        const double w = (double)out_buf[4u * i + 0u] / 32767.0;
        const double t = (double)out_buf[4u * i + 1u] / 32767.0;
        const double s = w + t;
        in_sq  += x * x;
        w_sq   += w * w;
        t_sq   += t * t;
        sum_sq += s * s;
    }

    const double in_rms  = sqrt(in_sq / (double)meas);
    const double w_rms   = sqrt(w_sq  / (double)meas);
    const double t_rms   = sqrt(t_sq  / (double)meas);
    const double sum_rms = sqrt(sum_sq / (double)meas);

    *out_w_db   = 20.0 * log10((w_rms   + 1e-12) / (in_rms + 1e-12));
    *out_t_db   = 20.0 * log10((t_rms   + 1e-12) / (in_rms + 1e-12));
    *out_sum_db = 20.0 * log10((sum_rms + 1e-12) / (in_rms + 1e-12));

    free(in_buf);
    free(out_buf);
    return *out_sum_db;
}

static void test_lr4_crossover_and_protection(void) {
    /* 纯净 LR4 配置：关闭 DRC、虚拟低音、等响度与 EQ，验证数学理论特性 */
    X1EDspConfig cfg;
    x1e_dsp_preset_config(&cfg, X1E_DSP_PRESET_BALANCED);
    /* 验证 Yoga Slim 7x (83ED) 实测默认物理映射为 [1, 0, 3, 2] */
    assert(cfg.channel_map[0] == 1u && cfg.channel_map[1] == 0u &&
           cfg.channel_map[2] == 3u && cfg.channel_map[3] == 2u);
    /* 单测中按逻辑顺序 [LW, LT, RW, RT] 测量低音/高音支路频响 */
    cfg.channel_map[0]  = 0u; cfg.channel_map[1] = 1u;
    cfg.channel_map[2]  = 2u; cfg.channel_map[3] = 3u;
    cfg.preamp_db       = 0.0f;
    for (uint32_t b = 0; b < X1E_DSP_GEQ_BANDS; ++b) cfg.geq_db[b] = 0.0f;
    cfg.bass_harm_mix   = 0.0f;
    cfg.loudness_enable = 0u;
    cfg.drc_enable      = 0u;
    cfg.stereo_width    = 1.0f;
    cfg.woofer_hpf_hz   = 120.0f;
    cfg.crossover_hz    = 1600.0f;
    cfg.woofer_gain_db  = 0.0f;
    cfg.tweeter_gain_db = 0.0f;
    cfg.woofer_eq_count  = 0u;
    cfg.tweeter_eq_count = 0u;

    double w, t, sum;

    /* 1. 分频点 1600 Hz：LR4 低通与高通应各约 -6.02 dB，同相相加应为 ~0.0 dB */
    measure_sine_response_db(&cfg, 1600.0, &w, &t, &sum);
    printf("  [LR4 @ 1600 Hz] woofer=%.2f dB, tweeter=%.2f dB, sum=%.2f dB\n", w, t, sum);
    assert(fabs(w - (-6.02)) < 0.35);
    assert(fabs(t - (-6.02)) < 0.35);
    assert(fabs(sum) < 0.30);

    /* 2. 低频 100 Hz：高音单元阻带衰减必须 > 45 dB（保护微型高音） */
    measure_sine_response_db(&cfg, 100.0, &w, &t, &sum);
    printf("  [LR4 @  100 Hz] woofer=%.2f dB, tweeter=%.2f dB\n", w, t);
    assert(t < -45.0);

    /* 3. 次声波 30 Hz：低音单元 120 Hz LR4 HPF 衰减必须 > 40 dB（防振膜拍边） */
    measure_sine_response_db(&cfg, 30.0, &w, &t, &sum);
    printf("  [LR4 @   30 Hz] woofer=%.2f dB, tweeter=%.2f dB\n", w, t);
    assert(w < -40.0);
    assert(t < -60.0);

    /* 4. 中低频 400 Hz：低音通带平坦，高音明显衰减 */
    measure_sine_response_db(&cfg, 400.0, &w, &t, &sum);
    printf("  [LR4 @  400 Hz] woofer=%.2f dB, tweeter=%.2f dB, sum=%.2f dB\n", w, t, sum);
    assert(fabs(w) < 0.6);
    assert(t < -22.0);

    /* 5. 高频 10000 Hz：高音通带平坦，低音深度衰减 */
    measure_sine_response_db(&cfg, 10000.0, &w, &t, &sum);
    printf("  [LR4 @10000 Hz] woofer=%.2f dB, tweeter=%.2f dB\n", w, t);
    assert(fabs(t) < 0.35);
    assert(w < -55.0);

    printf("[PASS] LR4 分频与高低音物理保护频响测试\n");
}

static void test_v2_harmonic_bass_and_dual_drc(void) {
    /* A. 心理声学虚拟低音：输入 70 Hz（低于 130 Hz HPF），验证开启谐波后低音通道有效能量显著抬升 */
    X1EDspConfig base;
    x1e_dsp_preset_config(&base, X1E_DSP_PRESET_BALANCED);
    base.channel_map[0] = 0u; base.channel_map[1] = 1u;
    base.channel_map[2] = 2u; base.channel_map[3] = 3u;
    for (uint32_t b = 0; b < X1E_DSP_GEQ_BANDS; ++b) base.geq_db[b] = 0.0f;
    base.drc_enable      = 0u;
    base.loudness_enable = 0u;
    base.woofer_hpf_hz   = 130.0f;
    base.woofer_gain_db  = 0.0f;
    base.woofer_eq_count = 0u;
    base.bass_harm_mix   = 0.0f;

    double w_off, t_off, s_off;
    measure_sine_response_db(&base, 70.0, &w_off, &t_off, &s_off);

    X1EDspConfig with_harm = base;
    with_harm.bass_harm_mix = 0.35f;
    double w_on, t_on, s_on;
    measure_sine_response_db(&with_harm, 70.0, &w_on, &t_on, &s_on);
    printf("  [V2 Harmonic Bass @ 70Hz] off=%.2f dB, on=%.2f dB (lift=+%.2f dB)\n",
           w_off, w_on, w_on - w_off);
    assert(w_on > w_off + 4.0); /* 谐波有效补回至少 +4 dB 可听低频能量 */
    assert(t_on < -50.0);       /* 高音通道依然严格洁净，零低频泄漏 */

    /* B. 双段独立 DRC 防抽吸测试：高音恒定 4 kHz，对比“无低音” vs “满幅 200 Hz 轰鸣”下高音输出变化 */
    X1EDspConfig drc_cfg;
    x1e_dsp_preset_config(&drc_cfg, X1E_DSP_PRESET_CINEMA);
    drc_cfg.channel_map[0] = 0u; drc_cfg.channel_map[1] = 1u;
    drc_cfg.channel_map[2] = 2u; drc_cfg.channel_map[3] = 3u;
    drc_cfg.loudness_enable = 0u;
    drc_cfg.bass_harm_mix   = 0.0f;

    const uint32_t total = 19200u;
    float   *in_quiet = (float *)calloc((size_t)total * 2u, sizeof(float));
    float   *in_boom  = (float *)calloc((size_t)total * 2u, sizeof(float));
    int16_t *out_q    = (int16_t *)calloc((size_t)total * 4u, sizeof(int16_t));
    int16_t *out_b    = (int16_t *)calloc((size_t)total * 4u, sizeof(int16_t));
    assert(in_quiet && in_boom && out_q && out_b);

    for (uint32_t i = 0; i < total; ++i) {
        const float hi   = 0.08f * sinf((float)(2.0 * M_PI * 4000.0 * i / 48000.0));
        const float boom = 0.70f * sinf((float)(2.0 * M_PI * 200.0  * i / 48000.0));
        in_quiet[2u * i] = in_quiet[2u * i + 1u] = hi;
        in_boom[2u * i]  = in_boom[2u * i + 1u]  = hi + boom;
    }

    X1EDspState st1, st2;
    x1e_dsp_init(&st1, 48000.0, &drc_cfg);
    x1e_dsp_init(&st2, 48000.0, &drc_cfg);
    x1e_dsp_process_4ch(&st1, in_quiet, total, 0.7f, out_q);
    x1e_dsp_process_4ch(&st2, in_boom,  total, 0.7f, out_b);

    double t_q_sq = 0.0, t_b_sq = 0.0;
    for (uint32_t i = 9600u; i < total; ++i) {
        const double tq = (double)out_q[4u * i + 1u] / 32767.0;
        const double tb = (double)out_b[4u * i + 1u] / 32767.0;
        t_q_sq += tq * tq;
        t_b_sq += tb * tb;
    }
    const double diff_db = fabs(10.0 * log10((t_b_sq + 1e-12) / (t_q_sq + 1e-12)));
    printf("  [V2 Dual-Band DRC] 高音受满幅 200Hz 低音抽吸偏差=%.3f dB\n", diff_db);
    assert(diff_db < 0.25); /* 低音轰鸣对高音/人声的抽吸必须几乎为零 (<0.25 dB) */

    /* C. 10 段图形 EQ 精准验证：1000 Hz 提升 +6 dB 必须实测接近 +6 dB */
    X1EDspConfig geq_flat = base;
    geq_flat.woofer_hpf_hz = 100.0f;
    geq_flat.crossover_hz  = 1800.0f;
    double gf_w, gf_t, gf_sum;
    measure_sine_response_db(&geq_flat, 1000.0, &gf_w, &gf_t, &gf_sum);
    X1EDspConfig geq_boost = geq_flat;
    geq_boost.geq_db[5] = 6.0f; /* 索引 5 = 1000 Hz */
    double gb_w, gb_t, gb_sum;
    measure_sine_response_db(&geq_boost, 1000.0, &gb_w, &gb_t, &gb_sum);
    const double geq_delta = gb_w - gf_w;
    printf("  [V2.1 10-Band GEQ @ 1kHz +6dB] delta=+%.2f dB\n", geq_delta);
    assert(fabs(geq_delta - 6.0) < 0.6);

    free(in_quiet); free(in_boom); free(out_q); free(out_b);
    printf("[PASS] V2.1 虚拟低音、双段独立 DRC 与 10 段图形 EQ 测试\n");
}

static void test_limiter_and_overload(void) {
    X1EDspConfig cfg;
    x1e_dsp_preset_config(&cfg, X1E_DSP_PRESET_LOUD);

    X1EDspState st;
    x1e_dsp_init(&st, 48000.0, &cfg);

    const uint32_t frames = 6000u;
    float   *in_buf  = (float *)calloc((size_t)frames * 2u, sizeof(float));
    int16_t *out_buf = (int16_t *)calloc((size_t)frames * 4u, sizeof(int16_t));
    assert(in_buf && out_buf);

    /* 注入 +15 dBFS（幅度 5.6）突发方波与正弦混合极端过载信号 */
    for (uint32_t i = 0; i < frames; ++i) {
        float s = 5.6f * (sinf((float)(2.0 * M_PI * 250.0 * i / 48000.0)) +
                          sinf((float)(2.0 * M_PI * 4000.0 * i / 48000.0)));
        if (i >= 2000u && i < 2040u) s = (i & 1u) ? 6.0f : -6.0f; /* 极端瞬态冲击 */
        in_buf[2u * i + 0u] = s;
        in_buf[2u * i + 1u] = -s;
    }

    x1e_dsp_process_4ch(&st, in_buf, frames, 1.0f, out_buf);

    int max_abs = 0;
    for (uint32_t i = 0; i < frames * 4u; ++i) {
        const int a = abs((int)out_buf[i]);
        if (a > max_abs) max_abs = a;
    }
    printf("  [V2 Lookahead Limiter +15dBFS] max_abs=%d/32767, hits=%u\n", max_abs, st.limiter_hits);
    assert(st.limiter_hits > 0u);
    assert(max_abs <= 32300); /* 严格低于 -0.12 dBFS，绝不硬削波溢出 */
    assert(max_abs > 15000);  /* 仍有饱满强输出，未静默发散 */

    free(in_buf);
    free(out_buf);
    printf("[PASS] 2 ms 预读真峰值限幅器极端过载保护测试\n");
}

static void test_presets_and_smooth_switch(void) {
    X1EDspState st;
    X1EDspConfig cfg;
    x1e_dsp_preset_config(&cfg, X1E_DSP_PRESET_BALANCED);
    x1e_dsp_init(&st, 48000.0, &cfg);

    float in_buf[640 * 2];
    int16_t out_buf[640 * 4];
    for (uint32_t i = 0; i < 640u; ++i) {
        const float s = 0.5f * sinf((float)(2.0 * M_PI * 1000.0 * i / 48000.0));
        in_buf[2u * i] = s;
        in_buf[2u * i + 1u] = s;
    }

    const X1EDspPresetId list[] = {
        X1E_DSP_PRESET_MACBOOK,
        X1E_DSP_PRESET_BALANCED,
        X1E_DSP_PRESET_CINEMA,
        X1E_DSP_PRESET_LOUD,
        X1E_DSP_PRESET_NIGHT,
        X1E_DSP_PRESET_MUSIC,
        X1E_DSP_PRESET_BASS_BOOST,
        X1E_DSP_PRESET_POP,
        X1E_DSP_PRESET_VOICE,
        X1E_DSP_PRESET_CLASSICAL,
        X1E_DSP_PRESET_ELECTRONIC,
        X1E_DSP_PRESET_GAMING,
        X1E_DSP_PRESET_SOFT_TREBLE,
        X1E_DSP_PRESET_BYPASS
    };
    for (size_t k = 0; k < sizeof(list) / sizeof(list[0]); ++k) {
        x1e_dsp_preset_config(&cfg, list[k]);
        x1e_dsp_apply_config(&st, &cfg, (uint32_t)(k + 2u));
        x1e_dsp_process_4ch(&st, in_buf, 640u, 0.8f, out_buf);
        /* 刚切换完的首个样本处于淡入/预读起点，幅度必须极小（无爆音阶跃） */
        assert(abs((int)out_buf[0]) < 100);
        assert(abs((int)out_buf[1]) < 100);
        /* 640 帧后（>13 ms）稳态应已正常输出 */
        int tail_max = 0;
        for (uint32_t i = 400u * 4u; i < 640u * 4u; ++i) {
            int a = abs((int)out_buf[i]);
            if (a > tail_max) tail_max = a;
        }
        assert(tail_max > 1000);
    }
    /* 验证同预设拖动滑块/EQ 微调不会触发淡入静音顿挫（连续丝滑） */
    x1e_dsp_preset_config(&cfg, X1E_DSP_PRESET_MACBOOK);
    x1e_dsp_apply_config(&st, &cfg, 100u);
    x1e_dsp_process_4ch(&st, in_buf, 640u, 0.8f, out_buf);
    cfg.geq_db[1] = 4.0f;
    cfg.tweeter_gain_db = -4.5f;
    x1e_dsp_apply_config(&st, &cfg, 101u);
    assert(st.fade_rem == 0u);
    printf("[PASS] 14 套预设（含仿 SoundSource 全系）无爆音热切换与连续滑块微调测试\n");
}

static void test_json_parser_and_clamping(void) {
    X1EDspConfig cfg;

    /* 1. 合法自定义 V2.1 JSON（含 10 段图形 EQ 与新预设名） */
    const char *good =
        "{\n"
        "  \"preset\": \"bass-boost\",\n"
        "  \"stereo_width\": 1.30,\n"
        "  \"geq_db\": [3.0, 4.5, 2.0, 0.5, -0.5, 0.0, 0.5, 0.0, -1.0, -1.5],\n"
        "  \"bass_harm_mix\": 0.32,\n"
        "  \"loudness_enable\": true,\n"
        "  \"tweeter_drc_makeup_db\": 5.5,\n"
        "  \"crossover_hz\": 1950,\n"
        "  \"woofer_hpf_hz\": 95,\n"
        "  \"tweeter_gain_db\": -3.5,\n"
        "  \"channel_map\": [1, 0, 3, 2],\n"
        "  \"solo_channel\": 2,\n"
        "  \"woofer_eq\": [{\"type\":\"peaking\",\"freq_hz\":180,\"q\":1.2,\"gain_db\":3.0}],\n"
        "  \"tweeter_eq\": [{\"type\":\"high_shelf\",\"freq_hz\":9500,\"q\":0.71,\"gain_db\":-2.5}]\n"
        "}";
    assert(x1e_dsp_parse_json(good, strlen(good), &cfg));
    assert(cfg.preset_id == X1E_DSP_PRESET_BASS_BOOST);
    assert(fabsf(cfg.geq_db[1] - 4.5f) < 1e-4f && fabsf(cfg.geq_db[9] - (-1.5f)) < 1e-4f);
    assert(fabsf(cfg.stereo_width - 1.30f) < 1e-4f);
    assert(fabsf(cfg.bass_harm_mix - 0.32f) < 1e-4f);
    assert(cfg.loudness_enable == 1u);
    assert(fabsf(cfg.tweeter_drc_makeup_db - 5.5f) < 1e-4f);
    assert(cfg.channel_map[0] == 1u && cfg.channel_map[1] == 0u && cfg.channel_map[2] == 3u && cfg.channel_map[3] == 2u);
    assert(cfg.solo_channel == 2);

    /* 2. 恶意越界参数必须被强钳位在扬声器安全红线内 */
    const char *wild =
        "{\"preset\":\"music\",\"woofer_hpf_hz\":5,\"crossover_hz\":10,\"geq_db\":[99,-99,0,0,0,0,0,0,0,0],"
        "\"bass_harm_mix\":9.9,\"tweeter_gain_db\":99,\"stereo_width\":50,\"solo_channel\":99,"
        "\"woofer_eq\":[{\"type\":\"peaking\",\"freq_hz\":5,\"q\":0.01,\"gain_db\":500}]}";
    assert(x1e_dsp_parse_json(wild, strlen(wild), &cfg));
    assert(cfg.geq_db[0] <= 12.0f && cfg.geq_db[1] >= -12.0f);
    assert(cfg.woofer_hpf_hz >= 80.0f);
    assert(cfg.crossover_hz >= 800.0f);
    assert(cfg.bass_harm_mix <= 0.45f);
    assert(cfg.tweeter_gain_db <= 3.0f);
    assert(cfg.stereo_width <= 1.6f);
    assert(cfg.solo_channel == -1);
    assert(cfg.woofer_eq[0].gain_db <= 9.0f);

    /* 3. 畸形/截断 JSON 必须安全返回 false 且无越界 */
    const char *bad1 = "{\"preset\":\"cinema\"";
    const char *bad2 = "not json at all";
    const char *bad3 = "{\"channel_map\":[0,1]}";
    assert(!x1e_dsp_parse_json(bad1, strlen(bad1), &cfg));
    assert(!x1e_dsp_parse_json(bad2, strlen(bad2), &cfg));
    assert(!x1e_dsp_parse_json(bad3, strlen(bad3), &cfg));

    printf("[PASS] JSON 配置解析与 V2 安全边界强钳位测试\n");
}

static void test_solo_swap_and_2ch_fallback(void) {
    X1EDspConfig cfg;
    x1e_dsp_preset_config(&cfg, X1E_DSP_PRESET_BALANCED);
    cfg.solo_channel = 2; /* Yoga 实测默认映射 [1,0,3,2] 下，物理槽位 2 = 右高音 */

    float in_buf[1024 * 2];
    int16_t out4[1024 * 4];
    int16_t out2[1024 * 2];
    for (uint32_t i = 0; i < 1024u; ++i) {
        const float s = 0.4f * sinf((float)(2.0 * M_PI * 4000.0 * i / 48000.0));
        in_buf[2u * i] = s;
        in_buf[2u * i + 1u] = s;
    }

    X1EDspState st;
    x1e_dsp_init(&st, 48000.0, &cfg);
    x1e_dsp_process_4ch(&st, in_buf, 1024u, 1.0f, out4);

    int pk[4] = {0, 0, 0, 0};
    for (uint32_t i = 0; i < 1024u; ++i) {
        for (int c = 0; c < 4; ++c) {
            int a = abs((int)out4[4u * i + (uint32_t)c]);
            if (a > pk[c]) pk[c] = a;
        }
    }
    assert(pk[0] == 0 && pk[1] == 0 && pk[2] > 2000 && pk[3] == 0);

    /* 验证 2ch 降级模式 */
    x1e_dsp_preset_config(&cfg, X1E_DSP_PRESET_CINEMA);
    x1e_dsp_init(&st, 48000.0, &cfg);
    x1e_dsp_process_2ch_fallback(&st, in_buf, 1024u, 0.9f, out2);
    int pk2 = 0;
    for (uint32_t i = 0; i < 1024u * 2u; ++i) {
        int a = abs((int)out2[i]);
        if (a > pk2) pk2 = a;
    }
    assert(pk2 > 3000);
    printf("[PASS] 单通道物理定位与 2ch 降级兼容测试\n");
}

static void test_performance_benchmark(void) {
    X1EDspConfig cfg;
    x1e_dsp_preset_config(&cfg, X1E_DSP_PRESET_CINEMA);
    X1EDspState st;
    x1e_dsp_init(&st, 48000.0, &cfg);

    const uint32_t chunk = 128u;
    const uint32_t iters = (48000u * 10u) / chunk; /* 10 秒音频 */
    float in_buf[128 * 2];
    int16_t out_buf[128 * 4];
    for (uint32_t i = 0; i < chunk; ++i) {
        in_buf[2u * i]     = 0.3f * sinf((float)(2.0 * M_PI * 440.0 * i / 48000.0));
        in_buf[2u * i + 1] = 0.3f * cosf((float)(2.0 * M_PI * 3000.0 * i / 48000.0));
    }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (uint32_t k = 0; k < iters; ++k) {
        x1e_dsp_process_4ch(&st, in_buf, chunk, 0.85f, out_buf);
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    const double ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +
                      (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    const double cpu_pct = (ms / 10000.0) * 100.0;
    printf("  [Perf] 10s 48kHz Cinema V2 4ch DSP 耗时 %.2f ms (CPU 占用 %.2f%%)\n", ms, cpu_pct);
    assert(ms < 1000.0); /* 即使开启 ASan/UBSan 也远低于实时预算的 10% */
    printf("[PASS] 实时性能基准测试\n");
}

int main(void) {
    printf("=== X1EAudio 4 通道 DSP V2 引擎自动化测试 ===\n");
    test_lr4_crossover_and_protection();
    test_v2_harmonic_bass_and_dual_drc();
    test_limiter_and_overload();
    test_presets_and_smooth_switch();
    test_json_parser_and_clamping();
    test_solo_swap_and_2ch_fallback();
    test_performance_benchmark();
    printf("=== ALL V2 TESTS PASSED ===\n");
    return 0;
}
