/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * 宿主机全链路单测：验证 X1EMicNsCore 算法适配层与双设备 X1EAudioPlugIn 的并发引用计数、
 * 立体声双麦下混、RNNoise 降噪抑制、±200 ppm 漂移滑移及 capPos 跳变恢复。
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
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
static int16_t         gOutRing[X1E_AUDIO_RING_FRAMES * X1E_AUDIO_OUT4CH_CHANNELS];
static int16_t         gInRing[X1E_AUDIO_RING_FRAMES * X1E_AUDIO_IN_CHANNELS];

X1EAudioControl *x1e_test_ctl = NULL;
int16_t         *x1e_test_out = gOutRing;
int16_t         *x1e_test_in  = gInRing;
int              x1e_test_bypass = 0;
uint32_t         x1e_test_hal_want = 0;
uint32_t         x1e_test_sel_counts[4] = {0, 0, 0, 0};

static atomic_uint_least64_t gSimAbsTicks  = 1000000ULL;
static atomic_uint_least64_t gSimContTicks = 1000000ULL;
static uint64_t simAbsTime(void)  { return atomic_load(&gSimAbsTicks); }
static uint64_t simContTime(void) { return atomic_load(&gSimContTicks); }

uint64_t (*x1e_test_abs_time_fn)(void)  = simAbsTime;
uint64_t (*x1e_test_cont_time_fn)(void) = simContTime;

extern void     *X1EAudio_Create(CFAllocatorRef allocator, CFUUIDRef type);
extern void      x1e_plugin_test_reset(void);
extern void      x1e_plugin_test_set_dsp_config(const X1EDspConfig *cfg);
extern uint32_t  x1e_plugin_test_dsp_fade_rem(void);
extern uint64_t  x1e_plugin_test_mix_commit_pos(void);
extern uint64_t  x1e_plugin_test_wake_epoch(void);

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
    atomic_store(&gSimAbsTicks,  1000000ULL);
    atomic_store(&gSimContTicks, 1000000ULL);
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

/* 辅助：推进模拟系统时间（单位：48 kHz 帧数；500 ticks/frame） */
static void advanceSimFrames(uint64_t deltaFrames) {
    const uint64_t ticks = deltaFrames * 500ULL;
    atomic_fetch_add(&gSimAbsTicks,  ticks);
    atomic_fetch_add(&gSimContTicks, ticks);
}

/* 辅助：初始化 4ch 实机对齐参数（lead_frames = 5760 = 120 ms, safety = 6720 = 140 ms） */
static AudioServerPlugInDriverRef setupRealistic4ChDriver(X1EDspPresetId preset) {
    x1e_plugin_test_reset();
    initMockControl();
    x1e_test_ctl->lead_frames = 12u * X1E_AUDIO_PERIOD_FRAMES; /* 5760 帧 = 120 ms */
    x1e_test_ctl->reserved0   = X1E_AUDIO_CAP_OUT4CH;
    x1e_test_ctl->state       = X1EAudioOutputReady | X1EAudioInputReady | X1EAudioOutputRunning;
    /* 起始推进 10 秒，模拟正常开机后状态 */
    advanceSimFrames(480000ULL);

    AudioServerPlugInDriverRef drv =
        (AudioServerPlugInDriverRef)X1EAudio_Create(NULL, kAudioServerPlugInTypeUUID);
    assert(drv != NULL);
    static AudioServerPlugInHostInterface dummyHost;
    assert((*drv)->Initialize(drv, &dummyHost) == 0);

    X1EDspConfig cfg;
    x1e_dsp_preset_config(&cfg, preset);
    x1e_plugin_test_set_dsp_config(&cfg);
    return drv;
}

