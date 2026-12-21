/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * 移植自 mccding/Snapdragon8Elite-Hackintosh (drivers/PianoMicNS/MicNsCore.c, Copyright 2026 Leo Zhang)
 * 适配 Lenovo Yoga Slim 7x (X1E80100) X1EAudio 立体声共享内存采集环。
 */
#include "X1EMicNsCore.h"
#include <math.h>
#include <string.h>
#include "rnnoise.h"

#define FIFO_MASK      (MICNS_FIFO - 1u)
#define IN_RING_MASK   (X1E_AUDIO_RING_FRAMES - 1u)

_Static_assert((MICNS_FIFO & FIFO_MASK) == 0u, "输出 FIFO 长度必须为 2 的幂");
_Static_assert((X1E_AUDIO_RING_FRAMES & IN_RING_MASK) == 0u, "X1E 输入环长度必须为 2 的幂");
_Static_assert(MICNS_MAX_READ + MICNS_RESERVE + MICNS_EXCESS + 2u * MICNS_BLOCK <= MICNS_FIFO,
               "输出 FIFO 容量不足以承载最大水位");

static uint32_t fifo_fill(const X1eMicNs *m) {
    return (uint32_t)(m->head - m->tail);
}

static uint64_t now_ticks(const X1eMicNs *m) {
    return m->ticks ? m->ticks() : 0u;
}

/* 原子获取内核端已发布的采集帧计数 */
static inline uint64_t x1e_in_written(const X1EAudioControl *ctl) {
    return __atomic_load_n(&ctl->in_written, __ATOMIC_ACQUIRE);
}

