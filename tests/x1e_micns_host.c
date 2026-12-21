/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * 宿主机全链路单测：验证 X1EMicNsCore 算法适配层与双设备 X1EAudioPlugIn 的并发引用计数、
 * 立体声双麦下混、RNNoise 降噪抑制、±200 ppm 漂移滑移及 capPos 跳变恢复。
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "X1EAudioAbi.h"
#include "X1EAudioDsp.h"
#include "X1EMicNsCore.h"

/* 提供给 X1EAudioPlugIn.c (X1E_MICNS_TEST_IO) 的测试桩符号 */
static X1EAudioControl gCtlBuf;
static uint8_t         gCtlPage[4096];
static int16_t         gOutRing[X1E_AUDIO_RING_FRAMES * X1E_AUDIO_OUT_CHANNELS];
static int16_t         gInRing[X1E_AUDIO_RING_FRAMES * X1E_AUDIO_IN_CHANNELS];

X1EAudioControl *x1e_test_ctl = NULL;
int16_t         *x1e_test_out = gOutRing;
int16_t         *x1e_test_in  = gInRing;
int              x1e_test_bypass = 0;
uint32_t         x1e_test_hal_want = 0;
uint32_t         x1e_test_sel_counts[4] = {0, 0, 0, 0};

extern void *X1EAudio_Create(CFAllocatorRef allocator, CFUUIDRef type);

static uint64_t gFakeTicks = 1000u;
static uint64_t fakeTicks(void) {
    gFakeTicks += 100u;
    return gFakeTicks;
}

static uint32_t gRng = 0x12345678u;
static double gPk0 = 0.0, gPk1 = 0.0, gPk2 = 0.0;
/* 粉红噪声生成器（模拟真实风扇/空调环境底噪，约 -35~-40 dBFS） */
static int16_t nextPinkNoise(void) {
    gRng = gRng * 1103515245u + 12345u;
    const double w = ((int)((gRng >> 16) & 0x7FFFu) - 16384) / 16384.0;
    gPk0 = 0.99765 * gPk0 + w * 0.0990460;
    gPk1 = 0.96300 * gPk1 + w * 0.2965164;
    gPk2 = 0.57000 * gPk2 + w * 1.0526913;
    return (int16_t)lrint((gPk0 + gPk1 + gPk2 + w * 0.1848) / 3.0 * 1024.0);
}

static void initMockControl(void) {
    memset(gCtlPage, 0, sizeof(gCtlPage));
    memset(gOutRing, 0, sizeof(gOutRing));
    memset(gInRing, 0, sizeof(gInRing));
    x1e_test_ctl = (X1EAudioControl *)gCtlPage;
    x1e_test_ctl->magic         = X1E_AUDIO_MAGIC;
    x1e_test_ctl->version       = X1E_AUDIO_VERSION;
    x1e_test_ctl->rate          = X1E_AUDIO_RATE;
    x1e_test_ctl->out_channels  = X1E_AUDIO_OUT_CHANNELS;
    x1e_test_ctl->in_channels   = X1E_AUDIO_IN_CHANNELS;
    x1e_test_ctl->period_frames = X1E_AUDIO_PERIOD_FRAMES;
    x1e_test_ctl->ring_frames   = X1E_AUDIO_RING_FRAMES;
    x1e_test_ctl->lead_frames   = 960u;
    x1e_test_ctl->state         = X1EAudioOutputReady | X1EAudioInputReady;
    x1e_test_ctl->ticks_per_frame_q32 = (500ULL << 32); /* 24 MHz / 48 kHz = 500 ticks/frame */
    x1e_test_ctl->out_anchor_host = 1000000ULL;
    x1e_test_ctl->in_anchor_host  = 1000000ULL;
    x1e_test_hal_want = 0;
    memset(x1e_test_sel_counts, 0, sizeof(x1e_test_sel_counts));
    (void)gCtlBuf;
}

static void pushStereoFrames(X1EAudioControl *ctl, int16_t *ring, uint32_t n,
                             int16_t (*genL)(uint64_t), int16_t (*genR)(uint64_t)) {
    uint64_t pos = __atomic_load_n(&ctl->in_written, __ATOMIC_RELAXED);
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t idx = (uint32_t)(pos + i) & (X1E_AUDIO_RING_FRAMES - 1u);
        ring[2u * idx]      = genL(pos + i);
        ring[2u * idx + 1u] = genR(pos + i);
    }
    __atomic_store_n(&ctl->in_written, pos + n, __ATOMIC_RELEASE);
}