/* 测试 7：三客户端并发重叠写入 + 脏 gOut 覆写清回音 + 零 DSP 误复位 + 无削波验证 */
static void test_multi_client_concurrent_mix_no_click_no_echo(void) {
    AudioServerPlugInDriverRef drv = setupRealistic4ChDriver(X1E_DSP_PRESET_CINEMA);
    const AudioServerPlugInDriverInterface *vt = *drv;
    X1EAudioDiag *diag = (X1EAudioDiag *)(gCtlPage + X1E_AUDIO_DIAG_OFFSET);

    /* 预先往内核 gOut 整环塞满非零残留脏数据（模拟极端残留旧帧，若用 satAddS16 必产生回音与爆音） */
    for (size_t i = 0; i < X1E_AUDIO_RING_FRAMES * 4u; ++i) {
        gOutRing[i] = 12345;
    }

    assert(vt->StartIO(drv, 2u, 101u) == 0); /* 客户端 A: 模拟 Chrome 视频 (512 帧) */
    assert(vt->StartIO(drv, 2u, 102u) == 0); /* 客户端 B: 模拟 UURemote 后台全 0 静音 (512 帧) */
    assert(vt->StartIO(drv, 2u, 103u) == 0); /* 客户端 C: 模拟微信短音/不同帧长 (256 帧) */

    const uint64_t safety = 5760ULL + 960ULL; /* 6720 帧 */
    float bufA[512u * 2u];
    float bufB[512u * 2u];
    float bufC[256u * 2u];
    memset(bufB, 0, sizeof(bufB)); /* 后台静音流：旧代码会在每个周期把全局 gDsp 暴力清零！ */

    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof(info));

    uint64_t curNow = 480000ULL;
    const uint64_t startSample = curNow + safety;
    uint64_t posA = startSample;
    uint64_t posB = startSample;
    uint64_t posC = startSample;
    uint64_t prevCommit = 0ULL;

    for (int step = 0; step < 80; ++step) {
        /* 推进 512 帧模拟时间 */
        for (UInt32 i = 0; i < 512u; ++i) {
            const float sA = 0.45f * sinf((float)(2.0 * M_PI * 440.0 * (double)(posA + i) / 48000.0));
            bufA[2u * i + 0u] = sA;
            bufA[2u * i + 1u] = sA;
        }
        info.mOutputTime.mSampleTime = (Float64)posA;
        assert(vt->DoIOOperation(drv, 2u, 3u, 101u, kAudioServerPlugInIOOperationWriteMix, 512u, &info, bufA, NULL) == 0);
        posA += 512u;

        /* 客户端 B 紧接着在同一时间窗口写入全 0 静音 */
        info.mOutputTime.mSampleTime = (Float64)posB;
        assert(vt->DoIOOperation(drv, 2u, 3u, 102u, kAudioServerPlugInIOOperationWriteMix, 512u, &info, bufB, NULL) == 0);
        posB += 512u;

        /* 客户端 C 以不同帧长 (2x 256 帧) 写入高频 3 kHz 正弦波叠加 */
        for (int sub = 0; sub < 2; ++sub) {
            for (UInt32 i = 0; i < 256u; ++i) {
                const float sC = 0.20f * sinf((float)(2.0 * M_PI * 3000.0 * (double)(posC + i) / 48000.0));
                bufC[2u * i + 0u] = sC;
                bufC[2u * i + 1u] = sC;
            }
            info.mOutputTime.mSampleTime = (Float64)posC;
            assert(vt->DoIOOperation(drv, 2u, 3u, 103u, kAudioServerPlugInIOOperationWriteMix, 256u, &info, bufC, NULL) == 0);
            posC += 256u;
        }

        const uint64_t commitNow = x1e_plugin_test_mix_commit_pos();
        assert(commitNow >= prevCommit); /* 提交游标严格单调不减 */
        prevCommit = commitNow;

        /* 稳态建立 10 周期后，DSP 绝不允许再出现任何非预期复位 (fade_rem 必须恒为 0) */
        if (step >= 12) {
            assert(x1e_plugin_test_dsp_fade_rem() == 0u);
        }

        advanceSimFrames(512u);
        curNow += 512u;
    }

    assert(diag->overlaps == 0u);
    assert(diag->gaps == 0u);
    assert(prevCommit > startSample + 35000ULL);

    /* 验证：1) 稳态已提交区间的 gOut 已完全覆写清除 12345 脏数据；2) 输出峰值受限幅器保护不削波且有平滑低音+高音能量 */
    int32_t maxAbsW = 0, maxAbsT = 0;
    uint32_t hardClipCount = 0u;
    uint32_t dirtyHitCount = 0u;
    for (uint64_t s = startSample + 4800ULL; s < prevCommit; ++s) {
        const uint32_t idx = (uint32_t)(s % X1E_AUDIO_RING_FRAMES);
        const int16_t lw = gOutRing[4u * idx + 0u];
        const int16_t lt = gOutRing[4u * idx + 1u];
        if (lw == 12345 && lt == 12345) dirtyHitCount++;
        if (abs(lw) > maxAbsW) maxAbsW = abs(lw);
        if (abs(lt) > maxAbsT) maxAbsT = abs(lt);
        if (abs(lw) >= 32760 || abs(lt) >= 32760) hardClipCount++;
    }
    assert(dirtyHitCount == 0u);
    assert(hardClipCount == 0u); /* 限幅器安全封顶，零硬削波 */
    assert(maxAbsW > 8000);      /* 440 Hz 正常送入低音单元 */
    assert(maxAbsT > 3000);      /* 3000 Hz 正常送入高音单元 */

    assert(vt->StopIO(drv, 2u, 103u) == 0);
    assert(vt->StopIO(drv, 2u, 102u) == 0);
    assert(vt->StopIO(drv, 2u, 101u) == 0);
    printf("[PASS] test_multi_client_concurrent_mix_no_click_no_echo (3 客户端异帧长并发 0 复位/0 削波/0 残帧, W=%d T=%d)\n",
           maxAbsW, maxAbsT);
}

