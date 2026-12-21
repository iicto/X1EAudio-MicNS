/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAudioDsp.h — Yoga Slim 7x (4x WSA8845) 纯 C99 双精度 4 通道音频 DSP V2.1 引擎
 *
 * V2.1（仿 SoundSource 音效工坊版）声学架构特性：
 *   1. 前级 10 段 ISO 图形均衡器（32/64/125/250/500/1k/2k/4k/8k/16k Hz，零开销自动跳过 0 dB 段）
 *   2. 频带分离声场拓宽（<250 Hz 低频居中凝聚防抵消，>250 Hz 中高频宽声场）
 *   3. 心理声学虚拟低音（提取 45~115 Hz 超低频能量合成温暖 2/3 次谐波，不伤振膜加深下潜）
 *   4. 4 阶 Linkwitz-Riley (LR4) 双精度 DF2T 精确相位对齐高低音分频（按 Yoga 实听校准高音压柔底座）
 *   5. 独立低音/高音多段参数 EQ（Peaking / Low-Shelf / High-Shelf）
 *   6. 高低音分频双段独立软膝 DRC（彻底消除低音轰鸣对人声与高音的“抽吸感”）
 *   7. 音量联动动态等响度（小音量自动润泽，满音量自动防振膜拍边）
 *   8. 4 通道 2 ms（96 采样）预读真峰值零毛刺限幅器 + 末级柔和饱和
 *   9. 内置 13 套仿 SoundSource 场景预设 + 150 ms 无锁免密实时热切换
 */
#ifndef X1E_AUDIO_DSP_H
#define X1E_AUDIO_DSP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define X1E_DSP_MAX_EQ_BANDS       4u
#define X1E_DSP_GEQ_BANDS          10u
#define X1E_DSP_LOOKAHEAD_BUCKETS  12u
#define X1E_DSP_LOOKAHEAD_BUCKET_N 8u
#define X1E_DSP_LOOKAHEAD_SAMPLES  (X1E_DSP_LOOKAHEAD_BUCKETS * X1E_DSP_LOOKAHEAD_BUCKET_N) /* 96 采样 = 2.0 ms @ 48 kHz */
#define X1E_DSP_USER_CONFIG_PATH   "/Users/Shared/X1EAudio/dsp.json"
#define X1E_DSP_CONFIG_PATH        "/Library/Preferences/com.x1e.audio.dsp.json"
#define X1E_MIC_STATUS_PATH        "/Users/Shared/X1EAudio/mic_status.json"

/* 内置预设枚举（完整兼容 V1/V2 编号并扩展仿 SoundSource 专业音效库） */
typedef enum {
    X1E_DSP_PRESET_BALANCED    = 0,  /* 日常均衡（兼容旧名） */
    X1E_DSP_PRESET_CINEMA      = 1,  /* 杜比全景影院（校准版） */
    X1E_DSP_PRESET_MUSIC       = 2,  /* Hi-Fi 原声音乐 */
    X1E_DSP_PRESET_VOICE       = 3,  /* 清澈人声 / 播客会议 (vocal) */
    X1E_DSP_PRESET_BYPASS      = 4,  /* 原始直通对照 */
    X1E_DSP_PRESET_LOUD        = 5,  /* 魔力增响 (magic-boost / loud) */
    X1E_DSP_PRESET_MACBOOK     = 6,  /* MacBook Pro 暖厚参考（推荐默认） */
    X1E_DSP_PRESET_NIGHT       = 7,  /* 深夜低噪影院 */
    X1E_DSP_PRESET_BASS_BOOST  = 8,  /* 重低音增强 (bass-boost) */
    X1E_DSP_PRESET_POP         = 9,  /* 现代流行 (pop) */
    X1E_DSP_PRESET_CLASSICAL   = 10, /* 古典交响 / 爵士 (classical) */
    X1E_DSP_PRESET_ELECTRONIC  = 11, /* 电音舞曲 (electronic) */
    X1E_DSP_PRESET_GAMING      = 12, /* 游戏听声辨位 (gaming) */
    X1E_DSP_PRESET_SOFT_TREBLE = 13  /* 护耳柔高音 (soft-treble) */
} X1EDspPresetId;

/* 单段 EQ 滤波器类型 */
typedef enum {
    X1E_EQ_OFF        = 0,
    X1E_EQ_PEAKING    = 1,
    X1E_EQ_LOW_SHELF  = 2,
    X1E_EQ_HIGH_SHELF = 3
} X1EEqBandType;