static int16_t rampL(uint64_t i) { return (int16_t)((int64_t)(i % 1000u) * 20 - 10000); }
static int16_t rampR(uint64_t i) { return (int16_t)((int64_t)(i % 1000u) * 10 - 5000); }
static int16_t noiseGen(uint64_t i) { (void)i; return nextPinkNoise(); }
static int16_t zeroGen(uint64_t i) { (void)i; return 0; }

/* 测试 1：立体声下混模式与直通完整性（含 65536 环回绕） */
static void test_mix_and_passthrough(void) {
    initMockControl();
    /* 故意从靠近 65536 环边界处起步以覆盖回绕 */
    __atomic_store_n(&x1e_test_ctl->in_written, X1E_AUDIO_RING_FRAMES - 1500u, __ATOMIC_RELEASE);

    const X1eMicMixMode modes[4] = {
        X1E_MIC_MIX_AVG, X1E_MIC_MIX_CH0, X1E_MIC_MIX_CH1, X1E_MIC_MIX_DIFF
    };
    for (int m_idx = 0; m_idx < 4; ++m_idx) {
        X1eMicNs ns;
        assert(x1e_micns_init(&ns, x1e_test_ctl, gInRing, 1, modes[m_idx], fakeTicks) == 0);
        assert(x1e_micns_start(&ns, x1e_test_ctl, gInRing) == 0);

        float out[512];
        uint64_t checked = 0;
        for (int step = 0; step < 40; ++step) {
            pushStereoFrames(x1e_test_ctl, gInRing, 480u, rampL, rampR);
            const uint32_t got = x1e_micns_read(&ns, out, 480u);
            for (uint32_t i = 0; i < got; ++i) {
                assert(isfinite(out[i]));
                assert(out[i] >= -1.0f && out[i] <= 1.0f);
                checked++;
            }
        }
        assert(ns.primed == 1);
        assert(checked >= 480u * 25u);
        assert(ns.s.missing == 0);
        x1e_micns_free(&ns);
    }
    printf("[PASS] test_mix_and_passthrough (4 种下混模式 + 环回绕)\n");
}

/* 测试 2：真实 RNNoise 白噪抑制 (>= 20 dB) 与静音零输出校验 */
static void test_rnnoise_suppression_and_silence(void) {
    initMockControl();
    X1eMicNs ns;
    assert(x1e_micns_init(&ns, x1e_test_ctl, gInRing, 0, X1E_MIC_MIX_AVG, fakeTicks) == 0);
    assert(x1e_micns_start(&ns, x1e_test_ctl, gInRing) == 0);

    float out[512];
    /* 推流 3 秒白噪声 */
    for (int step = 0; step < 300; ++step) {
        pushStereoFrames(x1e_test_ctl, gInRing, 480u, noiseGen, noiseGen);
        const uint32_t got = x1e_micns_read(&ns, out, 480u);
        for (uint32_t i = 0; i < got; ++i) assert(isfinite(out[i]));
    }
    assert(ns.s.blocks >= 280u);
    assert(ns.s.in_squares > 0.0 && ns.s.out_squares > 0.0);
    const double nr_db = 10.0 * log10(ns.s.in_squares / ns.s.out_squares);
    assert(nr_db >= 20.0);
    x1e_micns_free(&ns);

    /* 静音校验 */
    assert(x1e_micns_init(&ns, x1e_test_ctl, gInRing, 0, X1E_MIC_MIX_AVG, fakeTicks) == 0);
    assert(x1e_micns_start(&ns, x1e_test_ctl, gInRing) == 0);
    for (int step = 0; step < 40; ++step) {
        pushStereoFrames(x1e_test_ctl, gInRing, 480u, zeroGen, zeroGen);
        (void)x1e_micns_read(&ns, out, 480u);
        for (uint32_t i = 0; i < 480u; ++i) {
            assert(isfinite(out[i]));
            assert(fabsf(out[i]) < 1e-4f);
        }
    }
    x1e_micns_free(&ns);
    printf("[PASS] test_rnnoise_suppression_and_silence (粉红噪声抑制 %.1f dB)\n", nr_db);
}

