/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * 移植自 mccding/Snapdragon8Elite-Hackintosh (drivers/PianoMicNS/MicNsCore.h, Copyright 2026 Leo Zhang)
 * 适配 Lenovo Yoga Slim 7x (X1E80100) X1EAudio 双声道共享内存录音环。
 */
#ifndef X1E_MICNS_CORE_H
#define X1E_MICNS_CORE_H

#include <stdint.h>
#include "X1EAudioAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* RNNoise 与流水线核心常量（48 kHz 采样率） */
#define MICNS_BLOCK    480u    /* RNNoise 固定块长：10 ms @ 48 kHz */
#define MICNS_FIFO     16384u  /* 降噪后输出 FIFO 帧数（必须为 2 的幂） */
#define MICNS_RESERVE  2400u   /* 预留缓冲 50 ms，抵消 DSP 批量周期返回抖动 */
#define MICNS_BAND     240u    /* 滑移容差 5 ms，超出后按单帧增删做软时钟同步 */
#define MICNS_SETTLE   128u    /* 启动后前 128 次已预热读取用于学习稳态水位 */
#define MICNS_EXCESS   4800u   /* 超出稳态水位 100 ms 时快进丢弃最旧未读帧 */
#define MICNS_MAX_READ 8192u   /* 单次实时读取最大服务帧数 */

/* 双声道 VA DMIC0/1 转单声道策略 */
typedef enum {
    X1E_MIC_MIX_AVG  = 0,  /* 默认：左右声道平均 (L + R) / 2 */
    X1E_MIC_MIX_CH0  = 1,  /* 仅取左声道 (DMIC0) */
    X1E_MIC_MIX_CH1  = 2,  /* 仅取右声道 (DMIC1) */
    X1E_MIC_MIX_DIFF = 3,  /* 差分 (L - R) / 2（若双麦硬件反相时使用） */
} X1eMicMixMode;

typedef struct DenoiseState DenoiseState;

/* V2.2 运行时可热更新的麦克风降噪与增益参数 */
typedef struct {
    int           ns_enable;    /* 1=开启 RNNoise，0=直通盲听对照 */
    float         ns_strength;  /* 干湿比 0.0..1.0（0=全干声，1=100% RNNoise） */
    float         gain_db;      /* 软件前置增益 -6.0..+18.0 dB（后接软限幅） */
    int           vad_gate;     /* 1=开启柔和 VAD 背景门限（静默衰减 -18 dB） */
    int           mute;         /* 1=硬静音（零输出） */
    X1eMicMixMode mix_mode;     /* 双麦混音策略（AVG/CH0/CH1/DIFF） */
} X1eMicNsParams;

/* 实时运行统计信息（供 os_log、状态导出与单测校验使用） */
typedef struct {
    uint64_t reads, delivered, startup, missing;
    uint64_t blocks, drops, repeats, anchors, lapped, excess, runs;
    uint64_t proc_ticks, proc_max_ticks;   /* RNNoise 单块与累计耗时（ticks） */
    uint64_t read_ticks, read_max_ticks;   /* micns_read 耗时（ticks） */
    uint64_t first_sound;                  /* 首个非零输出帧索引 + 1，0 表示尚无 */
    double   vad_sum;                      /* RNNoise 语音活动概率累加值 */
    float    last_vad;                     /* 最近 10 ms 块 VAD 概率 (0..1) */
    float    last_nr_db;                   /* 滑动平均降噪抑制量 (dB) */
    uint64_t prime_written;                /* 预热完成瞬间采集环写指针 */
    uint32_t prime_target;                 /* 预热完成瞬间管线内积压帧数 */
    double   in_squares, out_squares;      /* 降噪前后 int16 刻度能量，用于计算抑制 dB */
} X1eMicNsStats;

/* 降噪核心状态机（StartIO 后实时路径零分配、无锁、无系统调用） */
typedef struct {
    const X1EAudioControl *ctl;
    const int16_t         *in_ring;
    DenoiseState          *st;             /* NULL 表示旁路或内存不足退化 */
    int                    bypass;
    X1eMicMixMode          mix_mode;
    /* V2.2 热调参数与防拉链平滑状态 */
    int                    ns_enable;
    float                  ns_strength;
    float                  gain_db;
    float                  gain_lin;
    float                  smooth_gain;
    int                    vad_gate;
    int                    mute;
    float                  gate_gain;
    uint32_t               vad_hold_blocks;
    uint32_t               applied_gen;
    uint64_t               cursor;         /* 下一个待消费的输入环帧序号 */
    int                    anchored, primed;
    int32_t                avg, setpoint;  /* 定点 1/64 帧单位的平滑水位与目标值 */
    uint32_t               samples;
    float                  block[MICNS_BLOCK];
    uint32_t               block_fill;
    int16_t                last;           /* 最近一次采样的单声道样本（供重复插值使用） */
    float                  fifo[MICNS_FIFO];
    uint64_t               head, tail;     /* 已降噪输出 FIFO 读写计数 */
    X1eMicNsStats          s;
    uint64_t (*ticks)(void);               /* 外部注入单调时钟（可为 NULL） */
} X1eMicNs;

/* 非实时：初始化降噪核心并预分配 RNNoise 状态；返回 0 成功，-1 表示退化为直通 */
int x1e_micns_init(X1eMicNs *m, const X1EAudioControl *ctl, const int16_t *in_ring,
                   int bypass, X1eMicMixMode mix_mode, uint64_t (*ticks)(void));

/* 非实时：在 StartIO 时调用，重置 RNNoise、清空流水线与统计并绑定共享内存 */
int x1e_micns_start(X1eMicNs *m, const X1EAudioControl *ctl, const int16_t *in_ring);

/* 实时安全：读取 n 帧单声道 float32 (-1.0..1.0) 降噪音频；返回实际有效帧数，不足部分补 0 */
uint32_t x1e_micns_read(X1eMicNs *m, float *out, uint32_t n);

/* 非实时：释放 RNNoise 状态并解绑输入环 */
void x1e_micns_free(X1eMicNs *m);

/* 实时安全：无锁应用热调参数（干湿比、增益、VAD 门限、静音、双麦模式） */
void x1e_micns_apply_params(X1eMicNs *m, const X1eMicNsParams *p, uint32_t gen);

/* 查询当前流水线总积压帧数（未读采集环 + 拼块缓冲 + 输出 FIFO） */
uint32_t x1e_micns_fill(const X1eMicNs *m);

#ifdef __cplusplus
}
#endif

#endif /* X1E_MICNS_CORE_H */