/* 单段参数 EQ 定义 */
typedef struct {
    X1EEqBandType type;
    float         freq_hz; /* 中心/拐点频率 (Hz) */
    float         q;       /* 品质因数 Q */
    float         gain_db; /* 增益 (dB) */
} X1EEqBand;

/* 完整 DSP 运行配置（可通过 JSON 文件 150 ms 实时热更新，向后兼容 V1/V2 全部字段） */
typedef struct {
    uint32_t preset_id;        /* X1EDspPresetId */
    uint32_t bypass;           /* 1=跳过全部 DSP 做 [L,L,R,R] 原始对照 */
    float    preamp_db;        /* 前级输入增益 (dB) */
    float    stereo_width;     /* 中高频 M/S 声场宽度（1.0=原声，>1.0=拓宽） */

    /* 仿 SoundSource 前级 10 段图形均衡器（32,64,125,250,500,1k,2k,4k,8k,16k Hz，单位 dB） */
    float    geq_db[X1E_DSP_GEQ_BANDS];

    /* V2 声学增强开关与参数 */
    float    bass_harm_mix;        /* 心理声学虚拟低音谐波混合度 (0.0..0.45) */
    uint32_t loudness_enable;      /* 1=开启音量联动动态等响度与大音量防拍边 */

    /* 高低音双段独立软膝 DRC（主字段控制低音，高音可独立覆盖补偿增益） */
    uint32_t drc_enable;
    float    drc_thresh_db;        /* 起控阈值 (dBFS) */
    float    drc_ratio;            /* 压缩比 (>= 1.0) */
    float    drc_knee_db;          /* 软膝宽度 (dB) */
    float    drc_makeup_db;        /* 低音（及默认）响度补偿增益 (dB) */
    float    tweeter_drc_makeup_db;/* 高音独立响度补偿增益 (dB) */
    uint32_t tweeter_drc_custom;   /* 1=JSON 显式指定了高音补偿，0=跟随预设或联动 */

    /* LR4 高低音分频参数 */
    float    woofer_hpf_hz;    /* 低音次声波高通保护频率 (>= 80 Hz) */
    float    crossover_hz;     /* 高低音分频点 (>= 800 Hz) */
    float    woofer_gain_db;   /* 低音通道配平增益 (dB) */
    float    tweeter_gain_db;  /* 高音通道配平增益 (dB) */

    /* 独立多段参数 EQ */
    uint32_t  woofer_eq_count;
    X1EEqBand woofer_eq[X1E_DSP_MAX_EQ_BANDS];
    uint32_t  tweeter_eq_count;
    X1EEqBand tweeter_eq[X1E_DSP_MAX_EQ_BANDS];

    /* 通道映射与单通道定位诊断 */
    uint8_t channel_map[4];    /* 输出逻辑槽位 [0..3] -> 物理源 [0=LW,1=LT,2=RW,3=RT] */
    int8_t  solo_channel;      /* -1=全部正常输出，0..3=仅指定物理槽位发声 */

    /* V2.2 AI 降噪麦克风热调参数（全部可选，完全向后兼容旧版 JSON） */
    uint32_t mic_ns_enable;    /* 1=启用 RNNoise 降噪，0=原声直通盲听对照 */
    float    mic_ns_strength;  /* RNNoise 降噪干湿比 0.0..1.0（默认 1.0） */
    float    mic_gain_db;      /* 软件前置增益 -6.0..+18.0 dB（后接防爆音软限幅） */
    uint32_t mic_vad_gate;     /* 1=开启柔和 VAD 背景静音门（静默衰减 -18 dB） */
    uint32_t mic_mute;         /* 1=全局麦克风硬静音（同时作用于降噪麦与原始双麦） */
    uint32_t mic_mix_mode;     /* 0=AVG(双麦平均), 1=CH0(左), 2=CH1(右), 3=DIFF(差分) */
} X1EDspConfig;

/* 双精度 DF2T 二阶 Biquad 滤波器 */
typedef struct {
    double b0, b1, b2, a1, a2;
    double z1, z2;
} X1EBiquad;

/* 单条扬声器分支（Woofer 或 Tweeter 单声道）滤波链 */
typedef struct {
    X1EBiquad hpf[2];                      /* 4 阶 LR4 高通（两级 Butterworth 串联） */
    X1EBiquad lpf[2];                      /* 4 阶 LR4 低通（仅 Woofer 使用） */
    X1EBiquad eq[X1E_DSP_MAX_EQ_BANDS];    /* 最多 4 段参数 EQ */
    uint32_t  eq_count;
    bool      use_lpf;
    double    gain_lin;
} X1EBranchFilter;

