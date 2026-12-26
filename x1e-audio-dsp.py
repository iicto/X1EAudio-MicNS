#!/usr/bin/env python3
"""
x1e-audio-dsp.py — Yoga Slim 7x (4x WSA8845) 扬声器 DSP V2.1 仿 SoundSource 音效热切换工具

默认原子写入免密码共享路径 /Users/Shared/X1EAudio/dsp.json（若目录不可写则回退系统路径），
使 X1EAudio.driver 在 0.15 秒内无爆音热切换 13 套场景预设、10 段图形 EQ 或四维音效参数。
"""
import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

USER_CONFIG_PATH = Path("/Users/Shared/X1EAudio/dsp.json")
MIC_STATUS_PATH = Path("/Users/Shared/X1EAudio/mic_status.json")
SYS_CONFIG_PATH = Path("/Library/Preferences/com.x1e.audio.dsp.json")
PRESETS = (
    "macbook", "cinema", "magic-boost", "night",
    "music", "bass-boost", "pop", "vocal",
    "classical", "electronic", "gaming", "soft-treble",
    "balanced", "loud", "voice", "bypass",
)
DEFAULT_CHANNEL_MAP = [0, 1, 2, 3]  # 新版内核已按 SoundWire unique_id 硬件对齐 [LW, LT, RW, RT]（旧版未对齐内核可用 swap-wt on 切 [1,0,3,2]）


def active_config_path() -> Path:
    if USER_CONFIG_PATH.exists():
        return USER_CONFIG_PATH
    if USER_CONFIG_PATH.parent.exists() and os.access(USER_CONFIG_PATH.parent, os.W_OK):
        return USER_CONFIG_PATH
    if SYS_CONFIG_PATH.exists():
        return SYS_CONFIG_PATH
    return USER_CONFIG_PATH


def load_existing() -> dict:
    for p in (USER_CONFIG_PATH, SYS_CONFIG_PATH):
        if p.exists():
            try:
                data = json.loads(p.read_text(encoding="utf-8"))
                if isinstance(data, dict):
                    return data
            except Exception:
                pass
    return {"preset": "macbook", "channel_map": list(DEFAULT_CHANNEL_MAP), "solo_channel": -1}


def save_atomic(cfg: dict) -> Path:
    target = USER_CONFIG_PATH
    try:
        target.parent.mkdir(parents=True, exist_ok=True)
    except PermissionError:
        target = SYS_CONFIG_PATH
        target.parent.mkdir(parents=True, exist_ok=True)

    payload = json.dumps(cfg, indent=2, ensure_ascii=False) + "\n"
    try:
        fd, tmp_path = tempfile.mkstemp(prefix=".x1e-dsp-", suffix=".tmp", dir=str(target.parent))
    except PermissionError:
        sys.exit(f"权限不足：无法写入 {target}，请确认 /Users/Shared/X1EAudio 可写或使用 sudo 运行")

    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(payload)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp_path, 0o644)
        os.replace(tmp_path, target)
    except Exception:
        try:
            os.unlink(tmp_path)
        except OSError:
            pass
        raise
    return target


def read_sysctl(name: str) -> str:
    try:
        out = subprocess.check_output(["sysctl", "-n", name], stderr=subprocess.DEVNULL, timeout=2)
        return out.decode("utf-8", errors="replace").strip()
    except Exception:
        return "(不可用)"


