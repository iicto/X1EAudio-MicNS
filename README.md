# X1EAudio-MicNS

为 **Lenovo Yoga Slim 7x (83ED / Snapdragon X Elite X1E-78-100)** 黑苹果（macOS 27.3）打造的 **RNNoise 实时降噪麦克风 CoreAudio HAL 驱动插件**。

本项目将 [mccding/Snapdragon8Elite-Hackintosh](https://github.com/mccding/Snapdragon8Elite-Hackintosh) 的 `PianoMicNS` 降噪核心（`RNNoise`，48 kHz / 10 ms 帧块）移植并合入 [sqlsec/Snapdragon-Hackintosh](https://github.com/sqlsec/Snapdragon-Hackintosh) 的 `X1EAudio.driver`，以**单插件双设备**架构实现：

- **零内核改动 / 零 Kernel Collection 重编**：用户态热部署，5 秒无痛回滚。
- **零并发冲突**：单一插件复用唯一 `X1EAudioUserClient` 连接并在用户态维护输出/输入分方向引用计数，避免触发内核 `clientClose()` 清零 `halWant` 误停扬声器。
- **保留原有默认设备**：原有 `Yoga Slim 7x Audio`（4 扬声器 + 原始双麦）保持默认不变，额外暴露独立输入设备 **`Yoga Slim 7x Mic (Noise Reduced)`**（48 kHz 单声道 Float32，固定延迟 70 ms）。

## 实测表现

在 Yoga Slim 7x（macOS 27.3 `26C60`）实机连续录音 123 秒与宿主机单测结果：

- **粉红噪声抑制（单测）**：`34.2 dB`（静音零输出、无 NaN/Inf）
- **实机单块 RNNoise 推理耗时**：平均 `258.4 µs`（峰值 `990.6 µs`，单核 CPU 占用 `2.58%`）
- **实机连续交付**：`5,911,552` 帧（12,320 块），`missing = 0`，`drops = 0`，`repeats = 0`
- **并发防误杀**：原设备播放/运行期间启停降噪麦，回调全程稳定 `94 次/秒` 无中断

## 目录结构

| 文件 / 目录 | 说明 |
| :--- | :--- |
| `X1EAudioAbi.h` | 内核 `X1EAudio` 共享内存环 ABI 定义 |
| `X1EMicNsCore.h` / `X1EMicNsCore.c` | 适配 `X1EAudio` 65536 帧双声道输入环的 RNNoise 降噪状态机（支持 4 种双麦下混与写指针跳变自动重锚） |
| `X1EAudioPlugIn.c` | 双设备 CoreAudio `AudioServerPlugIn` 实现与分方向引用计数 |
| `Info.plist` | CoreAudio HAL 插件清单（`com.x1e.audio.hal`） |
| `third_party/rnnoise/` | 上游 Xiph RNNoise 源码（BSD-3-Clause） |
| `tests/x1e_micns_host.c` | 宿主机全链路单测（下混、环回绕、降噪、±200 ppm 漂移、跳变重锚、并发引用计数） |
| `tests/x1e_audio_probe.c` | Yoga 7X 实机 CoreAudio 设备与并发验证探针 |
| `build-x1e-audio-ns.sh` | 一键单测 + 交叉编译通用胖包（`arm64e + arm64`）与薄 `arm64e` 包 + 签名门禁 |
| `deploy-to-yoga.sh` | 通过 SSH 备份原版、热部署新驱动及一键回滚脚本 |

## 快速构建与部署

### 1. 本机单测与交叉编译（任意 macOS + Xcode CLT）

```bash
bash build-x1e-audio-ns.sh
```

构建完成后产出：
- `out/X1EAudio.driver`：通用胖包（`arm64 + arm64e`，默认部署，适用于带 `amfi_get_out_of_my_way=1` 的 Yoga 7X）
- `out/thin-arm64e/X1EAudio.driver`：薄 `arm64e` 切片（供严格 TrustCache 模式提取 CDHash 使用）

### 2. 热部署到 Yoga Slim 7x

也可直接从 [Releases](../../releases) 下载预编译的 `X1EAudio.driver.zip` 解压至 `out/` 后运行：

```bash
# 备份原版驱动并热部署（自动重启 coreaudiod）
bash deploy-to-yoga.sh <用户名>@<Yoga_IP>

# 如有异常，一键秒级回滚原版驱动
bash deploy-to-yoga.sh <用户名>@<Yoga_IP> --rollback
```

### 3. 查看实时降噪日志

在 Yoga 7X 终端执行：

```bash
/usr/bin/log show --style compact --last 2m --predicate 'subsystem == "com.x1e.audio.hal"'
```

### 双麦下混模式说明

默认采用左右双麦平均下混（`X1E_MIC_MIX_AVG`）。如需针对单麦或反相场景调优，可在编译 `X1EAudioPlugIn.c` 时传入 `-DX1E_MICNS_DEFAULT_MIX=X1E_MIC_MIX_CH0`（可选 `X1E_MIC_MIX_AVG` / `X1E_MIC_MIX_CH0` / `X1E_MIC_MIX_CH1` / `X1E_MIC_MIX_DIFF`）。

## 致谢与协议

详见 [NOTICE.md](NOTICE.md)。原创整合与适配代码采用 BSD-2-Clause-Patent，内嵌 `third_party/rnnoise` 保持其原有 BSD-3-Clause 协议。