/* 单通道心理声学虚拟低音谐波合成器状态 */
typedef struct {
    X1EBiquad sub_bpf;      /* 45~115 Hz 超低频能量提取带通 */
    X1EBiquad harm_hpf;     /* 95 Hz 谐波高通（去直流与基波） */
    X1EBiquad harm_lpf;     /* 260 Hz 谐波低通（去中频浑浊杂散） */
} X1EBassHarmState;

/* 单通道 2 ms 预读真峰值限幅器状态（零堆分配） */
typedef struct {
    double   ring[X1E_DSP_LOOKAHEAD_SAMPLES];
    double   bucket_max[X1E_DSP_LOOKAHEAD_BUCKETS];
    uint32_t pos;
    double   gain;          /* 当前平滑增益 (0..1] */
} X1ELookaheadLimiter;

/* 实时 DSP 引擎运行状态（单线程所有权，零堆分配） */
typedef struct {
    double          sample_rate;
    uint32_t        applied_gen;
    bool            initialized;
    X1EDspConfig    cfg;

    /* 前级 10 段图形均衡器（左右声道独立，位掩码自动跳过 0 dB 频段） */
    X1EBiquad       geq[2][X1E_DSP_GEQ_BANDS];
    uint16_t        geq_active_mask;

    /* 频带分离声场：1 阶低通拆分 <250 Hz 侧向分量 */
    double          side_lp_coeff;
    double          side_lp_state;

    /* 心理声学虚拟低音（左右声道独立） */
    X1EBassHarmState bass_harm[2];

    /* 4 通道 LR4 分频与独立 EQ */
    X1EBranchFilter woofer[2];     /* 0=左低音, 1=右低音 */
    X1EBranchFilter tweeter[2];    /* 0=左高音, 1=右高音 */

    double          preamp_lin;
    double          vol_smooth;    /* 平滑后的主音量包络（用于等响度无咔哒过渡） */
    double          vol_smooth_coeff;

    /* 高低音双段独立立体声联动软膝 DRC 状态 */
    double          w_drc_env;     /* 低音 DRC 包络 */
    double          w_drc_atk;
    double          w_drc_rel;
    double          t_drc_env;     /* 高音 DRC 包络 */
    double          t_drc_atk;
    double          t_drc_rel;

    /* 4 通道 2 ms 预读限幅器状态 */
    X1ELookaheadLimiter lim[4];
    double          lim_atk_coeff;
    double          lim_rel_coeff;

    uint32_t        fade_rem;      /* 防爆音淡入剩余采样数 */
    uint32_t        fade_total;
    uint32_t        limiter_hits;  /* 限幅器累计触发次数 */
    float           ch_peak[4];    /* 最近一批处理的 4 通道峰值 [0..1] */
} X1EDspState;

/* 按内置预设编号填充默认安全配置 */
void x1e_dsp_preset_config(X1EDspConfig *cfg, X1EDspPresetId preset);

/* 对任意配置执行安全边界钳位（防止越界频率/增益导致滤波器发散或烧高音） */
void x1e_dsp_sanitize_config(X1EDspConfig *cfg);

/* 从 JSON 文本解析并叠加覆盖配置（零堆分配；解析失败返回 false 且保留有效默认配置） */
bool x1e_dsp_parse_json(const char *json, size_t len, X1EDspConfig *out_cfg);

/* 初始化 DSP 状态机 */
void x1e_dsp_init(X1EDspState *st, double sample_rate, const X1EDspConfig *cfg);

/* 清空所有滤波器与包络状态并触发防爆音淡入（流中断/重启时调用） */
void x1e_dsp_reset_state(X1EDspState *st);

/* 应用新配置（重算双精度系数；滑块实时微调连续丝滑不重置状态，切换预设或 bypass 时柔和淡入） */
void x1e_dsp_apply_config(X1EDspState *st, const X1EDspConfig *cfg, uint32_t gen);

/*
 * 处理一批立体声 Float32 样本 -> 输出 4 通道交织 int16 [ch0, ch1, ch2, ch3]
 */
void x1e_dsp_process_4ch(X1EDspState *st, const float *in_stereo, uint32_t frames,
                         float gain, int16_t *out_4ch);

/*
 * 降级模式：当连接到尚未升级的旧内核时，输出 2 通道交织 int16 [L, R]
 */
void x1e_dsp_process_2ch_fallback(X1EDspState *st, const float *in_stereo, uint32_t frames,
                                  float gain, int16_t *out_2ch);

#ifdef __cplusplus
}
#endif

#endif /* X1E_AUDIO_DSP_H */
