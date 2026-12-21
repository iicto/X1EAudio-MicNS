#!/usr/bin/env bash
# Lenovo Yoga Slim 7x (X1E80100) 增强版 X1EAudio.driver 一键热部署与回滚脚本
# 用法：
#   bash deploy-to-yoga.sh <user@host>               # 备份原版并部署通用胖包
#   bash deploy-to-yoga.sh <user@host> --rollback    # 一键回滚至原版 X1EAudio.driver
#   bash deploy-to-yoga.sh --rollback <user@host>    # 同上（参数顺序不限）
# 示例：
#   bash deploy-to-yoga.sh user@192.168.1.100
#   bash deploy-to-yoga.sh user@192.168.1.100 --rollback
set -euo pipefail

ROOT="$(cd "$(dirname "$0")" && pwd)"
TARGET_ARG=""
ROLLBACK=0

for arg in "$@"; do
  case "$arg" in
    --rollback)
      ROLLBACK=1
      ;;
    -h|--help)
      sed -n '2,10p' "$0"
      exit 0
      ;;
    *)
      TARGET_ARG="$arg"
      ;;
  esac
done

YOGA_HOST="${TARGET_ARG:-${YOGA_HOST:-}}"
if [[ -z "$YOGA_HOST" ]]; then
  echo "用法: bash $0 <user@host> [--rollback]" >&2
  echo "示例: bash $0 user@192.168.1.100" >&2
  exit 1
fi

SSH_OPTS=(-o IPQoS=none -o StrictHostKeyChecking=accept-new)
BUNDLE="$ROOT/out/X1EAudio.driver"

if [[ "$ROLLBACK" -eq 1 ]]; then
  echo "==> 正在将 $YOGA_HOST 回滚至原版 X1EAudio.driver..."
  ssh "${SSH_OPTS[@]}" -t "$YOGA_HOST" '
    set -euo pipefail
    if [ ! -d /Library/Audio/Plug-Ins/HAL_Backup/X1EAudio.driver.orig ]; then
      echo "错误：未找到原版备份 /Library/Audio/Plug-Ins/HAL_Backup/X1EAudio.driver.orig" >&2
      exit 1
    fi
    sudo rm -rf /Library/Audio/Plug-Ins/HAL/X1EAudio.driver
    sudo cp -RX /Library/Audio/Plug-Ins/HAL_Backup/X1EAudio.driver.orig /Library/Audio/Plug-Ins/HAL/X1EAudio.driver
    sudo chown -R root:wheel /Library/Audio/Plug-Ins/HAL/X1EAudio.driver
    sudo killall coreaudiod || true
    sleep 2
    system_profiler SPAudioDataType
  '
  echo "回滚完成。"
  exit 0
fi

if [[ ! -d "$BUNDLE" ]]; then
  echo "错误：未找到构建产物 $BUNDLE，请先运行 bash build-x1e-audio-ns.sh" >&2
  exit 1
fi

echo "==> [1/3] 上传增强版 X1EAudio.driver 与 x1e-audio-dsp CLI 到 $YOGA_HOST:/tmp/"
ssh "${SSH_OPTS[@]}" "$YOGA_HOST" "rm -rf /tmp/X1EAudio.driver.new /tmp/x1e-audio-dsp.new"
scp "${SSH_OPTS[@]}" -rq "$BUNDLE" "$YOGA_HOST:/tmp/X1EAudio.driver.new"
if [[ -f "$ROOT/x1e-audio-dsp.py" ]]; then
  scp "${SSH_OPTS[@]}" -q "$ROOT/x1e-audio-dsp.py" "$YOGA_HOST:/tmp/x1e-audio-dsp.new"
fi

echo "==> [2/3] 备份原版驱动、安装新驱动与 CLI、初始化免密 DSP 配置目录并重启 coreaudiod"
ssh "${SSH_OPTS[@]}" -t "$YOGA_HOST" '
  set -euo pipefail
  sudo mkdir -p /Library/Audio/Plug-Ins/HAL_Backup /usr/local/bin
  if [ ! -d /Library/Audio/Plug-Ins/HAL_Backup/X1EAudio.driver.orig ] && [ -d /Library/Audio/Plug-Ins/HAL/X1EAudio.driver ]; then
    sudo cp -RX /Library/Audio/Plug-Ins/HAL/X1EAudio.driver /Library/Audio/Plug-Ins/HAL_Backup/X1EAudio.driver.orig
    echo "原版已备份至 /Library/Audio/Plug-Ins/HAL_Backup/X1EAudio.driver.orig"
  fi
  sudo rm -rf /Library/Audio/Plug-Ins/HAL/X1EAudio.driver
  sudo cp -RX /tmp/X1EAudio.driver.new /Library/Audio/Plug-Ins/HAL/X1EAudio.driver
  sudo chown -R root:wheel /Library/Audio/Plug-Ins/HAL/X1EAudio.driver
  if [ -f /tmp/x1e-audio-dsp.new ]; then
    sudo cp /tmp/x1e-audio-dsp.new /usr/local/bin/x1e-audio-dsp
    sudo chmod 755 /usr/local/bin/x1e-audio-dsp
    rm -f /tmp/x1e-audio-dsp.new
  fi
  mkdir -p /Users/Shared/X1EAudio
  chmod 775 /Users/Shared/X1EAudio || true
  rm -rf /tmp/X1EAudio.driver.new
  sudo killall coreaudiod || true
  sleep 2
  echo "==> [3/3] 检查系统音频设备与 DSP 状态："
  system_profiler SPAudioDataType
  if [ -x /usr/local/bin/x1e-audio-dsp ]; then
    /usr/local/bin/x1e-audio-dsp status || true
  fi
'
echo "部署完成！如需查看降噪实时日志，可在 Yoga 上运行："
echo "  /usr/bin/log show --style compact --last 2m --predicate 'subsystem == \"com.x1e.audio.hal\"'"