/* 测试 8：模拟 9.5 小时跨深睡唤醒 + 内核停启 + 僵尸旧时间戳拦截 + 时钟重锚验证 */
static void test_deep_sleep_wake_reanchor_and_stale_packet_guard(void) {
    AudioServerPlugInDriverRef drv = setupRealistic4ChDriver(X1E_DSP_PRESET_MACBOOK);
    const AudioServerPlugInDriverInterface *vt = *drv;
    X1EAudioDiag *diag = (X1EAudioDiag *)(gCtlPage + X1E_AUDIO_DIAG_OFFSET);

    /* 同时开启输出设备与降噪麦，模拟 UURemote + 录音常驻跨夜睡眠 */
    assert(vt->StartIO(drv, 2u, 201u) == 0);
    assert(vt->StartIO(drv, 7u, 202u) == 0);

    Float64 stBefore = 0.0, nsStBefore = 0.0;
    UInt64  htBefore = 0, nsHtBefore = 0;
    UInt64  seedBefore = 0, nsSeedBefore = 0;
    assert(vt->GetZeroTimeStamp(drv, 2u, 201u, &stBefore, &htBefore, &seedBefore) == 0);
    assert(vt->GetZeroTimeStamp(drv, 7u, 202u, &nsStBefore, &nsHtBefore, &nsSeedBefore) == 0);

    /* 睡前稳定写入 20 周期 */
    const uint64_t safety = 5760ULL + 960ULL;
    uint64_t curNow = 480000ULL;
    float tone[512u * 2u];
    for (UInt32 i = 0; i < 512u; ++i) {
        tone[2u * i + 0u] = 0.3f * sinf((float)(2.0 * M_PI * 500.0 * (double)i / 48000.0));
        tone[2u * i + 1u] = tone[2u * i + 0u];
    }
    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof(info));
    for (int step = 0; step < 20; ++step) {
        info.mOutputTime.mSampleTime = (Float64)(curNow + safety);
        assert(vt->DoIOOperation(drv, 2u, 3u, 201u, kAudioServerPlugInIOOperationWriteMix, 512u, &info, tone, NULL) == 0);
        advanceSimFrames(512u);
        curNow += 512u;
    }

    /* === 模拟 9.5 小时跨夜深睡（34231.854 秒）===
     * mach_absolute_time 暂停（仅唤醒耗时 205 ms = 9840 帧），mach_continuous_time 暴涨 34232 s；
     * 内核 haltOutput() 清零 gOut 并暂时拉低 X1EAudioOutputRunning，醒后重新拉高。 */
    x1e_test_ctl->state &= ~X1EAudioOutputRunning;
    memset(gOutRing, 0, sizeof(gOutRing));
    const uint64_t sleepTicks = (uint64_t)(34231.854 * 24000000.0);
    atomic_fetch_add(&gSimContTicks, sleepTicks);
    advanceSimFrames(9840ULL); /* 205 ms 唤醒延迟 */
    curNow += 9840ULL;
    x1e_test_ctl->state |= X1EAudioOutputRunning;

    /* 1. GetZeroTimeStamp 必须立刻探测到深睡唤醒，递增双设备 seed 并重锚到当前 curNow */
    Float64 stAfter = 0.0, nsStAfter = 0.0;
    UInt64  htAfter = 0, nsHtAfter = 0;
    UInt64  seedAfter = 0, nsSeedAfter = 0;
    assert(vt->GetZeroTimeStamp(drv, 2u, 201u, &stAfter, &htAfter, &seedAfter) == 0);
    assert(vt->GetZeroTimeStamp(drv, 7u, 202u, &nsStAfter, &nsHtAfter, &nsSeedAfter) == 0);
    assert(seedAfter > seedBefore);
    assert(nsSeedAfter > nsSeedBefore);
    assert(fabs(stAfter - (Float64)curNow) <= 2.0);
    assert(x1e_plugin_test_wake_epoch() >= 1ULL);

    /* 2. 模拟尚未重同步的旧 HALS_IOContext 带着睡前过期时间戳写入 -> 必须被拦截，gOut 保持全 0 零污染！ */
    const uint32_t ovBefore = diag->overlaps;
    info.mOutputTime.mSampleTime = (Float64)(curNow - 4000ULL); /* 已过去的旧时间戳 */
    assert(vt->DoIOOperation(drv, 2u, 3u, 201u, kAudioServerPlugInIOOperationWriteMix, 512u, &info, tone, NULL) == 0);
    assert(diag->overlaps > ovBefore);
    for (size_t i = 0; i < X1E_AUDIO_RING_FRAMES * 4u; ++i) {
        assert(gOutRing[i] == 0);
    }

    /* 3. coreaudiod 收到新 seed 重锚后以合法新时间戳写入 -> 立刻平滑恢复音频输出 */
    const uint64_t resumeStart = curNow + safety;
    for (int step = 0; step < 16; ++step) {
        info.mOutputTime.mSampleTime = (Float64)(curNow + safety);
        assert(vt->DoIOOperation(drv, 2u, 3u, 201u, kAudioServerPlugInIOOperationWriteMix, 512u, &info, tone, NULL) == 0);
        advanceSimFrames(512u);
        curNow += 512u;
    }
    const uint64_t commitAfter = x1e_plugin_test_mix_commit_pos();
    assert(commitAfter > resumeStart + 4000ULL);
    int32_t wakePeak = 0;
    for (uint64_t s = resumeStart + 1000ULL; s < commitAfter; ++s) {
        const uint32_t idx = (uint32_t)(s % X1E_AUDIO_RING_FRAMES);
        int32_t v = abs(gOutRing[4u * idx + 0u]);
        if (v > wakePeak) wakePeak = v;
    }
    assert(wakePeak > 5000);

    assert(vt->StopIO(drv, 7u, 202u) == 0);
    assert(vt->StopIO(drv, 2u, 201u) == 0);
    printf("[PASS] test_deep_sleep_wake_reanchor_and_stale_packet_guard (跨9.5h深睡双seed重锚 + 拦截过期包 + 平滑恢复 peak=%d)\n",
           wakePeak);
}

