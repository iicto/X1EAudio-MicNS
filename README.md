# X1EAudio-MicNS (v2.3.0 · 跨深睡自愈 + 多客户端 Pre-DSP 混音母线版)

为 **Lenovo Yoga Slim 7x (`83ED` / Snapdragon X Elite `X1E-78-100` · 4 颗高通 WSA8845 智能功放)** 黑苹果（macOS 27.3）打造的 **全链路高保真音频核心驱动套件**。

v2.3.0 在 **4 通道 Linkwitz-Riley 主动分频声学引擎（DSP V2.1）** 与 **RNNoise AI 降噪麦（V2.2）** 基础上，彻底重构 CoreAudio HAL 输出并发混音与跨深睡时钟重锚架构，根治跨夜深睡及多客户端并发（如 `UURemote` + `Chrome` + 微信/系统提示音）导致的爆音、锯齿切音与 1.365 秒残帧回音，并与 [Lenovo-Yoga-Slim-7x-X1EControlBar](https://github.com/iicto/Lenovo-Yoga-Slim-7x-X1EControlBar) 深度联动：

- **v2.3.0 跨深睡自愈 + 多客户端 Pre-DSP 混音母线（核心稳定性根治）**：
  - **Pre-DSP Float32 时间轴混音环 (`gMixRing`) + 覆写内核环**：废除旧版“先各自过非线性 DSP 再 `satAddS16` 硬累加”架构；所有并发 `HALS_IOContext` 先在 `os_unfair_lock` 保护下的 Float32 母线环中无损线性求和，按双保险单调水位（32 ms 零额外延迟汇聚窗 + 80 ms 防内核欠载硬底线 + 120 ms 假死客户端自动剔除）唯一一次通过 4ch DSP，并以 `memcpy` 直接覆写内核 `gOut`，彻底消除每周期 `gDsp` 误复位爆音、叠加硬削波与 1.365 秒循环回音；
  - **跨深睡唤醒 + 内核输出重启自动重锚**：实时监测 `mach_continuous_time() - mach_absolute_time()` 跃增（>50 ms）与内核 `X1EAudioOutputRunning` 跌落重启，唤醒瞬间在叶锁 `gClockLock` 下原子刷新 `gZeroOrigin/gZeroSeed` 与 `gNsAnchorHost/gNsSeed`，强制 `coreaudiod` 重锚全部常驻上下文，同时拦截跨睡眠未同步的过期/错位时间戳包；
  - **降噪麦多客户端并发锁与唤醒同步**：新增 `gNsIoLock` 保护 `kNsDevice` 并发读取与 `gWakeEpoch` 同步重锚，通过 `ThreadSanitizer` 零数据竞争验证。

- **四扬声器 4 通道独立分频与声学校准（DSP V2.1）**：
  - 4 阶 Linkwitz-Riley (`LR4`) 精准高低音分频（`1850–2050 Hz`）+ 次低音保护高通（`90–108 Hz`），配套新版 `unique_id` 硬件对齐内核默认直通映射 `[0, 1, 2, 3]`（旧版未对齐内核可通过 `x1e-audio-dsp swap-wt on` 切为 `[1, 0, 3, 2]`）；
  - **心理声学虚拟低音**：二/三次非线性谐波合成，突破轻薄本微型扬声器物理下潜瓶颈；
  - **高低音双段独立防抽吸 DRC**：低音鼓点绝不压暗高音细节，彻底解决传统宽带压缩发闷/高音偏冲问题；
  - **10 段 ISO 图形均衡器 (`31 Hz – 16 kHz`) + 音量联动动态等响度 + 低频居中中高频宽声场**；
  - **2 ms 预读零毛刺真峰值限幅器**：100% 系统音量下零削波、零拍边破音；
  - **13 套精心声学校准预设 + 150 ms 免密码热加载**：直接监听 `/Users/Shared/X1EAudio/dsp.json`，支持命令行 `x1e-audio-dsp` 与 `X1EControlBar v1.6.0` 图形界面无感实时调音。
- **RNNoise 实时 AI 降噪麦克风 V2.2（支持 0.15 秒免密热调与全局闭麦）**：
  - 单一插件复用唯一 `X1EAudioUserClient` 连接并在用户态维护输出/输入分方向引用计数，避免误停扬声器；
  - 原有 `Yoga Slim 7x Audio` 保持默认输出，独立暴露 **`Yoga Slim 7x Mic (Noise Reduced)`**（48 kHz 单声道 Float32，固定延迟 70 ms）；
  - 新增 `mic_ns_strength`（`0.0–1.0` 干湿比）、`mic_gain_db`（`-6 ~ +18 dB` 软件前置增益 + `tanh` 防爆音软限幅）、`mic_vad_gate`（120 ms 柔和背景静音门）、`mic_mute`（同时作用于降噪麦与原始双麦的 HAL 全局硬静音）与 `mic_mix_mode`（`avg / ch0 / ch1 / diff` 双麦热切）；
  - 仅在录音活跃时每 450 ms 后台原子导出 `/Users/Shared/X1EAudio/mic_status.json`（待机 0 I/O 零唤醒），供控制台实时展示降噪抑制 dB 与人声 VAD 概率。
- **配套内核硬件功放解封（`iicto/Snapdragon-Hackintosh`）**：
  - 修正 WSA8845 `DRE_CTL_1 (0x34B1)` 反相增益编码，开机默认物理模拟推力从 `-6.0 dB (0x12)` 安全解封至 **低音 `+3.0 dB (0x0C)` / 高音 `0.0 dB (0x0E)`**，并提供 `debug.x1e_audio_woofer_pa_db`（红线上限 `+9.0 dB`）与 `debug.x1e_audio_tweeter_pa_db`（红线上限 `+3.0 dB`）实时调参接口。

## 实测与自动化门禁表现

- **DSP V2.1 声学单测（ASan + UBSan, `-Wall -Wextra -Werror`）**：7/7 全绿
  - LR4 分频叠加误差 `-0.05 dB`；70 Hz 虚拟低音谐波补回 `+10.33 dB`；双段 DRC 低音对高音抽吸偏差 `0.000 dB`；10 段 GEQ 1 kHz `+6 dB` 实测 `+6.00 dB`；2 ms 预读限幅 `+15 dBFS` 稳锁 `31604/32767`；14 套预设切换与连续拖滑块无爆音顿挫。
- **RNNoise 降噪麦、多客户端并发与跨深睡（ASan + UBSan + TSan 宿主机单测 + 实机）**：10/10 全绿
  - 粉红噪声抑制 `34.2 dB`；干湿比 `0/50/100%` 抑制 `0.0 / 6.0 / 26.1 dB` 单调通过；`+18 dB` 软限幅峰值稳锁 `0.990`；硬静音严格 `0.000000`；实机单块推理均值 `258.4 µs`（单核占用 `2.58%`）；
  - 3 客户端异帧长并发重叠写入（含预先污染全环脏数据）**0 非预期 DSP 复位 / 0 削波 / 0 残帧回音**；9.5 h 跨深睡双 `seed` 自动重锚 + 100% 拦截过期僵尸包；突发新客户端空降 32 ms 汇聚窗 0 截断 + 假死客户端防欠载兜底；5 线程 RT 并发 `ThreadSanitizer` 0 竞争。

## 目录结构

| 文件 / 目录 | 说明 |
| :--- | :--- |
| `X1EAudioAbi.h` | 内核 `X1EAudio` 共享内存环与 4 通道 ABI 定义 |
| `X1EAudioDsp.h` / `X1EAudioDsp.c` | DSP V2.1 四扬声器声学引擎（LR4 分频、虚拟低音、双段 DRC、10 段 GEQ、等响度、2 ms 预读限幅、13 套预设、150 ms 热加载） |
| `X1EMicNsCore.h` / `X1EMicNsCore.c` | 适配 `X1EAudio` 双声道输入环的 RNNoise 降噪状态机 |
| `X1EAudioPlugIn.c` | 双设备 CoreAudio `AudioServerPlugIn` 实现（4 通道 DSP 输出 + RNNoise 降噪麦 + 分方向引用计数） |
| `x1e-audio-dsp.py` | 命令行实时调音与硬件诊断工具（安装至 `/usr/local/bin/x1e-audio-dsp`） |
| `Info.plist` | CoreAudio HAL 插件清单（`com.x1e.audio.hal`） |
| `third_party/rnnoise/` | 上游 Xiph RNNoise 源码（BSD-3-Clause） |
| `tests/test_audio_dsp.c` | DSP V2.1 全链路 ASan/UBSan 声学单测（7 项门禁） |
| `tests/x1e_micns_host.c` | RNNoise、多客户端并发混音与跨深睡重锚全链路单测（10 项门禁，ASan/UBSan/TSan） |
| `docs/Yoga_Slim_7x_音频优化与排障维护手册.md` | Yoga Slim 7x 音频优化、合盖唤醒排障与调音完整中文维护手册 |
| `build-x1e-audio-ns.sh` | 一键全套单测 + 交叉编译通用胖包（`arm64e + arm64`）与薄 `arm64e` 包 + 签名门禁 |
| `deploy-to-yoga.sh` | 通过 SSH 备份原版、热部署驱动与 `x1e-audio-dsp` CLI 及一键回滚脚本 |

## 快速构建与部署

### 1. 本机全套单测与交叉编译（任意 macOS + Xcode CLT）

```bash
bash build-x1e-audio-ns.sh
```

构建完成后产出：
- `out/X1EAudio.driver`：通用胖包（`arm64 + arm64e`，默认部署）
- `out/thin-arm64e/X1EAudio.driver`：薄 `arm64e` 切片（供严格 TrustCache 模式提取 CDHash 使用）

### 2. 热部署到 Yoga Slim 7x

也可直接从 [Releases](../../releases) 下载预编译的 `X1EAudio-v2.3.0-driver.zip` 解压至 `out/` 后运行：

```bash
# 备份原版驱动，热部署合体驱动 + /usr/local/bin/x1e-audio-dsp 并重启 coreaudiod
bash deploy-to-yoga.sh <用户名>@<Yoga_IP>

# 如有异常，一键秒级回滚原版驱动
bash deploy-to-yoga.sh <用户名>@<Yoga_IP> --rollback
```

### 3. 实时切预设与查看状态

推荐使用菜单栏控制台 [Lenovo-Yoga-Slim-7x-X1EControlBar v1.7.0](https://github.com/iicto/Lenovo-Yoga-Slim-7x-X1EControlBar) 的「音效工坊」可视化免密实时调音，也可用命令行工具：

```bash
/usr/local/bin/x1e-audio-dsp status
/usr/local/bin/x1e-audio-dsp preset macbook                           # 切换扬声器预设
/usr/local/bin/x1e-audio-dsp mic --strength 0.85 --gain 3 --mix avg   # 0.15 秒热调 AI 降噪麦
/usr/local/bin/x1e-audio-dsp mic --mute on                            # 一键全局闭麦
```

详细声学原理、硬件功放反相编码表与排障流程见 [docs/Yoga_Slim_7x_音频优化与排障维护手册.md](docs/Yoga_Slim_7x_音频优化与排障维护手册.md)。

## 致谢与协议

详见 [NOTICE.md](NOTICE.md)。原创整合与适配代码采用 BSD-2-Clause-Patent，内嵌 `third_party/rnnoise` 保持其原有 BSD-3-Clause 协议。
