/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Yoga Slim 7x 实机音频探针：
 *   1) 校验原设备与降噪设备属性加载情况
 *   2) 录制 3 秒原始双麦，计算 L/R RMS、Peak、相关系数（排查双麦相位/反相）
 *   3) 录制 3 秒降噪单麦，计算输出 RMS、Peak 与回调完整性
 *   4) 并发防误杀实测：原设备运行期间启停降噪麦，验证原设备 IO 全程不断流
 */
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    atomic_uint_least64_t callbacks;
    atomic_uint_least64_t frames;
    atomic_uint_least64_t nan_count;
    double sum_l2, sum_r2, sum_lr;
    double sum_mono2;
    double peak_l, peak_r, peak_mono;
    uint64_t nz_l, nz_r, nz_mono;
    int is_stereo;
} CaptureStats;

static double to_dbfs(double rms) {
    if (rms <= 1e-9) return -180.0;
    return 20.0 * log10(rms);
}

static AudioDeviceID find_device_by_uid(const char *uid_cstr) {
    AudioObjectPropertyAddress addr = {
        kAudioHardwarePropertyTranslateUIDToDevice,
        kAudioObjectPropertyScopeGlobal,
        kAudioObjectPropertyElementMain
    };
    CFStringRef uid = CFStringCreateWithCString(NULL, uid_cstr, kCFStringEncodingUTF8);
    AudioDeviceID dev = kAudioObjectUnknown;
    UInt32 size = sizeof(dev);
    OSStatus st = AudioObjectGetPropertyData(kAudioObjectSystemObject, &addr, sizeof(uid), &uid, &size, &dev);
    CFRelease(uid);
    return (st == noErr) ? dev : kAudioObjectUnknown;
}

static void print_device_info(const char *label, AudioDeviceID dev) {
    Float64 rate = 0.0;
    UInt32 latency_in = 0, size = 0;
    AudioObjectPropertyAddress a_rate = {
        kAudioDevicePropertyNominalSampleRate, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain
    };
    size = sizeof(rate);
    AudioObjectGetPropertyData(dev, &a_rate, 0, NULL, &size, &rate);

    AudioObjectPropertyAddress a_lat = {
        kAudioDevicePropertyLatency, kAudioObjectPropertyScopeInput, kAudioObjectPropertyElementMain
    };
    size = sizeof(latency_in);
    AudioObjectGetPropertyData(dev, &a_lat, 0, NULL, &size, &latency_in);

    printf("[%s] DeviceID=%u rate=%.0f Hz input_latency=%u frames (%.1f ms)\n",
           label, (unsigned)dev, rate, (unsigned)latency_in, rate > 0 ? latency_in * 1000.0 / rate : 0.0);
}

