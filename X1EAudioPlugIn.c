/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAudioPlugIn.c — Lenovo Yoga Slim 7x (X1E80100) CoreAudio AudioServerPlugIn
 *
 * 在 sqlsec/Snapdragon-Hackintosh 原版 X1EAudioPlugIn.c 基础上，合体融合：
 *   1) 输出通路（路线 1）：4 通道 LR4 高低音独立分频 + 扬声器 EQ + 软膝 DRC + 声场拓宽
 *      + 4 通道砖墙限幅 + /Library/Preferences/com.x1e.audio.dsp.json 1 秒无锁热切换
 *      + 双向兼容 4ch 内核握手（out4ch=1 直传 / 旧内核自动降级 2ch）；
 *   2) 输入通路（移植自 PianoMicNS）：RNNoise AI 实时降噪管线与读写分离引用计数：
 *      - 设备 1 (kDevice=2)  : "Yoga Slim 7x Audio"（4 扬声器分频输出 + 原始双麦）
 *      - 设备 2 (kNsDevice=7): "Yoga Slim 7x Mic (Noise Reduced)"（单声道 48 kHz RNNoise 降噪输入）
 *
 * 两个设备共享唯一的 X1EAudioUserClient 连接，并在用户态维护输出/输入分方向引用计数，
 * 避免触发内核 X1EAudioUserClient::clientClose() 清零 halWant 导致误停扬声器。
 */
#include <CoreAudio/AudioServerPlugIn.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <os/log.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "X1EAudioAbi.h"
#include "X1EAudioDsp.h"
#include "X1EMicNsCore.h"

enum {
    kPlugIn     = kAudioObjectPlugInObject,
    kDevice     = 2,
    kOutStream  = 3,
    kInStream   = 4,
    kOutVolume  = 5,
    kOutMute    = 6,
    kNsDevice   = 7,
    kNsInStream = 8,
    kInVolume   = 9,
    kInMute     = 10,
};

#define kPlugInBundleID  "com.x1e.audio.hal"
#define kDeviceUID       "X1EAudioDevice-YogaSlim7x"
#define kModelUID        "X1EAudioModel-X1E80100"
#define kNsDeviceUID     "X1EAudioMicNS-YogaSlim7x"
#define kNsModelUID      "X1EAudioMicNS-X1E80100"
#define kNsDeviceName    "Yoga Slim 7x Mic (Noise Reduced)"

#ifndef X1E_MICNS_DEFAULT_MIX
#define X1E_MICNS_DEFAULT_MIX X1E_MIC_MIX_AVG
#endif

static const Float64 kRate           = X1E_AUDIO_RATE;
static const UInt32  kZeroPeriod     = X1E_AUDIO_RING_FRAMES;
static const UInt32  kNsZeroPeriod   = 16384u;
enum { kNsRingFrames = 16384u, kNsProduceFrames = 4096u };
static const UInt32  kNsLatency      = MICNS_RESERVE + 2u * MICNS_BLOCK; /* 3360 帧 ≈ 70 ms */
static const Float32 kMinDb          = -48.0f;

static AudioServerPlugInHostRef gHost = NULL;
static pthread_mutex_t          gLock = PTHREAD_MUTEX_INITIALIZER;
static atomic_uint              gRefs = 1;
static os_log_t                 gLog  = NULL;

/* 共享内核连接与映射环 */
#ifndef X1E_MICNS_TEST_IO
static io_connect_t     gConnect = 0;
#endif
static X1EAudioControl *gControl = NULL;
static int16_t         *gOut     = NULL;
static int16_t         *gIn      = NULL;

/* 分方向引用计数：gRawUsers 对应 kDevice，gNsUsers 对应 kNsDevice */
static atomic_uint gRawUsers = 0;
static atomic_uint gNsUsers  = 0;

/* 原设备 (kDevice) 状态 */
static Float32  gVolume            = 0.50f; /* 保守默认输出音量 */
static Boolean  gMuted             = false;
static Float32  gInVolume          = 1.00f; /* 标准输入音量：默认单位增益 (0 dB) */
static Boolean  gInMuted           = false; /* 标准输入静音：与全局闭麦 mic_mute 叠加生效 */
static Boolean  gOut4Ch            = false; /* true=已与内核握手开启 4 通道直传 [LW, LT, RW, RT] */
static Float64  gHostTicksPerFrame = 0.0;
static uint64_t gZeroOrigin        = 0;
static uint64_t gZeroSeed          = 0;

/* 输出 4 通道 DSP 无锁双缓冲配置与状态 */
static X1EDspConfig gDspCfgSlot[2];
static atomic_uint  gDspCfgIdx      = 0u;
static atomic_uint  gDspCfgGen      = 1u;
static X1EDspState  gDsp;
static Boolean      gDspInited      = false;
#ifndef X1E_MICNS_TEST_IO
static atomic_bool  gWatcherStarted = false;
#endif
static Boolean      gHasLastOutTime = false;
static uint64_t     gLastOutEndTime = 0ULL;

/* 优先读取免密码共享路径 /Users/Shared/X1EAudio/dsp.json，回退系统级 /Library/Preferences/com.x1e.audio.dsp.json */
static const char *resolveDspConfigPath(struct stat *out_st) {
    struct stat st;
    if (stat(X1E_DSP_USER_CONFIG_PATH, &st) == 0) {
        if (out_st) *out_st = st;
        return X1E_DSP_USER_CONFIG_PATH;
    }
    if (stat(X1E_DSP_CONFIG_PATH, &st) == 0) {
        if (out_st) *out_st = st;
        return X1E_DSP_CONFIG_PATH;
    }
    return NULL;
}

static bool loadDspConfigFile(X1EDspConfig *out_cfg) {
    const char *path = resolveDspConfigPath(NULL);
    if (!path) return false;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    char buf[16384];
    ssize_t n = read(fd, buf, sizeof(buf) - 1u);
    close(fd);
    if (n <= 0) return false;
    buf[n] = '\0';
    return x1e_dsp_parse_json(buf, (size_t)n, out_cfg);
}

/* 降噪设备 (kNsDevice) 核心状态（供 watcher 线程与实时输入路径共享） */
static X1eMicNs    gNsCore;
static int         gNsCoreInited = 0;
static atomic_int  gNsActive     = 0;

/* 将 X1EDspConfig 中的 V2.2 麦克风参数转换为 X1eMicNsParams */
static inline X1eMicNsParams micParamsFromDsp(const X1EDspConfig *cfg, X1eMicMixMode fallbackMix) {
    X1eMicNsParams p;
    p.ns_enable   = cfg->mic_ns_enable ? 1 : 0;
    p.ns_strength = cfg->mic_ns_strength;
    p.gain_db     = cfg->mic_gain_db;
    p.vad_gate    = cfg->mic_vad_gate ? 1 : 0;
    p.mute        = cfg->mic_mute ? 1 : 0;
    p.mix_mode    = (cfg->mic_mix_mode <= (uint32_t)X1E_MIC_MIX_DIFF)
                        ? (X1eMicMixMode)cfg->mic_mix_mode
                        : fallbackMix;
    return p;
}

#ifndef X1E_MICNS_TEST_IO
static void publishDspConfig(const X1EDspConfig *cfg) {
    const uint32_t cur  = atomic_load_explicit(&gDspCfgIdx, memory_order_relaxed) & 1u;
    const uint32_t next = cur ^ 1u;
    gDspCfgSlot[next] = *cfg;
    atomic_store_explicit(&gDspCfgIdx, next, memory_order_release);
    atomic_fetch_add_explicit(&gDspCfgGen, 1u, memory_order_release);
}