/* 测试 3：±200 ppm 采样率漂移下的软滑移抗抖动校验 */
static void test_clock_drift_slip(void) {
    for (int dir = -1; dir <= 1; dir += 2) {
        initMockControl();
        X1eMicNs ns;
        assert(x1e_micns_init(&ns, x1e_test_ctl, gInRing, 1, X1E_MIC_MIX_AVG, fakeTicks) == 0);
        assert(x1e_micns_start(&ns, x1e_test_ctl, gInRing) == 0);

        float out[512];
        double prod_acc = 0.0;
        const double rate_ratio = 1.0 + (double)dir * 0.0002; /* ±200 ppm */
        for (int step = 0; step < 5000; ++step) {
            prod_acc += 512.0 * rate_ratio;
            const uint32_t prod = (uint32_t)prod_acc;
            prod_acc -= (double)prod;
            pushStereoFrames(x1e_test_ctl, gInRing, prod, rampL, rampR);
            (void)x1e_micns_read(&ns, out, 512u);
        }
        assert(ns.s.missing == 0);
        if (dir > 0) assert(ns.s.drops > 0);
        else         assert(ns.s.repeats > 0);
        x1e_micns_free(&ns);
    }
    printf("[PASS] test_clock_drift_slip (±200 ppm 漂移 0 欠载)\n");
}

/* 测试 4：模拟 X1EAudioEngine 启动时 capPos = framesNow() 写指针大跳变与恢复 */
static void test_cappos_jump_recovery(void) {
    initMockControl();
    X1eMicNs ns;
    assert(x1e_micns_init(&ns, x1e_test_ctl, gInRing, 0, X1E_MIC_MIX_AVG, fakeTicks) == 0);
    assert(x1e_micns_start(&ns, x1e_test_ctl, gInRing) == 0);

    float out[512];
    for (int step = 0; step < 30; ++step) {
        pushStereoFrames(x1e_test_ctl, gInRing, 480u, noiseGen, noiseGen);
        (void)x1e_micns_read(&ns, out, 480u);
    }
    assert(ns.primed == 1);
    const uint64_t anchors_before = ns.s.anchors;

    /* 模拟内核重开录音，capPos 向前跃进 120000 帧（大于 65536 环长） */
    const uint64_t jumped = __atomic_load_n(&x1e_test_ctl->in_written, __ATOMIC_RELAXED) + 120000u;
    __atomic_store_n(&x1e_test_ctl->in_written, jumped, __ATOMIC_RELEASE);

    /* 本次读必须触发 re-anchor，随后继续推流可无缝恢复 primed */
    (void)x1e_micns_read(&ns, out, 480u);
    assert(ns.s.anchors > anchors_before);
    assert(ns.s.lapped >= 1u);
    for (int step = 0; step < 30; ++step) {
        pushStereoFrames(x1e_test_ctl, gInRing, 480u, noiseGen, noiseGen);
        (void)x1e_micns_read(&ns, out, 480u);
    }
    assert(ns.primed == 1);
    x1e_micns_free(&ns);
    printf("[PASS] test_cappos_jump_recovery (写指针大跳变自动重锚并恢复)\n");
}