def main() -> int:
    parser = argparse.ArgumentParser(description="Yoga Slim 7x 仿 SoundSource 4 通道音效热切换与诊断工具")
    sub = parser.add_subparsers(dest="cmd", required=True)

    sub.add_parser("show", help="查看当前 DSP JSON 配置")
    sub.add_parser("status", help="综合查看当前 DSP 配置与内核硬件功放状态")

    p_preset = sub.add_parser("preset", help="0.15 秒免密码无爆音热切换预设")
    p_preset.add_argument("name", choices=PRESETS, help="预设名称")

    p_loc = sub.add_parser("locate", help="单通道定位 4 颗物理扬声器")
    p_loc.add_argument("target", choices=("0", "1", "2", "3", "all"))

    p_swap = sub.add_parser("swap-wt", help="切换高/低音物理通道映射（[0,1,2,3] <-> [1,0,3,2]）")
    p_swap.add_argument("mode", choices=("on", "off"))

    p_tune = sub.add_parser("tune", help="在当前预设上叠加微调参数与 10 段图形 EQ")
    p_tune.add_argument("--width", type=float, help="中高频声场宽度 (0.0..1.6)")
    p_tune.add_argument("--bass-harm", type=float, help="心理声学虚拟低音谐波混合度 (0.0..0.45)")
    p_tune.add_argument("--loudness", choices=("on", "off"), help="音量联动动态等响度开关")
    p_tune.add_argument("--crossover", type=float, help="高低音分频点 Hz (800..4000)")
    p_tune.add_argument("--woofer-hpf", type=float, help="低音次声波高通 Hz (80..300)")
    p_tune.add_argument("--woofer-gain", type=float, help="低音增益 dB (-18..6)")
    p_tune.add_argument("--tweeter-gain", type=float, help="高音增益 dB (-18..3)")
    p_tune.add_argument("--drc-makeup", type=float, help="低音/默认 DRC 动态响度补偿 dB (-6..14)")
    p_tune.add_argument("--tweeter-drc-makeup", type=float, help="高音独立 DRC 响度补偿 dB (-6..14)")
    p_tune.add_argument("--geq", type=str, help="10 段图形 EQ 逗号分隔 dB 值（如 2,3,2,0,-1,0,1,0,-1,-2）")

    p_mic = sub.add_parser("mic", help="0.15 秒免密码热调 AI 降噪麦参数（强度/增益/VAD 门限/静音/双麦模式）")
    p_mic.add_argument("--ns", choices=("on", "off"), help="RNNoise AI 降噪开关")
    p_mic.add_argument("--strength", type=float, help="降噪干湿比 (0.0..1.0，例如 0.6/0.85/1.0)")
    p_mic.add_argument("--gain", type=float, help="前置拾音增益 dB (-6.0..+18.0，内置软限幅防破音)")
    p_mic.add_argument("--vad-gate", choices=("on", "off"), help="柔和 VAD 背景静音门开关")
    p_mic.add_argument("--mute", choices=("on", "off"), help="全局麦克风一键静音开关")
    p_mic.add_argument("--mix", choices=("avg", "ch0", "ch1", "diff"), help="双麦阵列拾音模式")

    args = parser.parse_args()
    cfg = load_existing()

    if args.cmd == "show":
        print(f"# 路径: {active_config_path()}")
        print(json.dumps(cfg, indent=2, ensure_ascii=False))
        return 0

    if args.cmd == "status":
        print(f"=== DSP / Mic JSON 配置 ({active_config_path()}) ===")
        print(json.dumps(cfg, indent=2, ensure_ascii=False))
        if MIC_STATUS_PATH.exists():
            print("=== AI 降噪麦实时运行状态 ===")
            print(MIC_STATUS_PATH.read_text(encoding="utf-8").strip())
        print("=== 内核音频与 WSA8845 功放状态 ===")
        print("status    :", read_sysctl("debug.x1e_audio_status"))
        print("woofer_pa :", read_sysctl("debug.x1e_audio_woofer_pa_db"), "(0.1 dB)")
        print("tweeter_pa:", read_sysctl("debug.x1e_audio_tweeter_pa_db"), "(0.1 dB)")
        return 0

    if args.cmd == "preset":
        ch_map = cfg.get("channel_map", list(DEFAULT_CHANNEL_MAP))
        new_cfg = {
            "preset": args.name,
            "channel_map": ch_map,
            "solo_channel": -1,
        }
        # 切换扬声器预设时完整保留麦克风降噪与静音配置
        for mk in ("mic_ns_enable", "mic_ns_strength", "mic_gain_db", "mic_vad_gate", "mic_mute", "mic_mix_mode"):
            if mk in cfg:
                new_cfg[mk] = cfg[mk]
        out = save_atomic(new_cfg)
        print(f"已切换预设 -> {args.name}（已写入 {out}，约 0.15 秒无爆音生效）")
        return 0

    if args.cmd == "locate":
        cfg["solo_channel"] = -1 if args.target == "all" else int(args.target)
        save_atomic(cfg)
        label = "全部 4 通道正常发声" if args.target == "all" else f"仅通道 {args.target} 发声"
        print(f"已更新定位模式 -> {label}")
        return 0

    if args.cmd == "swap-wt":
        cfg["channel_map"] = [1, 0, 3, 2] if args.mode == "on" else [0, 1, 2, 3]
        save_atomic(cfg)
        print(f"已更新通道映射 -> {cfg['channel_map']}")
        return 0

    if args.cmd == "tune":
        mapping = {
            "stereo_width": args.width,
            "bass_harm_mix": args.bass_harm,
            "crossover_hz": args.crossover,
            "woofer_hpf_hz": args.woofer_hpf,
            "woofer_gain_db": args.woofer_gain,
            "tweeter_gain_db": args.tweeter_gain,
            "drc_makeup_db": args.drc_makeup,
            "tweeter_drc_makeup_db": args.tweeter_drc_makeup,
        }
        changed = False
        for k, v in mapping.items():
            if v is not None:
                cfg[k] = v
                changed = True
        if args.loudness is not None:
            cfg["loudness_enable"] = 1 if args.loudness == "on" else 0
            changed = True
        if args.geq is not None:
            parts = [float(x.strip()) for x in args.geq.split(",") if x.strip() != ""]
            if len(parts) != 10:
                sys.exit("错误：--geq 必须包含恰好 10 个数字（32,64,125,250,500,1k,2k,4k,8k,16k Hz）")
            cfg["geq_db"] = parts
            changed = True
        if not changed:
            print("未指定任何微调参数，配置未变动。")
            return 0
        out = save_atomic(cfg)
        print(f"已写入微调参数 -> {out}（约 0.15 秒实时生效）：")
        print(json.dumps(cfg, indent=2, ensure_ascii=False))
        return 0

    if args.cmd == "mic":
        changed = False
        if args.ns is not None:
            cfg["mic_ns_enable"] = (args.ns == "on")
            changed = True
        if args.strength is not None:
            cfg["mic_ns_strength"] = max(0.0, min(1.0, args.strength))
            changed = True
        if args.gain is not None:
            cfg["mic_gain_db"] = max(-6.0, min(18.0, args.gain))
            changed = True
        if args.vad_gate is not None:
            cfg["mic_vad_gate"] = (args.vad_gate == "on")
            changed = True
        if args.mute is not None:
            cfg["mic_mute"] = (args.mute == "on")
            changed = True
        if args.mix is not None:
            cfg["mic_mix_mode"] = args.mix
            changed = True
        if not changed:
            print("未指定任何麦克风参数，当前麦克风配置：")
            print(json.dumps({k: cfg.get(k) for k in ("mic_ns_enable", "mic_ns_strength", "mic_gain_db", "mic_vad_gate", "mic_mute", "mic_mix_mode")}, indent=2, ensure_ascii=False))
            return 0
        out = save_atomic(cfg)
        print(f"已更新 AI 降噪麦配置 -> {out}（约 0.15 秒实时生效）")
        return 0

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