/* 后台非实时线程原子写入轻量麦克风状态快照（仅活跃时每 ~450 ms 写一次，待机 0 I/O） */
static void writeMicStatusSnapshot(int active, float vad, float nr_db, uint64_t blocks, uint32_t mix_mode) {
    static const char *const kMixNames[4] = { "avg", "ch0", "ch1", "diff" };
    const char *mixStr = kMixNames[mix_mode <= 3u ? mix_mode : 0u];
    const char *tmpPath = "/Users/Shared/X1EAudio/.mic_status.json.tmp";
    int fd = open(tmpPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    char buf[256];
    int n = snprintf(buf, sizeof(buf),
                     "{\"active\":%s,\"vad\":%.3f,\"nr_db\":%.1f,\"blocks\":%llu,\"mix\":\"%s\"}\n",
                     active ? "true" : "false",
                     (double)vad,
                     (double)nr_db,
                     (unsigned long long)blocks,
                     mixStr);
    if (n > 0 && n < (int)sizeof(buf)) {
        (void)write(fd, buf, (size_t)n);
    }
    close(fd);
    (void)rename(tmpPath, X1E_MIC_STATUS_PATH);
}

static void *dspConfigWatcherThread(void *arg) {
    (void)arg;
    const char *last_path = NULL;
    time_t last_sec  = 0;
    long   last_nsec = 0;
    off_t  last_size = -1;
    ino_t  last_ino  = 0;
    unsigned micTick = 0u;
    int lastMicActive = -1;

    struct stat st;
    const char *init_path = resolveDspConfigPath(&st);
    if (init_path) {
        last_path = init_path;
        last_sec  = st.st_mtimespec.tv_sec;
        last_nsec = st.st_mtimespec.tv_nsec;
        last_size = st.st_size;
        last_ino  = st.st_ino;
    }

    for (;;) {
        usleep(150000u); /* 每 150 ms 轻量化轮询配置文件，实现仿 SoundSource 实时丝滑热切换 */
        const char *cur_path = resolveDspConfigPath(&st);
        if (cur_path) {
            if (cur_path != last_path ||
                st.st_mtimespec.tv_sec  != last_sec ||
                st.st_mtimespec.tv_nsec != last_nsec ||
                st.st_size              != last_size ||
                st.st_ino               != last_ino) {
                last_path = cur_path;
                last_sec  = st.st_mtimespec.tv_sec;
                last_nsec = st.st_mtimespec.tv_nsec;
                last_size = st.st_size;
                last_ino  = st.st_ino;
                X1EDspConfig parsed;
                if (loadDspConfigFile(&parsed)) {
                    publishDspConfig(&parsed);
                    os_log(gLog ? gLog : OS_LOG_DEFAULT,
                           "X1EAudioHAL: 150ms 热加载 DSP/Mic 配置成功 (preset=%u bypass=%u xover=%.0fHz mic_ns=%u/%.2f gain=%.1fdB mute=%u)",
                           parsed.preset_id, parsed.bypass, parsed.crossover_hz,
                           parsed.mic_ns_enable, parsed.mic_ns_strength, parsed.mic_gain_db, parsed.mic_mute);
                }
            }
        } else if (last_path != NULL) {
            last_path = NULL;
            last_sec  = 0;
            last_nsec = 0;
            last_size = -1;
            last_ino  = 0;
            X1EDspConfig def;
            x1e_dsp_preset_config(&def, X1E_DSP_PRESET_MACBOOK);
            publishDspConfig(&def);
            os_log(gLog ? gLog : OS_LOG_DEFAULT, "X1EAudioHAL: DSP 配置文件已移除，恢复默认 macbook 预设");
        }

        /* 仅在降噪麦活跃期间每 450 ms 刷新状态快照；停麦瞬间写一次 active=false，待机零磁盘唤醒 */
        const int activeNow = atomic_load(&gNsActive) ? 1 : 0;
        if (activeNow) {
            if (lastMicActive != 1 || (++micTick % 3u) == 0u) {
                writeMicStatusSnapshot(1, gNsCore.s.last_vad, gNsCore.s.last_nr_db,
                                       gNsCore.s.blocks, (uint32_t)gNsCore.mix_mode);
            }
            lastMicActive = 1;
        } else if (lastMicActive != 0) {
            writeMicStatusSnapshot(0, 0.0f, 0.0f, 0u, (uint32_t)gNsCore.mix_mode);
            lastMicActive = 0;
            micTick = 0u;
        }
    }
    return NULL;
}
#endif

static void ensureDspInit(void) {
    if (!gDspInited) {
        X1EDspConfig initCfg;
        if (!loadDspConfigFile(&initCfg)) {
            x1e_dsp_preset_config(&initCfg, X1E_DSP_PRESET_MACBOOK);
        }
        gDspCfgSlot[0] = initCfg;
        gDspCfgSlot[1] = initCfg;
        atomic_store_explicit(&gDspCfgIdx, 0u, memory_order_release);
        atomic_store_explicit(&gDspCfgGen, 1u, memory_order_release);
        x1e_dsp_init(&gDsp, (double)kRate, &initCfg);
        gDspInited = true;
    }
#ifndef X1E_MICNS_TEST_IO
    bool expected = false;
    if (atomic_compare_exchange_strong(&gWatcherStarted, &expected, true)) {
        pthread_t th;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &attr, dspConfigWatcherThread, NULL) != 0) {
            atomic_store(&gWatcherStarted, false);
        }
        pthread_attr_destroy(&attr);
    }
#endif
}

/* 降噪设备 (kNsDevice) 运行期缓冲与时钟状态（gNsCore / gNsActive 声明见上文） */
static uint64_t    gNsAnchorHost = 0;
static uint64_t    gNsSeed       = 0;
static float       gNsRing[kNsRingFrames + kNsProduceFrames - 1u];
static uint64_t    gNsProducedStart = 0;
static uint64_t    gNsProducedEnd   = 0;
static int         gNsProducedValid = 0;
static UInt64      gNsIoCycles      = 0;
static uint64_t    gNsNextTick      = 0;

static uint64_t ticksNow(void) {
    return mach_absolute_time();
}

static double ticksToUs(uint64_t t) {
    return (gHostTicksPerFrame > 0.0) ? ((double)t / (gHostTicksPerFrame * kRate) * 1e6) : 0.0;
}

static X1eMicMixMode resolveMixMode(void) {
    const char *env = getenv("X1E_MICNS_MIX");
    if (env) {
        if (strcmp(env, "ch0") == 0)  return X1E_MIC_MIX_CH0;
        if (strcmp(env, "ch1") == 0)  return X1E_MIC_MIX_CH1;
        if (strcmp(env, "diff") == 0) return X1E_MIC_MIX_DIFF;
        if (strcmp(env, "avg") == 0)  return X1E_MIC_MIX_AVG;
    }
    return (X1eMicMixMode)X1E_MICNS_DEFAULT_MIX;
}

/* ---- 内核服务连接层（支持宿主机测试桩替换） ------------------------------ */

#ifdef X1E_MICNS_TEST_IO
extern X1EAudioControl *x1e_test_ctl;
extern int16_t         *x1e_test_out;
extern int16_t         *x1e_test_in;
extern int              x1e_test_bypass;
extern uint32_t         x1e_test_hal_want;
extern uint32_t         x1e_test_sel_counts[4];

static int connectService(void) {
    if (!x1e_test_ctl || !x1e_test_in) return -1;
    gControl = x1e_test_ctl;
    gOut     = x1e_test_out;
    gIn      = x1e_test_in;
    if (gControl->ticks_per_frame_q32) {
        gHostTicksPerFrame = (Float64)gControl->ticks_per_frame_q32 / 4294967296.0;
    }
    return 0;
}

static kern_return_t callSel(uint32_t selector) {
    if (selector < 4u) x1e_test_sel_counts[selector]++;
    switch (selector) {
    case X1EAudioStartOutput:  x1e_test_hal_want |= 1u; break;
    case X1EAudioStopOutput:   x1e_test_hal_want &= ~1u; break;
    case X1EAudioStartInput:   x1e_test_hal_want |= 2u; break;
    case X1EAudioStopInput:    x1e_test_hal_want &= ~2u; break;
    case X1EAudioEnableOut4Ch: gOut4Ch = true; break;
    case X1EAudioDisableOut4Ch:gOut4Ch = false; break;
    default: return KERN_INVALID_ARGUMENT;
    }
    return KERN_SUCCESS;
}
#define NS_BYPASS x1e_test_bypass
#else
#define NS_BYPASS 0

static int mapMemType(uint32_t type, void **out) {
    mach_vm_address_t addr = 0;
    mach_vm_size_t    size = 0;
    kern_return_t kr = IOConnectMapMemory64(gConnect, type, mach_task_self(), &addr, &size, kIOMapAnywhere);
    if (kr != KERN_SUCCESS) {
        os_log_error(gLog ? gLog : OS_LOG_DEFAULT,
                     "X1EAudioHAL: IOConnectMapMemory64(type=%u) 失败 kr=0x%x", type, kr);
        return -1;
    }
    *out = (void *)(uintptr_t)addr;
    return 0;
}