static OSStatus capture_ioproc(AudioObjectID dev, const AudioTimeStamp *now,
                               const AudioBufferList *in_data, const AudioTimeStamp *in_time,
                               AudioBufferList *out_data, const AudioTimeStamp *out_time,
                               void *client_data) {
    (void)dev; (void)now; (void)in_time; (void)out_time;
    CaptureStats *s = (CaptureStats *)client_data;
    atomic_fetch_add(&s->callbacks, 1u);

    /* 若同时有输出缓冲则显式写静音，避免噪声 */
    if (out_data) {
        for (UInt32 b = 0; b < out_data->mNumberBuffers; ++b) {
            if (out_data->mBuffers[b].mData && out_data->mBuffers[b].mDataByteSize) {
                memset(out_data->mBuffers[b].mData, 0, out_data->mBuffers[b].mDataByteSize);
            }
        }
    }

    if (!in_data || in_data->mNumberBuffers == 0) return noErr;
    const AudioBuffer *buf = &in_data->mBuffers[0];
    if (!buf->mData || buf->mDataByteSize == 0) return noErr;

    const Float32 *f = (const Float32 *)buf->mData;
    const UInt32 ch = buf->mNumberChannels ? buf->mNumberChannels : 1u;
    const UInt32 n = buf->mDataByteSize / (sizeof(Float32) * ch);
    atomic_fetch_add(&s->frames, n);

    if (s->is_stereo && ch >= 2u) {
        for (UInt32 i = 0; i < n; ++i) {
            const float l = f[i * ch];
            const float r = f[i * ch + 1u];
            if (!isfinite(l) || !isfinite(r)) {
                atomic_fetch_add(&s->nan_count, 1u);
                continue;
            }
            const double dl = (double)l, dr = (double)r;
            s->sum_l2 += dl * dl;
            s->sum_r2 += dr * dr;
            s->sum_lr += dl * dr;
            if (fabs(dl) > s->peak_l) s->peak_l = fabs(dl);
            if (fabs(dr) > s->peak_r) s->peak_r = fabs(dr);
            if (l != 0.0f) s->nz_l++;
            if (r != 0.0f) s->nz_r++;
        }
    } else {
        for (UInt32 i = 0; i < n; ++i) {
            const float v = f[i * ch];
            if (!isfinite(v)) {
                atomic_fetch_add(&s->nan_count, 1u);
                continue;
            }
            const double dv = (double)v;
            s->sum_mono2 += dv * dv;
            if (fabs(dv) > s->peak_mono) s->peak_mono = fabs(dv);
            if (v != 0.0f) s->nz_mono++;
        }
    }
    return noErr;
}

static int run_capture(AudioDeviceID dev, int is_stereo, int seconds, CaptureStats *stats) {
    memset(stats, 0, sizeof(*stats));
    stats->is_stereo = is_stereo;
    AudioDeviceIOProcID proc_id = NULL;
    OSStatus st = AudioDeviceCreateIOProcID(dev, capture_ioproc, stats, &proc_id);
    if (st != noErr) {
        fprintf(stderr, "AudioDeviceCreateIOProcID 失败: %d\n", (int)st);
        return -1;
    }
    st = AudioDeviceStart(dev, proc_id);
    if (st != noErr) {
        fprintf(stderr, "AudioDeviceStart 失败: %d\n", (int)st);
        AudioDeviceDestroyIOProcID(dev, proc_id);
        return -1;
    }
    sleep((unsigned)seconds);
    AudioDeviceStop(dev, proc_id);
    AudioDeviceDestroyIOProcID(dev, proc_id);
    return 0;
}