/* 将一帧立体声交错 int16 样本下混为单声道 int16 */
static inline int16_t mix_stereo_sample(int16_t l, int16_t r, X1eMicMixMode mode) {
    int32_t v;
    switch (mode) {
    case X1E_MIC_MIX_CH0:
        return l;
    case X1E_MIC_MIX_CH1:
        return r;
    case X1E_MIC_MIX_DIFF:
        v = ((int32_t)l - (int32_t)r) / 2;
        break;
    case X1E_MIC_MIX_AVG:
    default:
        v = ((int32_t)l + (int32_t)r) / 2;
        break;
    }
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

/* 从 X1E 立体声输入环安全读取并下混 [from, from + n)；若读期间发生套圈覆盖或回退则返回 0 */
static int x1e_ring_read_mono(const X1eMicNs *m, uint64_t from, int16_t *out, uint32_t n) {
    const uint32_t ch = (m->ctl->in_channels >= 2u) ? m->ctl->in_channels : 1u;
    const int16_t *ring = m->in_ring;
    for (uint32_t i = 0; i < n; ++i) {
        const uint32_t idx = (uint32_t)(from + i) & IN_RING_MASK;
        if (ch >= 2u) {
            const int16_t *p = ring + (size_t)idx * ch;
            out[i] = mix_stereo_sample(p[0], p[1], m->mix_mode);
        } else {
            out[i] = ring[idx];
        }
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    const uint64_t w2 = x1e_in_written(m->ctl);
    if (w2 < from) return 0;
    return (w2 - from) <= X1E_AUDIO_RING_FRAMES;
}

/* 用一帧静音预热 RNNoise 内部滤波器状态，避免首帧瞬态毛刺 */
static void prime_rnnoise(DenoiseState *st) {
    float in[MICNS_BLOCK] = {0};
    float out[MICNS_BLOCK];
    (void)rnnoise_process_frame(st, out, in);
}

static void reset_rnnoise_state(X1eMicNs *m) {
    if (m->st) {
        rnnoise_destroy(m->st);
        m->st = NULL;
    }
    if (m->bypass) return;
    m->st = rnnoise_create(NULL);
    if (m->st) prime_rnnoise(m->st);
}

static inline float micns_clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

/* 柔和软限幅：0.85 以内完全线性无染色，超出平滑压缩封顶于 0.99 防止硬削波爆音 */
static inline float micns_soft_limit(float x) {
    const float knee = 0.85f;
    const float head = 0.14f;
    const float ax = fabsf(x);
    if (ax <= knee) return x;
    const float y = knee + head * tanhf((ax - knee) / head);
    return (x >= 0.0f) ? y : -y;
}

static void micns_init_default_params(X1eMicNs *m) {
    m->ns_enable       = m->bypass ? 0 : 1;
    m->ns_strength     = 1.0f;
    m->gain_db         = 0.0f;
    m->gain_lin        = 1.0f;
    m->smooth_gain     = 1.0f;
    m->vad_gate        = 0;
    m->mute            = 0;
    m->gate_gain       = 1.0f;
    m->vad_hold_blocks = 0u;
    m->applied_gen     = 0u;
}

void x1e_micns_apply_params(X1eMicNs *m, const X1eMicNsParams *p, uint32_t gen) {
    if (!m || !p) return;
    m->ns_enable   = (m->bypass == 0 && p->ns_enable != 0) ? 1 : 0;
    m->ns_strength = micns_clampf(p->ns_strength, 0.0f, 1.0f);
    m->gain_db     = micns_clampf(p->gain_db, -6.0f, 18.0f);
    m->gain_lin    = powf(10.0f, m->gain_db * 0.05f);
    m->vad_gate    = p->vad_gate ? 1 : 0;
    m->mute        = p->mute ? 1 : 0;
    if ((uint32_t)p->mix_mode <= (uint32_t)X1E_MIC_MIX_DIFF) {
        m->mix_mode = p->mix_mode;
    }
    m->applied_gen = gen;
}

int x1e_micns_init(X1eMicNs *m, const X1EAudioControl *ctl, const int16_t *in_ring,
                   int bypass, X1eMicMixMode mix_mode, uint64_t (*ticks)(void)) {
    if (!m) return -1;
    memset(m, 0, sizeof(*m));
    m->ctl = ctl;
    m->in_ring = in_ring;
    m->bypass = bypass;
    m->mix_mode = mix_mode;
    m->ticks = ticks;
    micns_init_default_params(m);
    reset_rnnoise_state(m);
    return (bypass || m->st) ? 0 : -1;
}

int x1e_micns_start(X1eMicNs *m, const X1EAudioControl *ctl, const int16_t *in_ring) {
    if (!m) return -1;
    m->ctl = ctl;
    m->in_ring = in_ring;
    reset_rnnoise_state(m);
    m->anchored = 0;
    m->primed = 0;
    m->cursor = 0;
    m->head = 0;
    m->tail = 0;
    m->block_fill = 0;
    m->avg = 0;
    m->setpoint = 0;
    m->samples = 0;
    m->last = 0;
    m->gate_gain = 1.0f;
    m->vad_hold_blocks = 0u;
    if (m->gain_lin <= 0.0f || !isfinite(m->gain_lin)) {
        micns_init_default_params(m);
    } else {
        m->smooth_gain = m->mute ? 0.0f : m->gain_lin;
    }
    memset(&m->s, 0, sizeof(m->s));
    return (m->bypass || m->st) ? 0 : -1;
}

void x1e_micns_free(X1eMicNs *m) {
    if (!m) return;
    if (m->st) rnnoise_destroy(m->st);
    m->st = NULL;
    m->ctl = NULL;
    m->in_ring = NULL;
    m->anchored = 0;
    m->primed = 0;
    m->head = 0;
    m->tail = 0;
    m->block_fill = 0;
}

uint32_t x1e_micns_fill(const X1eMicNs *m) {
    if (!m || !m->ctl || !m->in_ring || !m->anchored) return 0u;
    const uint64_t w = x1e_in_written(m->ctl);
    if (w < m->cursor) return 0u;
    const uint64_t raw = w - m->cursor;
    if (raw > X1E_AUDIO_RING_FRAMES) return 0u;
    return (uint32_t)raw + m->block_fill + fifo_fill(m);
}

/* 遇到首次启动、重启采集跳变或被套圈时，重新锚定至当前最新写入位置 */
static void anchor(X1eMicNs *m, uint64_t written) {
    if (m->anchored && m->st) {
        rnnoise_reset(m->st);
        prime_rnnoise(m->st);
    }
    m->cursor = written;
    m->anchored = 1;
    m->primed = 0;
    m->head = 0;
    m->tail = 0;
    m->block_fill = 0;
    m->last = 0;
    m->avg = 0;
    m->setpoint = 0;
    m->samples = 0;
    m->s.anchors++;
}

/* 执行一次 480 帧 RNNoise 降噪、干湿混合、柔和 VAD 门限与软限幅增益并写入 FIFO */
static void process_block(X1eMicNs *m) {
    float wet[MICNS_BLOCK];
    float vad = 0.0f;
    const uint64_t t0 = now_ticks(m);
    if (m->st) {
        /* 始终维持 RNNoise 内部状态跟踪，确保 0.15s 热切开启时零瞬态毛刺 */
        vad = rnnoise_process_frame(m->st, wet, m->block);
        m->s.vad_sum += vad;
        m->s.last_vad = vad;
    } else {
        memcpy(wet, m->block, sizeof(wet));
        m->s.last_vad = 0.0f;
    }
    if (m->ticks) {
        const uint64_t d = now_ticks(m) - t0;
        m->s.proc_ticks += d;
        if (d > m->s.proc_max_ticks) m->s.proc_max_ticks = d;
    }

    /* 柔和 VAD 背景静音门：开口立即放行，停顿超过 120 ms 后平滑衰减至 -18 dB */
    float target_gate = 1.0f;
    if (m->vad_gate && m->st && m->ns_enable) {
        if (vad >= 0.15f) {
            m->vad_hold_blocks = 12u; /* 12 * 10 ms = 120 ms 释放保持 */
            target_gate = 1.0f;
        } else if (m->vad_hold_blocks > 0u) {
            m->vad_hold_blocks--;
            target_gate = 1.0f;
        } else {
            target_gate = 0.125f; /* -18 dB 柔和压底噪，不生硬切死 */
        }
    } else {
        m->vad_hold_blocks = 0u;
    }

    const float mix = (m->st && m->ns_enable) ? m->ns_strength : 0.0f;
    const float dry_w = 1.0f - mix;
    const float target_gain = m->mute ? 0.0f : m->gain_lin;
    /* 10 ms 块内逐样本平滑系数（约 15 ms 时间常数），消除拉链噪与开关爆音 */
    const float gain_alpha = 0.0028f;
    const float gate_alpha = (target_gate > m->gate_gain) ? 0.012f : 0.0018f;

    double in2 = 0.0, out2 = 0.0;
    if (fifo_fill(m) + MICNS_BLOCK > MICNS_FIFO) {
        m->tail += MICNS_BLOCK;
        m->s.excess++;
    }
    for (uint32_t i = 0; i < MICNS_BLOCK; ++i) {
        float w = isfinite(wet[i]) ? wet[i] : 0.0f;
        float d = m->block[i];
        float blended = d * dry_w + w * mix;

        m->gate_gain   += (target_gate - m->gate_gain) * gate_alpha;
        m->smooth_gain += (target_gain - m->smooth_gain) * gain_alpha;
        if (m->mute && m->smooth_gain < 1e-4f) m->smooth_gain = 0.0f;

        /* 统计降噪段能量（在用户手动前置增益之前，以真实反映 RNNoise+VAD 抑制 dB） */
        float ns_only = blended * m->gate_gain;
        in2  += (double)d * (double)d;
        out2 += (double)ns_only * (double)ns_only;

        float v = (ns_only * m->smooth_gain) * (1.0f / 32768.0f);
        v = micns_soft_limit(v);
        if (v > 1.0f) v = 1.0f;
        else if (v < -1.0f) v = -1.0f;
        m->fifo[(uint32_t)(m->head + i) & FIFO_MASK] = v;
    }
    m->s.in_squares += in2;
    m->s.out_squares += out2;
    if (in2 > 1.0 && out2 > 1e-6) {
        float blk_nr = (float)(10.0 * log10(in2 / out2));
        if (blk_nr < 0.0f) blk_nr = 0.0f;
        if (blk_nr > 60.0f) blk_nr = 60.0f;
        m->s.last_nr_db = m->s.blocks == 0u ? blk_nr : (m->s.last_nr_db * 0.85f + blk_nr * 0.15f);
    } else if (m->mute) {
        m->s.last_nr_db = 0.0f;
    }
    m->head += MICNS_BLOCK;
    m->block_fill = 0;
    m->s.blocks++;
}

static void push_sample(X1eMicNs *m, int16_t v) {
    m->block[m->block_fill++] = (float)v;
    m->last = v;
    if (m->block_fill == MICNS_BLOCK) process_block(m);
}

/* 按单次快照批量拉取未读输入帧，防止写端持续推进拖长本次实时回调 */
static int pull_raw(X1eMicNs *m) {
    int16_t chunk[1024];
    const uint64_t w = x1e_in_written(m->ctl);
    if (w < m->cursor) {
        m->s.runs++;
        anchor(m, w);
        return -1;
    }
    uint64_t pending = w - m->cursor;
    if (pending > X1E_AUDIO_RING_FRAMES - 2u * MICNS_BLOCK) {
        m->s.lapped++;
        anchor(m, w);
        return -1;
    }
    while (pending > 0u) {
        const uint32_t cap = (uint32_t)(sizeof(chunk) / sizeof(chunk[0]));
        const uint32_t n = pending > cap ? cap : (uint32_t)pending;
        if (!x1e_ring_read_mono(m, m->cursor, chunk, n)) {
            m->s.lapped++;
            anchor(m, x1e_in_written(m->ctl));
            return -1;
        }
        m->cursor += n;
        pending -= n;
        for (uint32_t i = 0; i < n; ++i) push_sample(m, chunk[i]);
    }
    return 0;
}

uint32_t x1e_micns_read(X1eMicNs *m, float *out, uint32_t n) {
    if (!out || !n) return 0u;
    if (!m) {
        memset(out, 0, (size_t)n * sizeof(*out));
        return 0u;
    }

    const uint64_t t0 = now_ticks(m);
    m->s.reads++;
    const uint32_t served = n > MICNS_MAX_READ ? MICNS_MAX_READ : n;
    uint32_t got = 0u;

    if (!m->ctl || !m->in_ring) {
        memset(out, 0, (size_t)n * sizeof(*out));
        m->s.startup += n;
        return 0u;
    }

    const uint64_t w = x1e_in_written(m->ctl);
    if (!m->anchored) {
        anchor(m, w);
    } else if (w < m->cursor) {
        /* 采集环写指针回退（例如内核重置），重新锚定 */
        m->s.runs++;
        anchor(m, w);
    } else if (w - m->cursor > X1E_AUDIO_RING_FRAMES - 2u * MICNS_BLOCK) {
        /* 采集重启导致 capPos = framesNow() 跳变，或被写端套圈 */
        m->s.lapped++;
        anchor(m, w);
    }

    uint32_t total = x1e_micns_fill(m);
    const uint32_t target = served + MICNS_RESERVE;

    if (m->primed) {
        if (total > (uint32_t)(m->setpoint / 64) + MICNS_EXCESS) {
            const uint64_t w_now = x1e_in_written(m->ctl);
            const uint64_t raw = (w_now >= m->cursor) ? (w_now - m->cursor) : 0u;
            const uint64_t skip = total - (uint32_t)(m->setpoint / 64);
            m->cursor += skip < raw ? skip : raw;
            m->s.excess++;
            total = x1e_micns_fill(m);
        }

        /* 前 MICNS_SETTLE 次读取学习稳态水位，随后以 1/64 IIR 平滑并按单帧滑移抗时钟漂移 */
        int slip = 0;
        if (m->samples < MICNS_SETTLE) {
            m->avg += ((int32_t)total * 64 - m->avg) / (int32_t)(m->samples + 1u);
            if (++m->samples == MICNS_SETTLE) m->setpoint = m->avg;
        } else {
            m->avg += ((int32_t)total * 64 - m->avg) / 64;
            if (m->avg > m->setpoint + (int32_t)MICNS_BAND * 64) slip = 1;
            else if (m->avg < m->setpoint - (int32_t)MICNS_BAND * 64) slip = -1;
        }

        if (slip > 0 && x1e_in_written(m->ctl) > m->cursor) {
            m->cursor++;
            m->s.drops++;
        }
        if (pull_raw(m) == 0 && slip < 0) {
            push_sample(m, m->last);
            m->s.repeats++;
        }
    } else {
        (void)pull_raw(m);
        total = x1e_micns_fill(m);
        if (total >= target && fifo_fill(m) >= served) {
            const uint32_t over = total - target;
            const uint32_t trim = over < fifo_fill(m) - served ? over : fifo_fill(m) - served;
            m->tail += trim;
            m->primed = 1;
            m->s.prime_written = m->cursor;
            m->s.prime_target = m->block_fill + fifo_fill(m);
            m->setpoint = m->avg = (int32_t)target * 64;
            m->samples = 0;
        }
    }

    if (m->primed) {
        const uint32_t have = fifo_fill(m);
        got = have < served ? have : served;
        for (uint32_t i = 0; i < got; ++i) {
            const float v = m->fifo[(uint32_t)(m->tail + i) & FIFO_MASK];
            out[i] = v;
            if (v != 0.0f && !m->s.first_sound) {
                m->s.first_sound = m->s.delivered + i + 1u;
            }
        }
        m->tail += got;
        m->s.delivered += got;
        if (got < served) {
            m->s.missing += served - got;
            m->primed = 0;
        }
    } else {
        m->s.startup += served;
    }

    if (got < n) {
        memset(out + got, 0, (size_t)(n - got) * sizeof(*out));
    }
    if (n > served) {
        m->s.missing += n - served;
    }
    if (m->ticks) {
        const uint64_t d = now_ticks(m) - t0;
        m->s.read_ticks += d;
        if (d > m->s.read_max_ticks) m->s.read_max_ticks = d;
    }
    return got;
}