static int connectService(void) {
    if (gControl) return 0;
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(X1E_AUDIO_CLASS));
    if (!svc) {
        os_log_error(gLog ? gLog : OS_LOG_DEFAULT,
                     "X1EAudioHAL: 未找到 IOService '%{public}s'", X1E_AUDIO_CLASS);
        return -1;
    }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &gConnect);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        os_log_error(gLog ? gLog : OS_LOG_DEFAULT,
                     "X1EAudioHAL: IOServiceOpen 失败 kr=0x%x", kr);
        gConnect = 0;
        return -1;
    }
    void *ctl = NULL, *out = NULL, *in = NULL;
    if (mapMemType(X1EAudioMemoryControl, &ctl) ||
        mapMemType(X1EAudioMemoryOutput,  &out) ||
        mapMemType(X1EAudioMemoryInput,   &in)) {
        IOServiceClose(gConnect);
        gConnect = 0;
        return -1;
    }
    X1EAudioControl *c = (X1EAudioControl *)ctl;
    if (c->magic != X1E_AUDIO_MAGIC || c->version != X1E_AUDIO_VERSION) {
        os_log_error(gLog ? gLog : OS_LOG_DEFAULT,
                     "X1EAudioHAL: ABI 不匹配 magic=0x%x ver=%u", c->magic, c->version);
        IOServiceClose(gConnect);
        gConnect = 0;
        return -1;
    }
    gOut     = (int16_t *)out;
    gIn      = (int16_t *)in;
    gControl = c;
    /* 双向兼容握手：若内核宣告支持 4 通道输出共享环，则自动启用真 4ch 直传 */
    gOut4Ch = false;
    if ((c->reserved0 & X1E_AUDIO_CAP_OUT4CH) != 0u) {
        if (IOConnectCallScalarMethod(gConnect, X1EAudioEnableOut4Ch, NULL, 0, NULL, NULL) == KERN_SUCCESS) {
            gOut4Ch = true;
        }
    }
    if (c->ticks_per_frame_q32) {
        gHostTicksPerFrame = (Float64)c->ticks_per_frame_q32 / 4294967296.0;
    }
    X1EAudioDiag *diag = (X1EAudioDiag *)((uint8_t *)gControl + X1E_AUDIO_DIAG_OFFSET);
    diag->loads += 1;
    diag->volume_milli = (uint32_t)(gVolume * 1000.0f);
    os_log(gLog ? gLog : OS_LOG_DEFAULT,
           "X1EAudioHAL: 已连接 X1EAudio (rate=%u out=%u in=%u state=0x%x out4ch=%u tpf=%.3f)",
           c->rate, c->out_channels, c->in_channels, c->state, gOut4Ch ? 1u : 0u, gHostTicksPerFrame);
    return 0;
}

static kern_return_t callSel(uint32_t selector) {
    return gConnect ? IOConnectCallScalarMethod(gConnect, selector, NULL, 0, NULL, NULL) : KERN_FAILURE;
}
#endif

static void reportNsStats(const char *event) {
    const X1eMicNsStats *s = &gNsCore.s;
    const double us      = s->blocks ? ticksToUs(s->proc_ticks) / (double)s->blocks : 0.0;
    const double audio_s = (double)s->blocks * (double)MICNS_BLOCK / kRate;
    const double cpu     = audio_s > 0.0 ? (ticksToUs(s->proc_ticks) / 1e6 / audio_s * 100.0) : 0.0;
    const double io_us   = s->reads ? ticksToUs(s->read_ticks) / (double)s->reads : 0.0;
    const double nr      = (s->out_squares > 0.0 && s->in_squares > 0.0)
                               ? (10.0 * log10(s->in_squares / s->out_squares))
                               : 0.0;
    os_log_error(gLog ? gLog : OS_LOG_DEFAULT,
                 "X1EAudioNS: %{public}s: reads %llu delivered %llu startup %llu missing %llu blocks %llu "
                 "drops %llu repeats %llu anchors %llu runs %llu lapped %llu excess %llu fill %u "
                 "rnnoise-us %.1f max %.1f cpu %.2f%% read-us %.1f vad %.3f in-over-out-db %.1f cycles %llu",
                 event,
                 (unsigned long long)s->reads, (unsigned long long)s->delivered,
                 (unsigned long long)s->startup, (unsigned long long)s->missing,
                 (unsigned long long)s->blocks, (unsigned long long)s->drops,
                 (unsigned long long)s->repeats, (unsigned long long)s->anchors,
                 (unsigned long long)s->runs, (unsigned long long)s->lapped,
                 (unsigned long long)s->excess, x1e_micns_fill(&gNsCore),
                 us, ticksToUs(s->proc_max_ticks), cpu, io_us,
                 s->blocks ? (s->vad_sum / (double)s->blocks) : 0.0, nr,
                 (unsigned long long)gNsIoCycles);
}

/* ---- 通用格式与增益辅助函数 ---------------------------------------------- */

static AudioStreamBasicDescription makeFormat(UInt32 channels) {
    AudioStreamBasicDescription f;
    memset(&f, 0, sizeof(f));
    f.mSampleRate       = kRate;
    f.mFormatID         = kAudioFormatLinearPCM;
    f.mFormatFlags      = kAudioFormatFlagIsFloat | kAudioFormatFlagsNativeEndian | kAudioFormatFlagIsPacked;
    f.mBytesPerPacket   = 4u * channels;
    f.mFramesPerPacket  = 1u;
    f.mBytesPerFrame    = 4u * channels;
    f.mChannelsPerFrame = channels;
    f.mBitsPerChannel   = 32u;
    return f;
}

static UInt32 latencyFrames(void) {
    return (gControl && gControl->lead_frames) ? gControl->lead_frames : (2u * X1E_AUDIO_PERIOD_FRAMES);
}

static Float32 toDb(Float32 scalar) {
    const Float32 s = scalar < 0.0f ? 0.0f : (scalar > 1.0f ? 1.0f : scalar);
    const Float32 r = 1.0f - s;
    return kMinDb * r * r;
}

static Float32 toScalar(Float32 db) {
    if (db <= kMinDb) return 0.0f;
    if (db >= 0.0f)   return 1.0f;
    return 1.0f - sqrtf(db / kMinDb);
}

static Float32 outputGain(void) {
    if (gMuted || gVolume <= 0.0f) return 0.0f;
    return powf(10.0f, toDb(gVolume) / 20.0f);
}

static Float32 inputGain(void) {
    if (gInMuted || gInVolume <= 0.0f) return 0.0f;
    return powf(10.0f, toDb(gInVolume) / 20.0f);
}

#define REPLY(type, value)                                                       \
    do {                                                                         \
        if (inDataSize < sizeof(type)) return kAudioHardwareBadPropertySizeError;\
        *(type *)outData = (value);                                              \
        *outDataSize = (UInt32)sizeof(type);                                     \
        return 0;                                                                \
    } while (0)

#define REPLY_STR(text) REPLY(CFStringRef, CFSTR(text))

#define REPLY_LIST(n, ...)                                                       \
    do {                                                                         \
        const AudioObjectID l_[] = {__VA_ARGS__};                                \
        UInt32 c_ = (n);                                                         \
        if (c_ * sizeof(AudioObjectID) > inDataSize)                             \
            c_ = inDataSize / (UInt32)sizeof(AudioObjectID);                     \
        memcpy(outData, l_, c_ * sizeof(AudioObjectID));                         \
        *outDataSize = c_ * (UInt32)sizeof(AudioObjectID);                       \
        return 0;                                                                \
    } while (0)

/* ---- IUnknown ----------------------------------------------------------- */

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out);

static ULONG AddRef(void *self) {
    (void)self;
    return atomic_fetch_add(&gRefs, 1) + 1;
}

static ULONG Release(void *self) {
    (void)self;
    UInt32 r = atomic_load(&gRefs);
    if (r) r = atomic_fetch_sub(&gRefs, 1) - 1;
    return r;
}

/* ---- 插件生命周期 -------------------------------------------------------- */

static OSStatus Initialize(AudioServerPlugInDriverRef d, AudioServerPlugInHostRef host) {
    (void)d;
    gHost = host;
    pthread_mutex_lock(&gLock);
    ensureDspInit();
    const int rc = connectService();
    if (!gNsCoreInited) {
        const X1eMicMixMode mode = resolveMixMode();
        gNsCoreInited = (x1e_micns_init(&gNsCore, gControl, gIn, NS_BYPASS, mode, ticksNow) == 0) ? 1 : -1;
    }
    pthread_mutex_unlock(&gLock);
    os_log(gLog ? gLog : OS_LOG_DEFAULT,
           "X1EAudioHAL: Initialize 完成 (service=%{public}s, out4ch=%u, RNNoise=%{public}s, mix=%d)",
           rc == 0 ? "connected" : "deferred",
           gOut4Ch ? 1u : 0u,
           gNsCoreInited > 0 ? "ready" : "passthrough",
           (int)gNsCore.mix_mode);
    return 0;
}