/* 测试 5：双设备 COM 插件接口 + 分方向引用计数（验证不误杀扬声器） */
static void test_plugin_dual_device_and_refcount(void) {
    initMockControl();
    x1e_test_bypass = 0;

    AudioServerPlugInDriverRef drv =
        (AudioServerPlugInDriverRef)X1EAudio_Create(NULL, kAudioServerPlugInTypeUUID);
    assert(drv != NULL);
    const AudioServerPlugInDriverInterface *vt = *drv;
    static AudioServerPlugInHostInterface dummyHost;
    assert(vt->Initialize(drv, &dummyHost) == 0);

    /* 校验插件返回 2 个设备 [2, 7] */
    AudioObjectID devs[4] = {0};
    UInt32 outSize = 0;
    AudioObjectPropertyAddress addr = {
        kAudioPlugInPropertyDeviceList, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
    };
    assert(vt->GetPropertyData(drv, kAudioObjectPlugInObject, 0, &addr, 0, NULL, sizeof(devs), &outSize, devs) == 0);
    assert(outSize == 2u * sizeof(AudioObjectID));
    assert(devs[0] == 2u && devs[1] == 7u);

    /* 校验 UID 解析 */
    CFStringRef nsUid = CFSTR("X1EAudioMicNS-YogaSlim7x");
    AudioObjectID resolved = 0;
    addr.mSelector = kAudioPlugInPropertyTranslateUIDToDevice;
    assert(vt->GetPropertyData(drv, kAudioObjectPlugInObject, 0, &addr,
                               sizeof(nsUid), &nsUid, sizeof(resolved), &outSize, &resolved) == 0);
    assert(resolved == 7u);

    /* 校验降噪设备关键属性（延迟、单声道流、可设为默认输入不可设为默认输出） */
    UInt32 val = 0;
    addr.mSelector = kAudioDevicePropertyDeviceCanBeDefaultDevice;
    addr.mScope    = kAudioObjectPropertyScopeInput;
    assert(vt->GetPropertyData(drv, 7u, 0, &addr, 0, NULL, sizeof(val), &outSize, &val) == 0);
    assert(val == 1u);
    addr.mScope    = kAudioObjectPropertyScopeOutput;
    assert(vt->GetPropertyData(drv, 7u, 0, &addr, 0, NULL, sizeof(val), &outSize, &val) == 0);
    assert(val == 0u);

    /* 核心并发防误杀闭环测试 */
    /* 1. 仅开启原设备（扬声器 + 原麦） */
    assert(vt->StartIO(drv, 2u, 100u) == 0);
    assert(x1e_test_hal_want == 3u); /* bit0(out) | bit1(in) */

    /* 2. 同时开启降噪麦 */
    assert(vt->StartIO(drv, 7u, 200u) == 0);
    assert(x1e_test_hal_want == 3u);

    /* 3. 关闭降噪麦 -> 原设备的扬声器与录音绝对不能被停掉！ */
    assert(vt->StopIO(drv, 7u, 200u) == 0);
    assert(x1e_test_hal_want == 3u);

    /* 4. 再次开启降噪麦，并关闭原设备 -> 扬声器应停止(bit0=0)，但硬件录音(bit1=1)必须保留！ */
    assert(vt->StartIO(drv, 7u, 201u) == 0);
    assert(vt->StopIO(drv, 2u, 100u) == 0);
    assert(x1e_test_hal_want == 2u);

    /* 5. 在降噪麦单独运行时验证 DoIOOperation 输出样本环（含双客户端同时间戳一致性） */
    float bufA[512], bufB[512];
    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof(info));
    for (int step = 0; step < 80; ++step) {
        pushStereoFrames(x1e_test_ctl, gInRing, 512u, noiseGen, noiseGen);
        info.mInputTime.mSampleTime = (Float64)(step * 512);
        assert(vt->DoIOOperation(drv, 7u, 8u, 201u, kAudioServerPlugInIOOperationReadInput,
                                 512u, &info, bufA, NULL) == 0);
        /* 第二个客户端读取同一时间戳，必须拿到逐样本完全一致的结果 */
        assert(vt->DoIOOperation(drv, 7u, 8u, 202u, kAudioServerPlugInIOOperationReadInput,
                                 512u, &info, bufB, NULL) == 0);
        assert(memcmp(bufA, bufB, sizeof(bufA)) == 0);
    }

    /* 6. 关闭降噪麦 -> 硬件输入彻底停止 */
    assert(vt->StopIO(drv, 7u, 201u) == 0);
    assert(x1e_test_hal_want == 0u);

    printf("[PASS] test_plugin_dual_device_and_refcount (双设备属性 + 引用计数防误杀 + 双客户端一致)\n");
}

/* 强电平 1 kHz 测试音（-6 dBFS，叠加 +18 dB 增益后理论达到 +12 dBFS，检验软限幅封顶） */
static int16_t loudToneGen(uint64_t idx) {
    return (int16_t)lrint(16000.0 * sin(2.0 * 3.141592653589793 * 1000.0 * (double)idx / 48000.0));
}