/* 测试 9：单客户端稳态播放中突发新客户端空降（验证 32ms 汇聚窗 0 截断） + 客户端假死防欠载兜底 */
static void test_sudden_join_and_stalled_client_floor(void) {
    AudioServerPlugInDriverRef drv = setupRealistic4ChDriver(X1E_DSP_PRESET_BYPASS);
    const AudioServerPlugInDriverInterface *vt = *drv;
    X1EAudioDiag *diag = (X1EAudioDiag *)(gCtlPage + X1E_AUDIO_DIAG_OFFSET);

    assert(vt->StartIO(drv, 2u, 301u) == 0);
    const uint64_t safety = 5760ULL + 960ULL;
    uint64_t curNow = 480000ULL;
    float bufMain[512u * 2u];
    float bufJoin[512u * 2u];
    for (UInt32 i = 0; i < 512u; ++i) {
        bufMain[2u * i + 0u] = 0.25f; bufMain[2u * i + 1u] = 0.25f;
        bufJoin[2u * i + 0u] = 0.25f; bufJoin[2u * i + 1u] = 0.25f;
    }

    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof(info));
    for (int step = 0; step < 15; ++step) {
        info.mOutputTime.mSampleTime = (Float64)(curNow + safety);
        assert(vt->DoIOOperation(drv, 2u, 3u, 301u, kAudioServerPlugInIOOperationWriteMix, 512u, &info, bufMain, NULL) == 0);
        advanceSimFrames(512u);
        curNow += 512u;
    }

    /* 突发客户端 302 空降在当前 curNow + safety（与 301 同一窗口）：必须 0 丢帧完整叠加到 0.50 */
    const uint64_t joinAt = curNow + safety;
    assert(vt->StartIO(drv, 2u, 302u) == 0);
    info.mOutputTime.mSampleTime = (Float64)joinAt;
    assert(vt->DoIOOperation(drv, 2u, 3u, 301u, kAudioServerPlugInIOOperationWriteMix, 512u, &info, bufMain, NULL) == 0);
    assert(vt->DoIOOperation(drv, 2u, 3u, 302u, kAudioServerPlugInIOOperationWriteMix, 512u, &info, bufJoin, NULL) == 0);
    assert(diag->overlaps == 0u);
    assert(x1e_plugin_test_dsp_fade_rem() == 0u);

    /* 客户端 302 突然假死不再发包；301 继续发包 30 周期 -> hardFloor 必须兜底持续推进，绝不卡死欠载！ */
    for (int step = 1; step <= 30; ++step) {
        advanceSimFrames(512u);
        curNow += 512u;
        info.mOutputTime.mSampleTime = (Float64)(curNow + safety);
        assert(vt->DoIOOperation(drv, 2u, 3u, 301u, kAudioServerPlugInIOOperationWriteMix, 512u, &info, bufMain, NULL) == 0);
        /* 断言提交前沿始终领先内核 40ms 读指针 (curNow + 1920) 以上 */
        assert(x1e_plugin_test_mix_commit_pos() >= curNow + 3840ULL);
    }

    /* 检验空降窗口 joinAt 的输出幅值确为双路叠加 0.50 (约 16384)，证明第一帧完整混入 */
    const int16_t joinedSample = gOutRing[4u * (uint32_t)((joinAt + 100ULL) % X1E_AUDIO_RING_FRAMES)];
    assert(joinedSample > 15500 && joinedSample < 17200);

    assert(vt->StopIO(drv, 2u, 302u) == 0);
    assert(vt->StopIO(drv, 2u, 301u) == 0);
    printf("[PASS] test_sudden_join_and_stalled_client_floor (空降首帧完整叠加=%d + 假死客户端防欠载兜底)\n",
           (int)joinedSample);
}