static OSStatus CreateDevice(AudioServerPlugInDriverRef d, CFDictionaryRef desc,
                             const AudioServerPlugInClientInfo *c, AudioObjectID *o) {
    (void)d; (void)desc; (void)c; (void)o;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus DestroyDevice(AudioServerPlugInDriverRef d, AudioObjectID o) {
    (void)d; (void)o;
    return kAudioHardwareUnsupportedOperationError;
}

static OSStatus AddDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o,
                                const AudioServerPlugInClientInfo *c) {
    (void)d; (void)o; (void)c;
    return 0;
}

static OSStatus RemoveDeviceClient(AudioServerPlugInDriverRef d, AudioObjectID o,
                                   const AudioServerPlugInClientInfo *c) {
    (void)d; (void)o; (void)c;
    return 0;
}

static OSStatus PerformDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o,
                                                 UInt64 a, void *i) {
    (void)d; (void)o; (void)a; (void)i;
    return 0;
}

static OSStatus AbortDeviceConfigurationChange(AudioServerPlugInDriverRef d, AudioObjectID o,
                                               UInt64 a, void *i) {
    (void)d; (void)o; (void)a; (void)i;
    return 0;
}

/* ---- 属性查询与修改 ------------------------------------------------------ */

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 inDataSize, UInt32 *outDataSize, void *outData);

static OSStatus GetPropertyDataSize(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                    const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                    UInt32 *size) {
    _Alignas(AudioStreamRangedDescription) UInt8 scratch[1024];
    UInt32 written = 0;
    OSStatus r = GetPropertyData(d, o, pid, a, qs, q, sizeof(scratch), &written, scratch);
    if (r == 0) *size = written;
    return r;
}

static Boolean HasProperty(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                           const AudioObjectPropertyAddress *a) {
    UInt32 size = 0;
    return GetPropertyDataSize(d, o, pid, a, 0, NULL, &size) == 0;
}

static OSStatus IsPropertySettable(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                   const AudioObjectPropertyAddress *a, Boolean *out) {
    *out = ((o == kOutVolume || o == kInVolume) &&
            (a->mSelector == kAudioLevelControlPropertyScalarValue ||
             a->mSelector == kAudioLevelControlPropertyDecibelValue)) ||
           ((o == kOutMute || o == kInMute) && a->mSelector == kAudioBooleanControlPropertyValue) ||
           ((o == kOutStream || o == kInStream || o == kNsInStream) &&
            (a->mSelector == kAudioStreamPropertyVirtualFormat ||
             a->mSelector == kAudioStreamPropertyPhysicalFormat ||
             a->mSelector == kAudioStreamPropertyIsActive)) ||
           ((o == kDevice || o == kNsDevice) &&
            a->mSelector == kAudioDevicePropertyNominalSampleRate);
    return HasProperty(d, o, pid, a) ? 0 : kAudioHardwareUnknownPropertyError;
}

static OSStatus SetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 size, const void *data) {
    (void)d; (void)pid; (void)qs; (void)q;
    if ((o == kOutVolume || o == kInVolume) && size >= sizeof(Float32)) {
        Float32 v = *(const Float32 *)data;
        if (a->mSelector == kAudioLevelControlPropertyDecibelValue) {
            v = toScalar(v);
        } else if (a->mSelector != kAudioLevelControlPropertyScalarValue) {
            return kAudioHardwareUnknownPropertyError;
        }
        const Float32 clamped = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
        Float32 *slot = (o == kOutVolume) ? &gVolume : &gInVolume;
        const Boolean changedVal = (clamped != *slot);
        *slot = clamped;
        if (o == kOutVolume && gControl) {
            X1EAudioDiag *diag = (X1EAudioDiag *)((uint8_t *)gControl + X1E_AUDIO_DIAG_OFFSET);
            diag->volume_milli = (uint32_t)(gVolume * 1000.0f);
            diag->volume_sets += 1;
        }
        if (changedVal && gHost) {
            AudioObjectPropertyAddress changed[2] = {
                {kAudioLevelControlPropertyScalarValue,  kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain},
                {kAudioLevelControlPropertyDecibelValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain}
            };
            gHost->PropertiesChanged(gHost, o, 2, changed);
        }
        return 0;
    }
    if ((o == kOutMute || o == kInMute) && a->mSelector == kAudioBooleanControlPropertyValue && size >= sizeof(UInt32)) {
        const Boolean newMuted = (*(const UInt32 *)data) != 0;
        Boolean *slot = (o == kOutMute) ? &gMuted : &gInMuted;
        const Boolean changedVal = (newMuted != *slot);
        *slot = newMuted;
        if (changedVal && gHost) {
            AudioObjectPropertyAddress changed = {
                kAudioBooleanControlPropertyValue, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
            };
            gHost->PropertiesChanged(gHost, o, 1, &changed);
        }
        return 0;
    }
    if ((o == kOutStream || o == kInStream || o == kNsInStream) &&
        (a->mSelector == kAudioStreamPropertyVirtualFormat || a->mSelector == kAudioStreamPropertyPhysicalFormat)) {
        const AudioStreamBasicDescription *f = (const AudioStreamBasicDescription *)data;
        const UInt32 expectCh = (o == kOutStream) ? X1E_AUDIO_OUT_CHANNELS
                              : (o == kInStream)  ? X1E_AUDIO_IN_CHANNELS
                              : 1u;
        const AudioStreamBasicDescription supported = makeFormat(expectCh);
        return (f && size >= sizeof(*f) &&
                f->mSampleRate == kRate &&
                f->mChannelsPerFrame == expectCh &&
                f->mFormatID == kAudioFormatLinearPCM &&
                (f->mFormatFlags & ~kAudioFormatFlagIsNonInterleaved) == supported.mFormatFlags &&
                f->mBitsPerChannel == 32u)
                   ? 0
                   : kAudioDeviceUnsupportedFormatError;
    }
    if ((o == kOutStream || o == kInStream || o == kNsInStream) &&
        a->mSelector == kAudioStreamPropertyIsActive) {
        return (data && size >= sizeof(UInt32)) ? 0 : kAudioHardwareBadPropertySizeError;
    }
    if ((o == kDevice || o == kNsDevice) && a->mSelector == kAudioDevicePropertyNominalSampleRate) {
        return (data && size >= sizeof(Float64) && *(const Float64 *)data == kRate)
                   ? 0
                   : kAudioDeviceUnsupportedFormatError;
    }
    return kAudioHardwareUnknownPropertyError;
}

static UInt32 ownedObjects(AudioObjectID o, AudioObjectPropertyScope scope, AudioObjectID *list) {
    UInt32 n = 0;
    if (o == kPlugIn) {
        list[n++] = kDevice;
        list[n++] = kNsDevice;
    } else if (o == kDevice) {
        if (scope != kAudioObjectPropertyScopeInput)  list[n++] = kOutStream;
        if (scope != kAudioObjectPropertyScopeOutput) list[n++] = kInStream;
        if (scope != kAudioObjectPropertyScopeInput) {
            list[n++] = kOutVolume;
            list[n++] = kOutMute;
        }
        if (scope != kAudioObjectPropertyScopeOutput) {
            list[n++] = kInVolume;
            list[n++] = kInMute;
        }
    } else if (o == kNsDevice) {
        if (scope != kAudioObjectPropertyScopeOutput) list[n++] = kNsInStream;
    }
    return n;
}