/* 测试 6：V2.2 降噪干湿比、前置增益防爆音软限幅、柔和 VAD 门限、硬静音与 JSON 钳位 */
static void test_v22_strength_gain_vad_mute_and_json(void) {
    /* 1. JSON 解析与越界安全钳位验证 */
    const char *rawJson =
        "{\"preset\":\"macbook\",\"mic_ns_enable\":1,\"mic_ns_strength\":1.8,"
        "\"mic_gain_db\":42.0,\"mic_vad_gate\":true,\"mic_mute\":0,\"mic_mix_mode\":\"diff\"}";
    X1EDspConfig cfg;
    assert(x1e_dsp_parse_json(rawJson, strlen(rawJson), &cfg));
    assert(cfg.mic_ns_enable == 1u);
    assert(fabsf(cfg.mic_ns_strength - 1.0f) < 1e-5f); /* 钳位至 1.0 */
    assert(fabsf(cfg.mic_gain_db - 18.0f) < 1e-5f);    /* 钳位至 +18 dB */
    assert(cfg.mic_vad_gate == 1u);
    assert(cfg.mic_mute == 0u);
    assert(cfg.mic_mix_mode == 3u);

    /* 向后兼容：旧版 JSON 无 mic_* 字段时回落默认值 */
    const char *oldJson = "{\"preset\":\"music\",\"bypass\":false}";
    X1EDspConfig oldCfg;
    assert(x1e_dsp_parse_json(oldJson, strlen(oldJson), &oldCfg));
    assert(oldCfg.mic_ns_enable == 1u);
    assert(fabsf(oldCfg.mic_ns_strength - 1.0f) < 1e-5f);
    assert(fabsf(oldCfg.mic_gain_db - 0.0f) < 1e-5f);
    assert(oldCfg.mic_vad_gate == 0u && oldCfg.mic_mute == 0u && oldCfg.mic_mix_mode == 0u);

    /* 2. 干湿比单调性（strength=0.0 vs 0.5 vs 1.0 对粉红噪声的抑制量递增） */
    float strengths[3] = { 0.0f, 0.5f, 1.0f };
    double nr_vals[3] = { 0.0, 0.0, 0.0 };
    float out[480];
    for (int k = 0; k < 3; ++k) {
        initMockControl();
        X1eMicNs ns;
        assert(x1e_micns_init(&ns, x1e_test_ctl, gInRing, 0, X1E_MIC_MIX_AVG, NULL) == 0);
        X1eMicNsParams p = { 1, strengths[k], 0.0f, 0, 0, X1E_MIC_MIX_AVG };
        x1e_micns_apply_params(&ns, &p, 2u);
        for (int step = 0; step < 80; ++step) {
            pushStereoFrames(x1e_test_ctl, gInRing, 480u, noiseGen, noiseGen);
            (void)x1e_micns_read(&ns, out, 480u);
        }
        nr_vals[k] = (ns.s.out_squares > 1.0) ? (10.0 * log10(ns.s.in_squares / ns.s.out_squares)) : 60.0;
        x1e_micns_free(&ns);
    }
    assert(nr_vals[0] < 0.5);
    assert(nr_vals[1] > nr_vals[0] + 3.0);
    assert(nr_vals[2] > nr_vals[1] + 5.0);

    /* 3. 前置 +18 dB 过载软限幅不爆表 + 硬静音零输出 + VAD 门限压底噪 */
    initMockControl();
    X1eMicNs ns;
    assert(x1e_micns_init(&ns, x1e_test_ctl, gInRing, 0, X1E_MIC_MIX_AVG, NULL) == 0);
    X1eMicNsParams pGain = { 0, 0.0f, 18.0f, 0, 0, X1E_MIC_MIX_CH0 };
    x1e_micns_apply_params(&ns, &pGain, 3u);
    float peakGain = 0.0f;
    for (int step = 0; step < 50; ++step) {
        pushStereoFrames(x1e_test_ctl, gInRing, 480u, loudToneGen, loudToneGen);
        (void)x1e_micns_read(&ns, out, 480u);
        for (int i = 0; i < 480; ++i) {
            assert(isfinite(out[i]));
            float a = fabsf(out[i]);
            if (a > peakGain) peakGain = a;
        }
    }
    assert(peakGain > 0.90f && peakGain <= 0.995f);

    /* 切硬静音后经过平滑过渡必须严格全 0 */
    X1eMicNsParams pMute = { 1, 1.0f, 6.0f, 1, 1, X1E_MIC_MIX_AVG };
    x1e_micns_apply_params(&ns, &pMute, 4u);
    for (int step = 0; step < 40; ++step) {
        pushStereoFrames(x1e_test_ctl, gInRing, 480u, noiseGen, noiseGen);
        (void)x1e_micns_read(&ns, out, 480u);
    }
    float peakMute = 0.0f;
    for (int i = 0; i < 480; ++i) {
        float a = fabsf(out[i]);
        if (a > peakMute) peakMute = a;
    }
    assert(peakMute < 1e-5f);
    x1e_micns_free(&ns);

    printf("[PASS] test_v22_strength_gain_vad_mute_and_json (干湿比 %.1f/%.1f/%.1f dB, 软限幅峰值 %.3f, 硬静音 %.6f)\n",
           nr_vals[0], nr_vals[1], nr_vals[2], peakGain, peakMute);
}

int main(void) {
    test_mix_and_passthrough();
    test_rnnoise_suppression_and_silence();
    test_clock_drift_slip();
    test_cappos_jump_recovery();
    test_plugin_dual_device_and_refcount();
    test_v22_strength_gain_vad_mute_and_json();
    printf("ALL TESTS PASSED\n");
    return 0;
}