/* 测试 10：多线程并发压测（3 输出 RT 线程 + 2 降噪麦输入 RT 线程并发运行，ASan/UBSan 零竞争） */
typedef struct {
    AudioServerPlugInDriverRef drv;
    UInt32 client_id;
    uint64_t base_sample;
    int is_ns_in;
    int iters;
} StressArg;

static void *stressWorker(void *p) {
    StressArg *a = (StressArg *)p;
    const AudioServerPlugInDriverInterface *vt = *a->drv;
    float buf[512u * 2u];
    for (UInt32 i = 0; i < 512u; ++i) {
        buf[2u * i + 0u] = 0.15f * sinf((float)(2.0 * M_PI * (300.0 + a->client_id) * (double)i / 48000.0));
        buf[2u * i + 1u] = buf[2u * i + 0u];
    }
    AudioServerPlugInIOCycleInfo info;
    memset(&info, 0, sizeof(info));
    for (int k = 0; k < a->iters; ++k) {
        if (a->is_ns_in) {
            info.mInputTime.mSampleTime = (Float64)(a->base_sample + (uint64_t)k * 512ULL);
            assert(vt->DoIOOperation(a->drv, 7u, 8u, a->client_id, kAudioServerPlugInIOOperationReadInput,
                                     512u, &info, buf, NULL) == 0);
            for (UInt32 i = 0; i < 512u; ++i) assert(isfinite(buf[i]));
        } else {
            info.mOutputTime.mSampleTime = (Float64)(a->base_sample + (uint64_t)k * 512ULL);
            assert(vt->DoIOOperation(a->drv, 2u, 3u, a->client_id, kAudioServerPlugInIOOperationWriteMix,
                                     512u, &info, buf, NULL) == 0);
        }
    }
    return NULL;
}