static OSStatus GetPropertyData(AudioServerPlugInDriverRef d, AudioObjectID o, pid_t pid,
                                const AudioObjectPropertyAddress *a, UInt32 qs, const void *q,
                                UInt32 inDataSize, UInt32 *outDataSize, void *outData) {
    (void)d; (void)pid;
    const AudioObjectPropertySelector s = a->mSelector;

    if (o <= kInMute &&
        (s == kAudioObjectPropertyCustomPropertyInfoList ||
         (o == kPlugIn && (s == kAudioPlugInPropertyBoxList || s == kAudioPlugInPropertyClockDeviceList)) ||
         ((o == kInStream || o == kNsInStream) && s == 'taps'))) {
        *outDataSize = 0;
        return 0;
    }

    switch (o) {
    case kPlugIn:
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioPlugInClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kAudioObjectUnknown);
        case kAudioObjectPropertyManufacturer:     REPLY_STR("X1E AudioReach");
        case kAudioPlugInPropertyResourceBundle:   REPLY_STR("");
        case kAudioObjectPropertyOwnedObjects:
        case kAudioPlugInPropertyDeviceList:       REPLY_LIST(2, kDevice, kNsDevice);
        case kAudioPlugInPropertyTranslateUIDToDevice: {
            CFStringRef uid = (qs >= sizeof(CFStringRef) && q) ? *(const CFStringRef *)q : NULL;
            if (uid && CFStringCompare(uid, CFSTR(kDeviceUID), 0) == kCFCompareEqualTo)
                REPLY(AudioObjectID, kDevice);
            if (uid && CFStringCompare(uid, CFSTR(kNsDeviceUID), 0) == kCFCompareEqualTo)
                REPLY(AudioObjectID, kNsDevice);
            REPLY(AudioObjectID, kAudioObjectUnknown);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }

    case kDevice:
        switch (s) {
        case kAudioObjectPropertyBaseClass:                     REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:                         REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner:                         REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName:                          REPLY_STR("Yoga Slim 7x Audio");
        case kAudioObjectPropertyManufacturer:                  REPLY_STR("Qualcomm AudioReach");
        case kAudioDevicePropertyDeviceUID:                     REPLY_STR(kDeviceUID);
        case kAudioDevicePropertyModelUID:                      REPLY_STR(kModelUID);
        case kAudioObjectPropertyModelName:                     REPLY_STR("Yoga Slim 7x Built-in Audio");
        case kAudioObjectPropertySerialNumber:                  REPLY_STR("X1E80100-01");
        case kAudioObjectPropertyFirmwareVersion:               REPLY_STR("1.0");
        case kAudioObjectPropertyIdentify:                      REPLY(UInt32, 0);
        case kAudioObjectPropertyElementName:                   REPLY_STR("");
        case 'accs':                                            REPLY(UInt32, 0);
        case 'auto':                                            REPLY(UInt32, 0);
        case kAudioDevicePropertyConfigurationApplication:      REPLY_STR("com.apple.audio.AudioMIDISetup");
        case kAudioDevicePropertyTransportType:                 REPLY(UInt32, kAudioDeviceTransportTypeBuiltIn);
        case kAudioDevicePropertyRelatedDevices:                REPLY(AudioObjectID, kDevice);
        case kAudioDevicePropertyClockDomain:                   REPLY(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive:                 REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning:               REPLY(UInt32, atomic_load(&gRawUsers) > 0 ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:      REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:REPLY(UInt32, 1);
        case kAudioDevicePropertyLatency:                       REPLY(UInt32, latencyFrames());
        case kAudioDevicePropertySafetyOffset:                  REPLY(UInt32, latencyFrames() + 2u * X1E_AUDIO_PERIOD_FRAMES);
        case kAudioDevicePropertyNominalSampleRate:             REPLY(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r = {kRate, kRate};
            REPLY(AudioValueRange, r);
        }
        case kAudioDevicePropertyIsHidden:                      REPLY(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod:           REPLY(UInt32, kZeroPeriod);
        case kAudioDevicePropertyClockIsStable:                 REPLY(UInt32, 1);
        case kAudioDevicePropertyClockAlgorithm:                REPLY(UInt32, kAudioDeviceClockAlgorithmRaw);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            if (inDataSize < 2u * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            ((UInt32 *)outData)[0] = 1u;
            ((UInt32 *)outData)[1] = 2u;
            *outDataSize = (UInt32)(2u * sizeof(UInt32));
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 ch = (a->mScope == kAudioObjectPropertyScopeInput)
                                  ? X1E_AUDIO_IN_CHANNELS : X1E_AUDIO_OUT_CHANNELS;
            const UInt32 bytes = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                          ch * sizeof(AudioChannelDescription));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, bytes);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = ch;
            l->mChannelDescriptions[0].mChannelLabel = (ch == 1u) ? kAudioChannelLabel_Mono : kAudioChannelLabel_Left;
            if (ch >= 2u) l->mChannelDescriptions[1].mChannelLabel = kAudioChannelLabel_Right;
            *outDataSize = bytes;
            return 0;
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
        case kAudioObjectPropertyControlList: {
            AudioObjectID list[6];
            UInt32 n = ownedObjects(kDevice, a->mScope, list), out = 0;
            for (UInt32 i = 0; i < n; ++i) {
                const Boolean isCtrl = (list[i] == kOutVolume || list[i] == kOutMute ||
                                        list[i] == kInVolume  || list[i] == kInMute);
                if (s == kAudioDevicePropertyStreams && isCtrl) continue;
                if (s == kAudioObjectPropertyControlList && !isCtrl) continue;
                if ((out + 1u) * sizeof(AudioObjectID) > inDataSize) break;
                ((AudioObjectID *)outData)[out++] = list[i];
            }
            *outDataSize = out * (UInt32)sizeof(AudioObjectID);
            return 0;
        }
        default: return kAudioHardwareUnknownPropertyError;
        }

    case kNsDevice: {
        const Boolean isInputScope = (a->mScope != kAudioObjectPropertyScopeOutput);
        switch (s) {
        case kAudioObjectPropertyBaseClass:                     REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:                         REPLY(AudioClassID, kAudioDeviceClassID);
        case kAudioObjectPropertyOwner:                         REPLY(AudioObjectID, kPlugIn);
        case kAudioObjectPropertyName:                          REPLY_STR(kNsDeviceName);
        case kAudioObjectPropertyModelName:                     REPLY_STR(kNsDeviceName);
        case kAudioObjectPropertyManufacturer:                  REPLY_STR("Qualcomm AudioReach (RNNoise)");
        case kAudioDevicePropertyDeviceUID:                     REPLY_STR(kNsDeviceUID);
        case kAudioDevicePropertyModelUID:                      REPLY_STR(kNsModelUID);
        case kAudioObjectPropertySerialNumber:                  REPLY_STR("X1E80100-NS-01");
        case kAudioObjectPropertyFirmwareVersion:               REPLY_STR("1.0");
        case kAudioObjectPropertyIdentify:                      REPLY(UInt32, 0);
        case kAudioObjectPropertyElementName:                   REPLY_STR("");
        case 'accs':                                            REPLY(UInt32, 0);
        case 'auto':                                            REPLY(UInt32, 0);
        case kAudioDevicePropertyConfigurationApplication:      REPLY_STR("com.apple.audio.AudioMIDISetup");
        case kAudioDevicePropertyTransportType:                 REPLY(UInt32, kAudioDeviceTransportTypeVirtual);
        case kAudioDevicePropertyRelatedDevices:                REPLY(AudioObjectID, kNsDevice);
        case kAudioDevicePropertyClockDomain:                   REPLY(UInt32, 0);
        case kAudioDevicePropertyDeviceIsAlive:                 REPLY(UInt32, 1);
        case kAudioDevicePropertyDeviceIsRunning:               REPLY(UInt32, atomic_load(&gNsUsers) > 0 ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultDevice:      REPLY(UInt32, isInputScope ? 1u : 0u);
        case kAudioDevicePropertyDeviceCanBeDefaultSystemDevice:REPLY(UInt32, 0u);
        case kAudioDevicePropertyLatency:                       REPLY(UInt32, isInputScope ? kNsLatency : 0u);
        case kAudioDevicePropertySafetyOffset:                  REPLY(UInt32, 0u);
        case kAudioDevicePropertyNominalSampleRate:             REPLY(Float64, kRate);
        case kAudioDevicePropertyAvailableNominalSampleRates: {
            AudioValueRange r = {kRate, kRate};
            REPLY(AudioValueRange, r);
        }
        case kAudioDevicePropertyIsHidden:                      REPLY(UInt32, 0);
        case kAudioDevicePropertyZeroTimeStampPeriod:           REPLY(UInt32, kNsZeroPeriod);
        case kAudioDevicePropertyClockIsStable:                 REPLY(UInt32, 1);
        case kAudioDevicePropertyClockAlgorithm:                REPLY(UInt32, kAudioDeviceClockAlgorithmRaw);
        case kAudioDevicePropertyPreferredChannelsForStereo: {
            if (inDataSize < 2u * sizeof(UInt32)) return kAudioHardwareBadPropertySizeError;
            ((UInt32 *)outData)[0] = 1u;
            ((UInt32 *)outData)[1] = 1u;
            *outDataSize = (UInt32)(2u * sizeof(UInt32));
            return 0;
        }
        case kAudioDevicePropertyPreferredChannelLayout: {
            const UInt32 bytes = (UInt32)(offsetof(AudioChannelLayout, mChannelDescriptions) +
                                          sizeof(AudioChannelDescription));
            if (inDataSize < bytes) return kAudioHardwareBadPropertySizeError;
            AudioChannelLayout *l = (AudioChannelLayout *)outData;
            memset(l, 0, bytes);
            l->mChannelLayoutTag = kAudioChannelLayoutTag_UseChannelDescriptions;
            l->mNumberChannelDescriptions = 1u;
            l->mChannelDescriptions[0].mChannelLabel = kAudioChannelLabel_Mono;
            *outDataSize = bytes;
            return 0;
        }
        case kAudioObjectPropertyOwnedObjects:
        case kAudioDevicePropertyStreams:
            if (a->mScope == kAudioObjectPropertyScopeOutput) {
                *outDataSize = 0;
                return 0;
            }
            REPLY_LIST(1, kNsInStream);
        case kAudioObjectPropertyControlList:
            *outDataSize = 0;
            return 0;
        default: return kAudioHardwareUnknownPropertyError;
        }
    }

    case kOutStream:
    case kInStream:
    case kNsInStream: {
        const UInt32 ch = (o == kOutStream) ? X1E_AUDIO_OUT_CHANNELS
                        : (o == kInStream)  ? X1E_AUDIO_IN_CHANNELS
                        : 1u;
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioObjectClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioStreamClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, (o == kNsInStream) ? kNsDevice : kDevice);
        case kAudioObjectPropertyName:
            if (o == kOutStream)  REPLY_STR("Yoga Slim 7x Speakers");
            if (o == kInStream)   REPLY_STR("Yoga Slim 7x Microphones");
            REPLY_STR(kNsDeviceName);
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioStreamPropertyIsActive:         REPLY(UInt32, 1);
        case kAudioStreamPropertyDirection:        REPLY(UInt32, (o == kOutStream) ? 0u : 1u);
        case kAudioStreamPropertyTerminalType:
            REPLY(UInt32, (o == kOutStream) ? kAudioStreamTerminalTypeSpeaker : kAudioStreamTerminalTypeMicrophone);
        case kAudioStreamPropertyStartingChannel:  REPLY(UInt32, 1);
        case kAudioStreamPropertyLatency:          REPLY(UInt32, 0);
        case kAudioStreamPropertyVirtualFormat:
        case kAudioStreamPropertyPhysicalFormat:   REPLY(AudioStreamBasicDescription, makeFormat(ch));
        case kAudioStreamPropertyAvailableVirtualFormats:
        case kAudioStreamPropertyAvailablePhysicalFormats: {
            AudioStreamRangedDescription r = {makeFormat(ch), {kRate, kRate}};
            REPLY(AudioStreamRangedDescription, r);
        }
        default: return kAudioHardwareUnknownPropertyError;
        }
    }

    case kOutVolume:
    case kInVolume: {
        const Float32 curVol = (o == kOutVolume) ? gVolume : gInVolume;
        const AudioObjectPropertyScope cScope =
            (o == kOutVolume) ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput;
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioLevelControlClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioVolumeControlClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioControlPropertyScope:           REPLY(AudioObjectPropertyScope, cScope);
        case kAudioControlPropertyElement:         REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioLevelControlPropertyScalarValue:  REPLY(Float32, curVol);
        case kAudioLevelControlPropertyDecibelValue: REPLY(Float32, toDb(curVol));
        case kAudioLevelControlPropertyDecibelRange: {
            AudioValueRange r = {kMinDb, 0.0};
            REPLY(AudioValueRange, r);
        }
        case kAudioLevelControlPropertyConvertScalarToDecibels:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toDb(*(Float32 *)outData);
            *outDataSize = (UInt32)sizeof(Float32);
            return 0;
        case kAudioLevelControlPropertyConvertDecibelsToScalar:
            if (inDataSize < sizeof(Float32)) return kAudioHardwareBadPropertySizeError;
            *(Float32 *)outData = toScalar(*(Float32 *)outData);
            *outDataSize = (UInt32)sizeof(Float32);
            return 0;
        default: return kAudioHardwareUnknownPropertyError;
        }
    }

    case kOutMute:
    case kInMute: {
        const Boolean curMuted = (o == kOutMute) ? gMuted : gInMuted;
        const AudioObjectPropertyScope cScope =
            (o == kOutMute) ? kAudioObjectPropertyScopeOutput : kAudioObjectPropertyScopeInput;
        switch (s) {
        case kAudioObjectPropertyBaseClass:        REPLY(AudioClassID, kAudioBooleanControlClassID);
        case kAudioObjectPropertyClass:            REPLY(AudioClassID, kAudioMuteControlClassID);
        case kAudioObjectPropertyOwner:            REPLY(AudioObjectID, kDevice);
        case kAudioObjectPropertyOwnedObjects:     *outDataSize = 0; return 0;
        case kAudioControlPropertyScope:           REPLY(AudioObjectPropertyScope, cScope);
        case kAudioControlPropertyElement:         REPLY(AudioObjectPropertyElement, kAudioObjectPropertyElementMain);
        case kAudioBooleanControlPropertyValue:    REPLY(UInt32, curMuted ? 1u : 0u);
        default: return kAudioHardwareUnknownPropertyError;
        }
    }

    default:
        return kAudioHardwareBadObjectError;
    }
}