int main(void) {
    const AudioDeviceID raw_dev = find_device_by_uid("X1EAudioDevice-YogaSlim7x");
    const AudioDeviceID ns_dev  = find_device_by_uid("X1EAudioMicNS-YogaSlim7x");
    if (raw_dev == kAudioObjectUnknown || ns_dev == kAudioObjectUnknown) {
        fprintf(stderr, "设备未找到: raw=%u ns=%u\n", (unsigned)raw_dev, (unsigned)ns_dev);
        return 1;
    }

    print_device_info("原始设备", raw_dev);
    print_device_info("降噪设备", ns_dev);

    /* 1. 原始双麦 3 秒录制 */
    printf("\n==> [测试 1] 原始双麦录制 3 秒...\n");
    CaptureStats raw_st;
    if (run_capture(raw_dev, 1, 3, &raw_st) != 0) return 2;
    const uint64_t rf = atomic_load(&raw_st.frames);
    const double rms_l = rf ? sqrt(raw_st.sum_l2 / (double)rf) : 0.0;
    const double rms_r = rf ? sqrt(raw_st.sum_r2 / (double)rf) : 0.0;
    const double denom = sqrt(raw_st.sum_l2 * raw_st.sum_r2);
    const double corr  = denom > 1e-12 ? (raw_st.sum_lr / denom) : 0.0;
    printf("  callbacks=%llu frames=%llu nan=%llu\n",
           (unsigned long long)atomic_load(&raw_st.callbacks),
           (unsigned long long)rf,
           (unsigned long long)atomic_load(&raw_st.nan_count));
    printf("  L: rms=%.1f dBFS peak=%.1f dBFS nz=%llu | R: rms=%.1f dBFS peak=%.1f dBFS nz=%llu | corr(L,R)=%.4f\n",
           to_dbfs(rms_l), to_dbfs(raw_st.peak_l), (unsigned long long)raw_st.nz_l,
           to_dbfs(rms_r), to_dbfs(raw_st.peak_r), (unsigned long long)raw_st.nz_r, corr);

    /* 2. 降噪单麦 3 秒录制 */
    printf("\n==> [测试 2] 降噪单麦录制 3 秒...\n");
    CaptureStats ns_st;
    if (run_capture(ns_dev, 0, 3, &ns_st) != 0) return 3;
    const uint64_t nf = atomic_load(&ns_st.frames);
    const double rms_m = nf ? sqrt(ns_st.sum_mono2 / (double)nf) : 0.0;
    printf("  callbacks=%llu frames=%llu nan=%llu\n",
           (unsigned long long)atomic_load(&ns_st.callbacks),
           (unsigned long long)nf,
           (unsigned long long)atomic_load(&ns_st.nan_count));
    printf("  Mono(NS): rms=%.1f dBFS peak=%.1f dBFS nz=%llu\n",
           to_dbfs(rms_m), to_dbfs(ns_st.peak_mono), (unsigned long long)ns_st.nz_mono);

    /* 3. 并发防误杀测试：保持原设备运行，期间反复启停降噪设备 */
    printf("\n==> [测试 3] 并发防误杀测试（原设备运行期间启停降噪麦）...\n");
    CaptureStats bg_raw, fg_ns;
    memset(&bg_raw, 0, sizeof(bg_raw));
    bg_raw.is_stereo = 1;
    AudioDeviceIOProcID raw_proc = NULL, ns_proc = NULL;
    if (AudioDeviceCreateIOProcID(raw_dev, capture_ioproc, &bg_raw, &raw_proc) != noErr ||
        AudioDeviceStart(raw_dev, raw_proc) != noErr) {
        fprintf(stderr, "原设备启动失败\n");
        return 4;
    }
    sleep(1);
    const uint64_t cb_before = atomic_load(&bg_raw.callbacks);

    memset(&fg_ns, 0, sizeof(fg_ns));
    if (AudioDeviceCreateIOProcID(ns_dev, capture_ioproc, &fg_ns, &ns_proc) == noErr &&
        AudioDeviceStart(ns_dev, ns_proc) == noErr) {
        sleep(2);
        AudioDeviceStop(ns_dev, ns_proc);
        AudioDeviceDestroyIOProcID(ns_dev, ns_proc);
    } else {
        fprintf(stderr, "并发降噪麦启动失败\n");
        AudioDeviceStop(raw_dev, raw_proc);
        AudioDeviceDestroyIOProcID(raw_dev, raw_proc);
        return 5;
    }
    const uint64_t cb_mid = atomic_load(&bg_raw.callbacks);
    sleep(1);
    const uint64_t cb_after = atomic_load(&bg_raw.callbacks);
    AudioDeviceStop(raw_dev, raw_proc);
    AudioDeviceDestroyIOProcID(raw_dev, raw_proc);

    printf("  原设备回调计数: 启动降噪前=%llu -> 停止降噪时=%llu (+%llu) -> 停后1秒=%llu (+%llu)\n",
           (unsigned long long)cb_before,
           (unsigned long long)cb_mid, (unsigned long long)(cb_mid - cb_before),
           (unsigned long long)cb_after, (unsigned long long)(cb_after - cb_mid));
    printf("  并发降噪麦回调计数=%llu frames=%llu\n",
           (unsigned long long)atomic_load(&fg_ns.callbacks),
           (unsigned long long)atomic_load(&fg_ns.frames));
    if (cb_mid <= cb_before || cb_after <= cb_mid) {
        fprintf(stderr, "FAIL: 启停降噪麦导致原设备回调停滞！\n");
        return 6;
    }
    printf("  [PASS] 启停降噪麦期间原设备全程连续无中断\n");
    return 0;
}