static void test_multithread_rt_stress(void) {
    AudioServerPlugInDriverRef drv = setupRealistic4ChDriver(X1E_DSP_PRESET_MACBOOK);
    const AudioServerPlugInDriverInterface *vt = *drv;
    const uint64_t safety = 5760ULL + 960ULL;
    const uint64_t baseNow = 480000ULL;

    /* 预推输入环供双降噪麦并发读取 */
    pushStereoFrames(x1e_test_ctl, gInRing, 60000u, noiseGen, noiseGen);
    assert(vt->StartIO(drv, 2u, 401u) == 0);
    assert(vt->StartIO(drv, 2u, 402u) == 0);
    assert(vt->StartIO(drv, 2u, 403u) == 0);
    assert(vt->StartIO(drv, 7u, 501u) == 0);
    assert(vt->StartIO(drv, 7u, 502u) == 0);

    /* 推进 25 周期窗口内，5 个 RT 线程完全无同步并发冲击 DoIOOperation */
    pthread_t th[5];
    StressArg args[5] = {
        { drv, 401u, baseNow + safety, 0, 25 },
        { drv, 402u, baseNow + safety, 0, 25 },
        { drv, 403u, baseNow + safety, 0, 25 },
        { drv, 501u, 0ULL,             1, 25 },
        { drv, 502u, 0ULL,             1, 25 },
    };
    for (int i = 0; i < 5; ++i) assert(pthread_create(&th[i], NULL, stressWorker, &args[i]) == 0);
    for (int i = 0; i < 5; ++i) assert(pthread_join(th[i], NULL) == 0);

    assert(vt->StopIO(drv, 7u, 502u) == 0);
    assert(vt->StopIO(drv, 7u, 501u) == 0);
    assert(vt->StopIO(drv, 2u, 403u) == 0);
    assert(vt->StopIO(drv, 2u, 402u) == 0);
    assert(vt->StopIO(drv, 2u, 401u) == 0);
    printf("[PASS] test_multithread_rt_stress (3 输出 + 2 降噪麦多线程并发压测 0 竞争)\n");
}

int main(void) {
    test_mix_and_passthrough();
    test_rnnoise_suppression_and_silence();
    test_clock_drift_slip();
    test_cappos_jump_recovery();
    test_plugin_dual_device_and_refcount();
    test_v22_strength_gain_vad_mute_and_json();
    test_multi_client_concurrent_mix_no_click_no_echo();
    test_deep_sleep_wake_reanchor_and_stale_packet_guard();
    test_sudden_join_and_stalled_client_floor();
    test_multithread_rt_stress();
    printf("ALL TESTS PASSED\n");
    return 0;
}