/* ---- IO 生命周期与分方向引用计数 ----------------------------------------- */

static OSStatus StartIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d;
    if (o != kDevice && o != kNsDevice) return kAudioHardwareBadObjectError;

    pthread_mutex_lock(&gLock);
    OSStatus r = 0;

    if (connectService() != 0 || !gControl) {
        r = kAudioHardwareNotRunningError;
    } else if (o == kDevice) {
        const unsigned rawPrev = atomic_load(&gRawUsers);
        const unsigned nsPrev  = atomic_load(&gNsUsers);
        if (rawPrev == 0u) {
            ensureDspInit();
            gHasLastOutTime = false;
            const uint32_t st = gControl->state;
            /* 每次开启输出前重申 4ch 握手，防止 killall coreaudiod 时旧进程延迟 clientClose() 误清零内核 out4chActive */
            if (gOut4Ch) (void)callSel(X1EAudioEnableOut4Ch);
            if (st & X1EAudioOutputReady) (void)callSel(X1EAudioStartOutput);
            /* 仅当降噪麦尚未开启输入采集时触发 StartInput */
            if (nsPrev == 0u && (st & X1EAudioInputReady)) (void)callSel(X1EAudioStartInput);
            const uint64_t host   = mach_absolute_time();
            const uint64_t anchor = gControl->out_anchor_host;
            gZeroOrigin = (host > anchor && gHostTicksPerFrame > 0.0)
                              ? (uint64_t)((Float64)(host - anchor) / gHostTicksPerFrame)
                              : 0ULL;
            gZeroSeed++;
        }
        atomic_store(&gRawUsers, rawPrev + 1u);
    } else {
        /* kNsDevice：只管理输入通道与 RNNoise，绝不干扰扬声器输出 */
        const unsigned rawPrev = atomic_load(&gRawUsers);
        const unsigned nsPrev  = atomic_load(&gNsUsers);
        const uint32_t st      = gControl->state;
        if (!gIn || !(st & X1EAudioInputReady)) {
            r = kAudioHardwareNotRunningError;
        } else {
            if (nsPrev == 0u) {
                if (rawPrev == 0u) (void)callSel(X1EAudioStartInput);
                gNsCore.bypass   = NS_BYPASS;
                gNsCore.mix_mode = resolveMixMode();
                if (x1e_micns_start(&gNsCore, gControl, gIn) != 0) {
                    os_log_error(gLog ? gLog : OS_LOG_DEFAULT,
                                 "X1EAudioNS: RNNoise 初始化失败，降级为直通模式");
                }
                /* 启动瞬间立即同步当前 dsp.json 的麦克风热调参数 */
                const uint32_t gen = atomic_load_explicit(&gDspCfgGen, memory_order_acquire);
                const uint32_t idx = atomic_load_explicit(&gDspCfgIdx, memory_order_acquire) & 1u;
                const X1eMicNsParams mp = micParamsFromDsp(&gDspCfgSlot[idx], resolveMixMode());
                x1e_micns_apply_params(&gNsCore, &mp, gen);
                gNsProducedValid = 0;
                gNsProducedStart = 0;
                gNsProducedEnd   = 0;
                memset(gNsRing, 0, sizeof(gNsRing));
                gNsIoCycles   = 0;
                gNsNextTick   = 0;
                gNsAnchorHost = mach_absolute_time();
                gNsSeed++;
                atomic_store(&gNsActive, 1);
            }
            atomic_store(&gNsUsers, nsPrev + 1u);
            os_log(gLog ? gLog : OS_LOG_DEFAULT,
                   "X1EAudioNS: StartIO client=%u nsUsers=%u rawUsers=%u mix=%d",
                   (unsigned)client, nsPrev + 1u, rawPrev, (int)gNsCore.mix_mode);
        }
    }

    pthread_mutex_unlock(&gLock);
    return r;
}

static OSStatus StopIO(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client) {
    (void)d;
    if (o != kDevice && o != kNsDevice) return kAudioHardwareBadObjectError;

    pthread_mutex_lock(&gLock);
    if (o == kDevice) {
        const unsigned rawCur = atomic_load(&gRawUsers);
        if (rawCur > 0u) {
            const unsigned rawNext = rawCur - 1u;
            atomic_store(&gRawUsers, rawNext);
            if (rawNext == 0u) {
                (void)callSel(X1EAudioStopOutput);
                /* 若降噪麦仍在使用中，保留硬件录音通道继续运行 */
                if (atomic_load(&gNsUsers) == 0u) {
                    (void)callSel(X1EAudioStopInput);
                }
            }
        }
    } else {
        const unsigned nsCur = atomic_load(&gNsUsers);
        if (nsCur > 0u) {
            const unsigned nsNext = nsCur - 1u;
            atomic_store(&gNsUsers, nsNext);
            if (nsNext == 0u) {
                atomic_store(&gNsActive, 0);
                reportNsStats("stop");
                x1e_micns_free(&gNsCore);
                /* 仅当原设备也不再活跃时才停硬件输入，绝不触碰扬声器输出 */
                if (atomic_load(&gRawUsers) == 0u) {
                    (void)callSel(X1EAudioStopInput);
                }
            }
            os_log(gLog ? gLog : OS_LOG_DEFAULT,
                   "X1EAudioNS: StopIO client=%u nsUsers=%u rawUsers=%u",
                   (unsigned)client, nsNext, atomic_load(&gRawUsers));
        }
    }
    pthread_mutex_unlock(&gLock);
    return 0;
}

static OSStatus GetZeroTimeStamp(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                 Float64 *sampleTime, UInt64 *hostTime, UInt64 *seed) {
    (void)d; (void)client;
    if (gHostTicksPerFrame <= 0.0) return kAudioHardwareNotRunningError;

    if (o == kNsDevice) {
        if (!atomic_load(&gNsActive)) return kAudioHardwareNotRunningError;
        const uint64_t now    = mach_absolute_time();
        const Float64  period = gHostTicksPerFrame * (Float64)kNsZeroPeriod;
        const uint64_t wraps  = (now > gNsAnchorHost)
                                    ? (uint64_t)((Float64)(now - gNsAnchorHost) / period)
                                    : 0ULL;
        *sampleTime = (Float64)(wraps * (uint64_t)kNsZeroPeriod);
        *hostTime   = gNsAnchorHost + (uint64_t)((Float64)wraps * period);
        *seed       = 1ULL + gNsSeed;
        return 0;
    }

    if (!gControl) return kAudioHardwareNotRunningError;
    const uint64_t anchor = gControl->out_anchor_host;
    const uint64_t now    = mach_absolute_time();
    const Float64  period = gHostTicksPerFrame * (Float64)kZeroPeriod;
    const uint64_t origin = anchor + (uint64_t)((Float64)gZeroOrigin * gHostTicksPerFrame);
    const uint64_t wraps  = (now > origin) ? (uint64_t)((Float64)(now - origin) / period) : 0ULL;
    *sampleTime = (Float64)(gZeroOrigin + wraps * (uint64_t)kZeroPeriod);
    *hostTime   = origin + (uint64_t)((Float64)wraps * period);
    *seed       = 1ULL + gZeroSeed;
    return 0;
}

static OSStatus WillDoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                  UInt32 op, Boolean *will, Boolean *inPlace) {
    (void)d; (void)client;
    if (o == kNsDevice) {
        *will = (op == kAudioServerPlugInIOOperationReadInput);
    } else {
        *will = (op == kAudioServerPlugInIOOperationWriteMix ||
                 op == kAudioServerPlugInIOOperationReadInput);
    }
    *inPlace = true;
    return 0;
}

static OSStatus BeginIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                                 UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    return 0;
}

/* 有符号 16 位饱和累加（支持多客户端在同一采样窗口无损混音，不互相覆盖丢音） */
static inline int16_t satAddS16(int16_t a, int16_t b) {
    int32_t s = (int32_t)a + (int32_t)b;
    if (s >  32767) return  32767;
    if (s < -32768) return -32768;
    return (int16_t)s;
}

/* 按样本时间索引填充降噪输出环 [gNsProducedEnd, end)，保证多客户端读取同一时间窗口一致 */
static void nsProduce(uint64_t end) {
    while (gNsProducedEnd < end) {
        const uint32_t at        = (uint32_t)gNsProducedEnd & (kNsRingFrames - 1u);
        const uint64_t remaining = end - gNsProducedEnd;
        const uint32_t n         = remaining > kNsProduceFrames ? kNsProduceFrames : (uint32_t)remaining;
        (void)x1e_micns_read(&gNsCore, gNsRing + at, n);
        if (at + n > kNsRingFrames) {
            memcpy(gNsRing, gNsRing + kNsRingFrames, (size_t)(at + n - kNsRingFrames) * sizeof(*gNsRing));
        }
        gNsProducedEnd += n;
    }
}

static OSStatus DoIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, AudioObjectID stream,
                              UInt32 client, UInt32 op, UInt32 frames,
                              const AudioServerPlugInIOCycleInfo *info, void *mainBuf, void *secBuf) {
    (void)d; (void)client; (void)secBuf;
    if (!mainBuf || !frames) return 0;

    /* 降噪设备实时输入路径 */
    if (o == kNsDevice) {
        if (op != kAudioServerPlugInIOOperationReadInput || stream != kNsInStream) return 0;
        if (frames > kNsRingFrames) return kAudioHardwareBadPropertySizeError;
        Float32 *dst = (Float32 *)mainBuf;
        if (!atomic_load(&gNsActive) || !gControl || !gIn || !info) {
            memset(dst, 0, (size_t)frames * sizeof(*dst));
            return 0;
        }
        const Float64 t = info->mInputTime.mSampleTime;
        if (!(t >= 0.0 && t < 0x1p64)) {
            memset(dst, 0, (size_t)frames * sizeof(*dst));
            return 0;
        }
        const uint64_t start = (uint64_t)t;
        if (start > UINT64_MAX - frames) {
            memset(dst, 0, (size_t)frames * sizeof(*dst));
            return 0;
        }
        const uint64_t end = start + frames;
        /* 无锁检查 150ms 热更新版本号，将最新降噪强度/增益/VAD门限/静音实时同步到 gNsCore */
        const uint32_t micGen = atomic_load_explicit(&gDspCfgGen, memory_order_acquire);
        if (micGen != gNsCore.applied_gen) {
            const uint32_t idx = atomic_load_explicit(&gDspCfgIdx, memory_order_acquire) & 1u;
            const X1eMicNsParams mp = micParamsFromDsp(&gDspCfgSlot[idx], gNsCore.mix_mode);
            x1e_micns_apply_params(&gNsCore, &mp, micGen);
        }
        if (!gNsProducedValid ||
            (start > gNsProducedEnd && start - gNsProducedEnd > kNsRingFrames / 2u) ||
            (end < gNsProducedEnd && gNsProducedEnd - end > kNsRingFrames / 2u)) {
            gNsProducedStart = gNsProducedEnd = start;
            gNsProducedValid = 1;
        }
        if (end > gNsProducedEnd) nsProduce(end);
        if (gNsProducedEnd - gNsProducedStart > kNsRingFrames) {
            gNsProducedStart = gNsProducedEnd - kNsRingFrames;
        }
        for (UInt32 i = 0; i < frames; ++i) {
            const uint64_t s = start + i;
            dst[i] = (s >= gNsProducedStart) ? gNsRing[(uint32_t)s & (kNsRingFrames - 1u)] : 0.0f;
        }
        ++gNsIoCycles;
        const uint64_t now = mach_absolute_time();
        if (!gNsNextTick) {
            gNsNextTick = now + (uint64_t)(gHostTicksPerFrame * kRate * 2.0);
        } else if (now >= gNsNextTick) {
            reportNsStats(gNsCore.s.reads < 400u ? "first" : "tick");
            gNsNextTick = now + (uint64_t)(gHostTicksPerFrame * kRate * 30.0);
        }
        return 0;
    }

    /* 原设备 (kDevice) 实时输出混音与原始双麦采集路径 */
    if (!gControl || !info) return 0;
    X1EAudioDiag *diag = (X1EAudioDiag *)((uint8_t *)gControl + X1E_AUDIO_DIAG_OFFSET);
    if (op == kAudioServerPlugInIOOperationWriteMix && stream == kOutStream && gOut) {
        const Float32 *src = (const Float32 *)mainBuf;
        uint64_t t = (uint64_t)info->mOutputTime.mSampleTime;
        const Float32 g = outputGain();

        /* 无锁检查热更新配置版本号（仅 1 次 atomic acquire） */
        const uint32_t gen = atomic_load_explicit(&gDspCfgGen, memory_order_acquire);
        if (gen != gDsp.applied_gen) {
            const uint32_t idx = atomic_load_explicit(&gDspCfgIdx, memory_order_acquire) & 1u;
            const X1EDspConfig cfg = gDspCfgSlot[idx];
            x1e_dsp_apply_config(&gDsp, &cfg, gen);
        } else if (!gHasLastOutTime || t < gLastOutEndTime || (t - gLastOutEndTime) > 4800ULL) {
            /* 仅在首次启动或发生 >100 ms 流跳变/重启时重置滤波器并 5 ms 淡入，避免微小时间抖动误触发破音 */
            x1e_dsp_reset_state(&gDsp);
        }

        /* 固定栈缓冲 128 帧分块执行双精度 DSP（实时线程零堆分配、零锁） */
        const UInt32 kChunk = 128u;
        int16_t tmp4[128u * 4u];
        int16_t tmp2[128u * 2u];
        UInt32 done = 0u;
        Float32 peak = 0.0f;
        Float32 chPeak[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

        while (done < frames) {
            const UInt32 n = (frames - done > kChunk) ? kChunk : (frames - done);
            if (gOut4Ch) {
                x1e_dsp_process_4ch(&gDsp, src + 2u * done, n, g, tmp4);
                for (UInt32 i = 0; i < n; ++i) {
                    int16_t *dst = gOut + 4u * ((t + i) % X1E_AUDIO_RING_FRAMES);
                    dst[0] = satAddS16(dst[0], tmp4[4u * i + 0u]);
                    dst[1] = satAddS16(dst[1], tmp4[4u * i + 1u]);
                    dst[2] = satAddS16(dst[2], tmp4[4u * i + 2u]);
                    dst[3] = satAddS16(dst[3], tmp4[4u * i + 3u]);
                }
            } else {
                /* 连接到旧内核时的 2ch 降级模式 */
                x1e_dsp_process_2ch_fallback(&gDsp, src + 2u * done, n, g, tmp2);
                for (UInt32 i = 0; i < n; ++i) {
                    int16_t *dst = gOut + 2u * ((t + i) % X1E_AUDIO_RING_FRAMES);
                    dst[0] = satAddS16(dst[0], tmp2[2u * i + 0u]);
                    dst[1] = satAddS16(dst[1], tmp2[2u * i + 1u]);
                }
            }
            for (uint32_t c = 0; c < 4u; ++c) {
                if (gDsp.ch_peak[c] > chPeak[c]) chPeak[c] = gDsp.ch_peak[c];
                if (gDsp.ch_peak[c] > peak) peak = gDsp.ch_peak[c];
            }
            done += n;
            t += n;
        }

        gHasLastOutTime = true;
        gLastOutEndTime = t;

        const uint32_t pk = (uint32_t)(fminf(peak, 1.0f) * 32767.0f);
        if (pk > diag->mix_peak) diag->mix_peak = pk;
        diag->dsp_active       = gDsp.cfg.bypass ? 0u : (gOut4Ch ? 1u : 2u);
        diag->dsp_preset_id    = gDsp.cfg.preset_id;
        diag->dsp_cfg_gen      = gDsp.applied_gen;
        diag->dsp_limiter_hits = gDsp.limiter_hits;
        for (uint32_t c = 0; c < 4u; ++c) {
            diag->dsp_ch_peak[c] = (uint32_t)(fminf(chPeak[c], 1.0f) * 32767.0f);
        }
        diag->writes += 1;
        diag->frames_total += frames;
        if (t > gControl->out_written) gControl->out_written = t;
        gControl->out_written_host = mach_absolute_time();
    } else if (op == kAudioServerPlugInIOOperationReadInput && stream == kInStream && gIn) {
        Float32 *dst = (Float32 *)mainBuf;
        uint64_t t = (uint64_t)info->mInputTime.mSampleTime;
        const uint64_t written = __atomic_load_n(&gControl->in_written, __ATOMIC_ACQUIRE);
        if (t + frames > written) diag->in_misses += 1;
        /* 同步支持全局一键闭麦与前置增益（确保切换原始双麦时闭麦按钮依然 100% 有效） */
        const uint32_t cfgIdx = atomic_load_explicit(&gDspCfgIdx, memory_order_acquire) & 1u;
        const uint32_t rawMuted = gDspCfgSlot[cfgIdx].mic_mute;
        const Float32 ig = inputGain();
        const float rawGain = (rawMuted || ig <= 0.0f) ? 0.0f : powf(10.0f, gDspCfgSlot[cfgIdx].mic_gain_db * 0.05f) * ig;
        if (rawMuted || ig <= 0.0f) {
            memset(dst, 0, (size_t)frames * 2u * sizeof(*dst));
        } else {
            for (UInt32 i = 0; i < frames; ++i, ++t) {
                if (t < written) {
                    const int16_t *src = gIn + 2u * (t % X1E_AUDIO_RING_FRAMES);
                    float l = ((Float32)src[0] / 32768.0f) * rawGain;
                    float r = ((Float32)src[1] / 32768.0f) * rawGain;
                    if (l > 1.0f) l = 1.0f; else if (l < -1.0f) l = -1.0f;
                    if (r > 1.0f) r = 1.0f; else if (r < -1.0f) r = -1.0f;
                    dst[2u * i]      = l;
                    dst[2u * i + 1u] = r;
                } else {
                    dst[2u * i]      = 0.0f;
                    dst[2u * i + 1u] = 0.0f;
                }
            }
        }
    }
    return 0;
}

static OSStatus EndIOOperation(AudioServerPlugInDriverRef d, AudioObjectID o, UInt32 client,
                               UInt32 op, UInt32 frames, const AudioServerPlugInIOCycleInfo *info) {
    (void)d; (void)o; (void)client; (void)op; (void)frames; (void)info;
    return 0;
}

/* ---- COM 虚表与工厂入口 -------------------------------------------------- */

static AudioServerPlugInDriverInterface gInterface = {
    NULL,
    QueryInterface,
    AddRef,
    Release,
    Initialize,
    CreateDevice,
    DestroyDevice,
    AddDeviceClient,
    RemoveDeviceClient,
    PerformDeviceConfigurationChange,
    AbortDeviceConfigurationChange,
    HasProperty,
    IsPropertySettable,
    GetPropertyDataSize,
    GetPropertyData,
    SetPropertyData,
    StartIO,
    StopIO,
    GetZeroTimeStamp,
    WillDoIOOperation,
    BeginIOOperation,
    DoIOOperation,
    EndIOOperation
};
static AudioServerPlugInDriverInterface *gInterfacePtr = &gInterface;

static HRESULT QueryInterface(void *self, REFIID uuid, LPVOID *out) {
    CFUUIDRef requested = CFUUIDCreateFromUUIDBytes(NULL, uuid);
    HRESULT r = E_NOINTERFACE;
    if (CFEqual(requested, IUnknownUUID) || CFEqual(requested, kAudioServerPlugInDriverInterfaceUUID)) {
        AddRef(self);
        *out = &gInterfacePtr;
        r = S_OK;
    }
    CFRelease(requested);
    return r;
}

__attribute__((visibility("default")))
void *X1EAudio_Create(CFAllocatorRef allocator, CFUUIDRef type) {
    (void)allocator;
    if (!CFEqual(type, kAudioServerPlugInTypeUUID)) return NULL;
    if (!gLog) gLog = os_log_create("com.x1e.audio.hal", "plugin");
    if (gHostTicksPerFrame <= 0.0) {
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        gHostTicksPerFrame = (1e9 / kRate) * (Float64)tb.denom / (Float64)tb.numer;
    }
    return &gInterfacePtr;
}
