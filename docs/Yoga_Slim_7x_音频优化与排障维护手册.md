# 联想 Yoga Slim 7x (83ED) macOS 音频优化与排障维护手册

> **适用机型**：联想 Yoga Slim 7x Gen 9（型号 `83ED`，骁龙 X Elite `X1E-78-100`，内置 4 颗高通 WSA8845 智能功放）  
> **适用系统**：macOS 27.3 (`26C60`) + Ubuntu 25.04 (`aarch64`) 双系统  
> **优化方案**：**路线 1（用户态音频插件 4 通道独立数字信号处理 + 内核 4 通道双向兼容直传）**

---

## 一、四扬声器硬件结构与优化原理

这台笔记本内部配有 **4 颗独立功放芯片（WSA8845）**，分别驱动 2 颗低音喇叭与 2 颗高音喇叭，由高通音频协处理器（ADSP）通过 4 条独立通道（48 kHz / 16 位）直接供电驱动。

### 1.1 四颗物理喇叭的通道对应关系

| 逻辑通道 | 硬件总线与编号 | 默认对应的物理喇叭 | 保护与调音重点 |
| :---: | :---: | :---: | :--- |
| **通道 0** | `SWR0` 设备 1 | **左低音喇叭** | 滤除 `120 Hz` 以下超低频（防止振膜拍边破音），只保留 `1.6 kHz` 以下低中频 |
| **通道 1** | `SWR0` 设备 2 | **左高音喇叭** | **强制滤除 `1.6 kHz` 以下低频**（硬性下限 `800 Hz`，防止低音大振幅烧坏高音单元） |
| **通道 2** | `SWR2` 设备 1 | **右低音喇叭** | 同左低音（`120 Hz ~ 1.6 kHz` 带通滤波 + 腔体均衡校准） |
| **通道 3** | `SWR2` 设备 2 | **右高音喇叭** | 同左高音（`1.6 kHz` 以上高通 + `10 kHz` 柔化，消除刺耳毛刺） |

### 1.2 优化后的完整声音处理流程

```mermaid
flowchart LR
    A["系统混音输出 (立体声 48 kHz)"] --> B["前级处理 (声场拓宽 + 动态响度压缩)"]
    B --> C["低音支路 (左/右): 120Hz 高通 + 1.6kHz 低通 + 均衡器 + 防破音限幅"]
    B --> D["高音支路 (左/右): 1.6kHz 高通 + 10kHz 柔化 + 均衡器 + 防破音限幅"]
    C --> E["512 KB 四通道共享内存环 (向下兼容旧版两通道)"]
    D --> E
    E --> F["系统内核驱动 (零加工直接搬运四通道数据)"]
    F --> G["高通音频协处理器 (ADSP)"]
    G --> H["四颗 WSA8845 独立功放与高低音喇叭"]
    J["配置文件 com.x1e.audio.dsp.json (后台每秒无感热更新)"] -.-> B
```

### 1.3 为什么优化后音质会有质的飞跃？
- **以前（原始状态）**：系统把未经分频的立体声直接复制成 4 份灌进高低音喇叭，导致小高音被迫吃低音、高低音中频互相打架抵消，同时为防烧喇叭把功放音量压死在 `-6 dB`，听起来又小、又平、发闷。
- **现在（优化方案）**：采用双精度 4 阶线性相位对齐分频器（LR4），让低音只干低音的活、高音只干高音的活（分频点叠加误差仅 `-0.05 dB`），配合腔体共振校正、动态响度提升、声场拓宽和四通道防破音砖墙限幅器，既保护物理喇叭，又获得接近 Windows 杜比音效的通透、饱满与立体感。

### 1.4 相关核心文件位置
- 共享内存协议：`tools/stage1-kc/native-audio/X1EAudioAbi.h`
- 内核音频引擎：`tools/stage1-kc/native-audio/X1EAudioEngine.h`（及 `tools/stage1-kc/native-display/X1EGopDisplay.cpp` 中的硬件功放增益接口）
- 四通道数字音效引擎：`tools/stage1-kc/native-audio/hal/X1EAudioDsp.h`、`tools/stage1-kc/native-audio/hal/X1EAudioDsp.c`
- 系统音频插件与编译脚本：`tools/stage1-kc/native-audio/hal/X1EAudioPlugIn.c`、`tools/stage1-kc/native-audio/hal/build-hal-on-mac.sh`
- 音效切换与定位命令行工具：`tools/macos/x1e-audio-dsp.py`
- 离线自动化测试程序：`tools/stage1-kc/native-audio/test_audio_dsp.c`

---

## 二、安全编译、部署与一键回滚操作指南

### 2.1 新旧版本双向兼容保证（任意混搭都不会无声）
新版内核与新版音频插件之间加入了自动握手协议，无论您是先升级内核还是先升级音频插件，或者临时回滚其中任意一方，都不会出现协议不匹配导致没声音的情况：

| 内核版本 | 音频插件版本 | 实际运行状态 | 效果说明 |
| :---: | :---: | :--- | :--- |
| **新版（支持四通道）** | **新版（带音效引擎）** | **真四通道高低音独立分频 + 音效** | 最佳完整状态，状态栏显示 `out4ch=1` |
| 旧版（仅两通道） | **新版（带音效引擎）** | **两通道降级模式** | 自动保留声场拓宽、动态响度和防破音限幅，正常出声 |
| **新版（支持四通道）** | 旧版（无音效引擎） | **两通道兼容模式** | 内核保持原来的复制模式，正常出声，显示 `out4ch=0` |

### 2.2 在 Ubuntu 下编译、部署与回滚内核

> [!CAUTION]
> **引导分区（EFI）操作铁律**：严禁在 macOS 系统下挂载修改 EFI 引导分区；所有内核替换必须在 Ubuntu 下完成双备份（本地备份目录 + EFI 分区根目录下的 `OC_Backups`），只替换 `kc-x1e.macho` 和 `kc-x1e.macho.adt`，绝不覆盖个人 Wi-Fi 配置所在的 `.gpuaddon`、`.trustcache` 和启动配置文件 `unixnu.toml`。

```bash
# 1. 编译新版内核集合
cd ~/Documents/Github/Snapdragon-Hackintosh
bash tools/stage1-kc/build-kc-x1e.sh

# 2. 离线结构完整性校验
python3 -c 'import sys; sys.path.insert(0,"tools/stage1-kc"); import verify_stage1_kc as v; v.verify_kc(v.KC_PATH.read_bytes())'

# 3. 安全双备份、哈希校验、写入引导分区并重启进入 macOS
sudo bash tools/deploy-sync-20261220-safe.sh && sudo reboot
```

**一键还原旧版内核（在 Ubuntu 下执行）**：
```bash
# 将 <备份目录名> 替换为 build/esp-backup/ 下的历史备份文件夹名（如 09:12 正常出声版）
BK=~/Documents/Github/Snapdragon-Hackintosh/build/esp-backup/<备份目录名>/Payloads
DST=/boot/efi/EFI/UniXNU/Payloads
sudo install -m 644 "$BK/kc-x1e.macho" "$DST/kc-x1e.macho"
sudo install -m 644 "$BK/kc-x1e.macho.adt" "$DST/kc-x1e.macho.adt"
sync && sha256sum "$DST/kc-x1e.macho" "$DST/kc-x1e.macho.adt"
```

### 2.3 在 macOS 下编译、安装与回滚音频插件

```bash
# 1. 在 Yoga 的 macOS 本机直接编译并签名音频插件
cd ~/x1e-audio-work
bash tools/stage1-kc/native-audio/hal/build-hal-on-mac.sh --local

# 2. 首次覆盖前务必备份原有音频插件
sudo cp -a /Library/Audio/Plug-Ins/HAL/X1EAudio.driver /Library/Audio/Plug-Ins/HAL/X1EAudio.driver.bak

# 3. 安装新版插件并重启音频服务（2 秒生效，无需重启电脑）
sudo rm -rf /Library/Audio/Plug-Ins/HAL/X1EAudio.driver
sudo cp -a build/stage5-audio/X1EAudio.driver /Library/Audio/Plug-Ins/HAL/X1EAudio.driver
sudo killall coreaudiod

# 4. 检查是否成功握手进入四通道模式（输出中应包含 out4ch=1）
sysctl debug.x1e_audio_status
```

**一键还原旧版音频插件（在 macOS 下执行）**：
```bash
sudo rm -rf /Library/Audio/Plug-Ins/HAL/X1EAudio.driver
sudo cp -a /Library/Audio/Plug-Ins/HAL/X1EAudio.driver.bak /Library/Audio/Plug-Ins/HAL/X1EAudio.driver
sudo killall coreaudiod
```

---

## 三、首次启用必做：四颗物理喇叭定位与安全红线

> [!WARNING]
> **保护喇叭的四条安全红线**
> 1. **先做单通道听音定位**：首次安装后，务必逐个点亮 4 个通道，亲耳确认低音和高音没有接反。
> 2. **高音防烧硬下限**：高音分频点程序内强制不得低于 `800 Hz`（默认 `1600 Hz`，在 `100 Hz` 低频处衰减超过 `220 dB`）。
> 3. **低音防拍边硬下限**：低音高通程序内强制不得低于 `80 Hz`（默认 `120 Hz`，在 `30 Hz` 次声波处衰减超过 `48 dB`）。
> 4. **硬件功放增益循序微调**：内核默认维持保守的 `-6.0 dB`（增益码 `18`）；在确认分频和喇叭位置完全正确之前，**切勿盲目调高硬件功放增益**。

### 逐颗喇叭定位操作步骤
1. 先把 macOS 系统音量调低到 **20%**，循环播放一段普通音乐。
2. 依次运行以下命令，把耳朵贴近机身确认每颗喇叭的位置和音色（低音多在底部/掌托侧，高音多在键盘两侧/转轴附近）：
   ```bash
   sudo python3 tools/macos/x1e-audio-dsp.py locate 0   # 预期：左低音发声
   sudo python3 tools/macos/x1e-audio-dsp.py locate 1   # 预期：左高音发声
   sudo python3 tools/macos/x1e-audio-dsp.py locate 2   # 预期：右低音发声
   sudo python3 tools/macos/x1e-audio-dsp.py locate 3   # 预期：右高音发声
   sudo python3 tools/macos/x1e-audio-dsp.py locate all # 恢复四颗喇叭全部发声
   ```
3. 如果实际听下来发现高音和低音顺序相反，执行下面一条命令即可永久对调（以后切换音效预设时会自动保留这次校准）：
   ```bash
   sudo python3 tools/macos/x1e-audio-dsp.py swap-wt on
   ```

---

## 四、日常音效热切换与进阶调音

配置文件固定放在 `/Library/Preferences/com.x1e.audio.dsp.json`（权限 `0644`，适配 macOS 音频服务沙盒权限）。音频插件后台每秒自动检测一次文件变动，修改后 **1 秒内自动平滑淡入生效，完全没有“咔哒”爆音，也无需重启音频服务**。

### 4.1 常用音效切换命令

```bash
# 查看当前生效的配置
python3 tools/macos/x1e-audio-dsp.py show

# 一键无感热切换 5 套内置音效预设
sudo python3 tools/macos/x1e-audio-dsp.py preset balanced  # 日常均衡（默认推荐）
sudo python3 tools/macos/x1e-audio-dsp.py preset cinema    # 影院杜比风格（声场宽、低音厚、响度高）
sudo python3 tools/macos/x1e-audio-dsp.py preset music     # 高保真音乐（保留自然动态、高频细腻）
sudo python3 tools/macos/x1e-audio-dsp.py preset voice     # 清晰人声/会议（突出人声、减少闷响）
sudo python3 tools/macos/x1e-audio-dsp.py preset bypass    # 原始直通（随时和音效模式做 1 秒对比）

# 在当前预设基础上在线微调参数（示例：略微加宽声场与加重低音）
sudo python3 tools/macos/x1e-audio-dsp.py tune --width 1.25 --woofer-gain 1.0 --tweeter-gain -3.2 --drc-makeup 3.5
```

### 4.2 五套内置音效预设对比表

| 预设名称 | 声场宽度 | 动态响度补偿 | 低音高通 / 分频点 | 低音 / 高音平衡 | 推荐场景 |
| :--- | :---: | :---: | :---: | :---: | :--- |
| **日常均衡 (`balanced`)** | `1.10` | 轻度 (`+2.5 dB`) | `120 Hz` / `1600 Hz` | `0.0` / `-3.5 dB` | 日常综合浏览与视频 |
| **影院模式 (`cinema`)** | `1.30` | 中强 (`+4.5 dB`) | `115 Hz` / `1500 Hz` | `+1.0` / `-3.0 dB` | 电影、剧集（听感最接近杜比） |
| **音乐模式 (`music`)** | `1.08` | 极轻 (`+1.5 dB`) | `110 Hz` / `1650 Hz` | `0.0` / `-3.8 dB` | 听歌、无损音乐 |
| **人声模式 (`voice`)** | `1.00` | 中度 (`+3.5 dB`) | `150 Hz` / `1600 Hz` | `-1.5` / `-3.0 dB` | 播客、网课、视频会议 |
| **原始直通 (`bypass`)** | `1.00` | 关闭 | 关闭 | `0.0` / `0.0 dB` | 1 秒盲听对比优化前后差异 |

### 4.3 进阶：安全释放硬件功放最大音量
等您确认四颗喇叭分频正常、满音量听歌没有任何杂音后，可以适当调高内核里的硬件功放增益（每加 1 档约增加 `1.5 dB`）：

```bash
# 查看当前功放增益码（默认 18，对应 -6.0 dB）
sysctl debug.x1e_audio_pa_gain

# 温和提升到 20（对应 -3.0 dB），试听确认大音量不失真
sudo sysctl -w debug.x1e_audio_pa_gain=20

# 程序内硬性安全范围：8 (-21 dB) 到 22 (0 dB)
# 建议日常长期使用不超过 20 (-3.0 dB)，兼顾宏亮音量与喇叭寿命
```

### 4.4 自定义配置文件模板（`/Library/Preferences/com.x1e.audio.dsp.json`）
```json
{
  "preset": "cinema",
  "stereo_width": 1.25,
  "woofer_hpf_hz": 115,
  "crossover_hz": 1550,
  "woofer_gain_db": 0.8,
  "tweeter_gain_db": -3.2,
  "drc_makeup_db": 4.0,
  "channel_map": [0, 1, 2, 3],
  "solo_channel": -1,
  "woofer_eq": [
    { "type": "peaking", "freq_hz": 170, "q": 1.0, "gain_db": 3.0 },
    { "type": "peaking", "freq_hz": 490, "q": 1.4, "gain_db": -2.0 }
  ],
  "tweeter_eq": [
    { "type": "peaking", "freq_hz": 3000, "q": 1.1, "gain_db": 2.0 },
    { "type": "high_shelf", "freq_hz": 10500, "q": 0.71, "gain_db": -2.8 }
  ]
}
```
> **自动防呆限制**：低音高通范围 `[80, 300] Hz`、分频点 `[800, 4000] Hz`、声场宽度 `[0, 1.6]`、单段均衡器增益 `[-12, +9] dB`，低音与高音最多各支持 4 段均衡（`peaking` 峰值、`low_shelf` 低频搁架、`high_shelf` 高频搁架）。哪怕手误填错，引擎也会自动钳位到安全范围，绝不崩溃或烧喇叭。

---

## 五、无声故障排查与历史踩坑档案

### 5.1 一条命令查看音频全链路健康度（macOS）
```bash
sysctl debug.x1e_audio_status debug.x1e_adsp_pas_status debug.x1e_audio_pa_gain
```

### 5.2 四颗功放芯片状态“黄金判据表”

| 诊断字段 | 正常出声状态 | 异常/无声状态 | 通俗含义与排查重点 |
| :--- | :--- | :--- | :--- |
| **`amp`** | `802f010f / 802f020f` | `8020010f / 8020020f` | 第 3~4 位十六进制代表功放状态机：`2f` = 功放已正常开启发声；`20` = 功放卡在保护/挂起态 |
| **`diag`** | `50000b0` | `5020000` | `5` 表示 WSA8845 芯片正常；中间 `00` 无错 / `02` 报错；末尾 `b0` 功放输出开 / `00` 输出关 |
| **`out4ch`** | `1`（新版完整态） | `0`（兼容/旧插件） | 确认四通道独立分频模式是否已成功开启 |
| **`pcmNZ`** | 播放声音时不断变大 | 一直为 `0` | 一直为 `0` 说明声音没送进内核（查默认输出设备、静音或重启音频服务）；不断变大却没声说明卡在功放或内核 |
| **`periodErr`** | `0` | 持续增长 | 音频内存传输（DMA）或内存映射（SMMU）出现异常 |

### 5.3 绕过系统音量与插件的“内核直接滴声测试”
分不清是系统软件静音还是底层驱动故障时，执行：
```bash
sudo sysctl -w debug.x1e_audio_ctrl=1
```
- **能听到清晰“滴”声（750 Hz）**：硬件、功放和内核 100% 正常，只排查 macOS 音量/输出设备/音频插件即可。
- **听不到声音**：立即核对上表的 `amp` 和 `diag` 字段。

### 5.4 本机真实踩坑记录（以后升级务必避开！）

1. **【2026-12-20 重大踩坑】更新上游 `6ba03ad` 后 4 颗功放全部无声**
   - **现象**：同步上游仓库后，macOS 播放视频与内核测试音均完全无声，`pcmNZ` 正常增长，但 4 颗功放全部卡在 `amp=8020010f/8020020f`、`diag=5020000`。
   - **根因**：上游将 6 个驱动中的内存管理单元全局刷新寄存器偏移从 `0x78u` 改成了 `0x68u`。只改回音频驱动一处无效，因为同在 `0x15000000` 共享总线上的 `X1EFastRpcStd.h`（与音频共用同一个高通音频协处理器）和 USB 驱动写入 `0x68u` 同样会导致功放锁死。
   - **每次同步上游必查的 6 个文件**（本机必须全部保持 `0x78u`）：
     - `tools/stage1-kc/native-audio/X1EAudioEngine.h`
     - `tools/stage1-kc/native-display/X1EFastRpcStd.h`
     - `tools/stage1-kc/native-usb/X1EUsbXhci.cpp`
     - `tools/stage1-kc/native-video/X1EVpu33Engine.h`
     - `tools/stage1-kc/native-camera/X1ECamera.cpp`
     - `tools/stage1-kc/native-cdsp/X1ECdspSmmu.h`

2. **【经典误判辟谣 1】看到 `crash="SFR Init: wdog or kernel error suspected."` 以为协处理器崩溃**
   - **真相**：这是高通音频协处理器每次正常开机时写入内存的**默认初始占位文字**，正常出声时也一模一样，不是故障！真正判断它是否健康看 `st=12 err=0 class=OK`。

3. **【经典误判辟谣 2】Ubuntu 下没声音（只显示 Dummy Output）以为喇叭烧了**
   - **真相**：本机 Ubuntu 6.17 自身声卡驱动报错 `snd-x1e80100 failed with error -22`，导致没注册声卡。确认硬件没坏只需在 Ubuntu 看两处：
     - `cat /sys/class/remoteproc/remoteproc0/state` 显示 `running`（协处理器正常）；
     - `ls /sys/bus/soundwire/devices/` 能看到 4 个 `0217:0204` 设备（4 颗功放全部在线）。

4. **【已修复】第 4 颗功放偶发未起振（导致单边高音偏小）**
   - **现象**：旧版内核偶尔出现 3 颗 `802f/50000b0`、1 颗 `8020/5020000`。
   - **对策**：新版内核在上电后会自动巡检，若发现个别功放未进入 `2f` 运行态，会自动对该单颗芯片执行一次温和重触发自愈。

---

## 六、修改代码或调音算法后的自动化自检命令

每次调整音效算法或滤波器参数后，务必在主机上跑通全套自动化测试（包含内存越界检查、LR4 分频叠加平坦度校验、高/低频物理保护衰减校验、`+12 dBFS` 极端过载防破音压测与性能基准）：

```bash
# 1. 带内存与未定义行为检查的全量单元测试
clang -O2 -std=c99 -Wall -Wextra -Werror -fsanitize=address,undefined \
  tools/stage1-kc/native-audio/hal/X1EAudioDsp.c \
  tools/stage1-kc/native-audio/test_audio_dsp.c -lm \
  -o /tmp/test_audio_dsp_asan && /tmp/test_audio_dsp_asan

# 2. 生产优化级别性能基准（处理 10 秒 48kHz 四通道音频应 < 1% 处理器占用）
clang -O2 -std=c99 -Wall -Wextra -Werror \
  tools/stage1-kc/native-audio/hal/X1EAudioDsp.c \
  tools/stage1-kc/native-audio/test_audio_dsp.c -lm \
  -o /tmp/test_audio_dsp_o2 && /tmp/test_audio_dsp_o2

# 3. 原有音频协议回归测试
clang++ -O2 -Wall -Wextra -Werror tools/stage1-kc/native-audio/test_audio_periods.cpp -o /tmp/test_audio_periods && /tmp/test_audio_periods
clang -O2 -Wall -Wextra -Werror tools/stage1-kc/native-audio/X1EGpr.c tools/stage1-kc/native-audio/X1EAudioReach.c tools/stage1-kc/native-audio/test_audioreach_host.c -o /tmp/test_audioreach_host && /tmp/test_audioreach_host
```

---

## 七、2026-12-20 实机定版校准结论

以下结论均已在 Lenovo Yoga Slim 7x (83ED) 实机 macOS 27.3 (`26C60`) 上完成实测并固化为代码默认值：

1. **4 颗 WSA8845 物理声学映射定版（2026-12-26 新版内核更新为标准直通 `[0, 1, 2, 3]`）**
   - 本机 SoundWire 物理单元为：`WSA0/2 dev1 (id0=0x402170221)` = 高音、`WSA0/2 dev2 (id1=0x402170220)` = 低音。
   - **新版内核（`unified-20261226` `7619a2e` + `2211e4a` 起）**：内核已在 SoundWire 端口层按 `unique_id` 自动将逻辑 `[LW, LT, RW, RT]` 对齐到正确物理功放，因此用户态 `/Users/Shared/X1EAudio/dsp.json` 须使用标准直通 **`"channel_map": [0, 1, 2, 3]`**（`x1e-audio-dsp swap-wt off`），已在 `X1EAudioDsp.c` 与 `x1e-audio-dsp.py` 中更新为出厂默认；若在新内核下沿用旧版 `[1, 0, 3, 2]` 会发生“双重互换”导致低音送入高音单元、声音变小发闷。
   - **旧版未对齐内核（`2026-12-23` 及之前）**：如回退至旧版硬编码 `dev1->offset1` 内核，可执行 `x1e-audio-dsp swap-wt on` 切回 `[1, 0, 3, 2]`。
2. **深度睡眠唤醒无声已彻底根治**
   - 根因：深度睡眠 `mode=2` 释放全部 13 路 PRM 投票前未关闭 ADSP AudioReach 音频图，且唤醒后 LDO 重上电缺少稳压延时，导致唤醒后 ADSP 与 WSA Macro 失步、4 颗 WSA8845 集体触发 `err0=0x02` 卡死在 `0x20`。
   - 修复：睡眠释放 PRM 前先干净执行 `GRAPH_CLOSE` 与 `MEM_UNMAP`；唤醒 `setWsaRailsPower(true)` 后增加 `15 ms` POR 稳压延时并重建 AudioReach 图；`enableSpeakersHardware()` 增强单颗 `initWsa884xChip` 重试自愈。实机验证 `sleep_ok=1 wake_ok=1` 后 4/4 颗 WSA8845 全绿 `802f/50000b0`。
3. **4 通道分频 DSP 与 RNNoise 降噪麦合体驱动**
   - 单一 `/Library/Audio/Plug-Ins/HAL/X1EAudio.driver` 同时承载：
     - **输出（`Yoga Slim 7x Audio`）**：`out4ch=1` 4 通道 LR4 高低音独立分频 + EQ + 软膝 DRC + 声场拓宽 + 4 通道独立砖墙限幅 + 16 位饱和累加混音 + `StartIO` 自动重申 4ch 握手（防止 `killall coreaudiod` 重启竞态误清零 `out4ch`）；
     - **输入（`Yoga Slim 7x Mic (Noise Reduced)`）**：RNNoise AI 实时降噪单声道输入（实测抑制 `34.2 dB`），并采用读写分离引用计数（关闭降噪麦绝不中断扬声器外放）。
4. **推荐日常持久化配置**
   - 免密实时配置文件（优先）：`/Users/Shared/X1EAudio/dsp.json`（普通用户可写，驱动每 `150 ms` 无锁热加载，回退 `/Library/Preferences/com.x1e.audio.dsp.json`）。
   - 命令行控制（无需 `sudo`）：`/usr/local/bin/x1e-audio-dsp preset macbook|cinema|magic-boost|night|music|bass-boost|pop|vocal|classical|electronic|gaming|soft-treble|bypass`。

---

## 八、DSP V2.1 与 X1EControlBar v1.6.0 仿 SoundSource 音效工坊

2026-12-21 新增完整 **DSP V2.1 声学引擎** 并无缝整合进 **`X1EControlBar.app v1.6.0 (Build 8)`** 菜单栏控制台：

1. **五大声学内核升级（彻底解决高音偏冲、低音不足）**：
   - **实听校准底座**：全预设分频点上移至 `1850~2050 Hz`、高音配平压柔至 `-2.2 ~ -5.2 dB` 且双段 DRC 高音补偿比低音低 `4.0~5.0 dB`、低音高通下潜至 `90~108 Hz`。
   - **心理声学虚拟低音**：提取 `45~115 Hz` 超低频能量合成温暖 2/3 次谐波（单测 70 Hz 补回 `+10.33 dB`），不伤振膜却明显加深低音厚度。
   - **高低音双段独立 DRC**：单测满幅低音对高音的抽吸偏差仅 `0.000 dB`，杜绝低音压暗人声。
   - **前级 10 段 ISO 图形均衡器**：`32 / 64 / 125 / 250 / 500 / 1k / 2k / 4k / 8k / 16k Hz`（单测 `1 kHz +6 dB` 精准 `+6.00 dB`，`0 dB` 频段零开销跳过）。
   - **2 ms 预读真峰值限幅器 + 150 ms 免密码热切换**：拖动滑块或 EQ 时不重置滤波器延迟线，实现 0 断音连续丝滑调音。
2. **13 套仿 SoundSource 场景预设 + 菜单栏控制台集成**：
   - 在 `X1EControlBar v1.6.0` 顶栏切换 **「音效工坊」** 标签，或右键状态栏图标展开 **「🎛 音效」** 子菜单，即可 0.15 秒免密码切换全部 13 套预设、拖动 **魔力增响 / 低音厚度 / 高音柔化 / 空间声场** 四维滑块、手调 10 段 EQ 推子并保存/调用个人自定义预设。
3. **WSA8845 硬件模拟增益真值表（供阶段二内核解封参考）**：
   - 核对主线 `wsa884x.c` 确认寄存器 `0x34B1 (DRE_CTL_1)` 为**反相编码**（`dB = (14 - code) * 1.5`）：`0x12 = -6.0 dB`（当前内核默认）、`0x0E = 0.0 dB`、`0x0C = +3.0 dB`、`0x08 = +9.0 dB`。待切 Ubuntu 编译部署阶段二内核后，即可在 macOS 下通过 `debug.x1e_audio_woofer_pa_db`（默认 `+3.0 dB`，上限 `+9.0 dB`）与 `debug.x1e_audio_tweeter_pa_db`（默认 `0.0 dB`，上限 `+3.0 dB`）独立释放硬件纯模拟推力。

---

### 2026-12-29 v2.3.0 架构根治更新（彻底解决跨深睡 + 多客户端并发爆音/回音）

1. **故障现象与实机根因**：
   - 经历跨夜深度睡眠唤醒，或同时开启多个占用音频上下文的进程（如 `UURemote` + `Google Chrome` + 微信/系统提示音）时，播放视频出现连续爆音与延迟回音。
   - 根因定位：
     1. macOS `coreaudiod` 为不同 `HALS_IOContext` 在独立实时线程并发调用 `WriteMix`；旧版全局单一无锁 `gDsp` 发生数据竞争，且 `t < gLastOutEndTime` 判定导致每 10 ms 周期强行重置 Biquad/Lookahead 滤波器并触发 5 ms 淡入，产生锯齿爆音；
     2. 旧版先各自过非线性 DSP（高增益 DRC + 限幅）再用 `satAddS16` 累加写入共享环 `gOut`，两路叠加直接削波，且滞后/错位包残留于 65536 帧环中在 1.365 秒后循环重放形成回音；
     3. 跨深睡期间 `mach_absolute_time()` 暂停而 `mach_continuous_time()` 持续走表，常驻客户端未释放导致 `gRawUsers` 未归零，`GetZeroTimeStamp()` 的 `*seed` 未递增，旧上下文沿用睡前时钟错位写入。
2. **根治架构（纯用户态 `X1EAudio.driver` 热部署，零内核改动）**：
   - **Pre-DSP Float32 时间轴混音母线 + `memcpy` 覆写 `gOut`**：所有并发客户端先在 `gOutMixLock` 保护下的 65536 帧 Float32 混音环中线性无损求和，按双保险单调水位（32 ms 零额外延迟汇聚窗 + 80 ms 防内核欠载硬底线 + 120 ms 假死客户端自动剔除）唯一一次经由 4ch DSP 处理后直接 `memcpy` 覆写内核 `gOut`（彻底废弃 `satAddS16`）。
   - **跨深睡唤醒与内核流重启自动重锚**：在 `GetZeroTimeStamp`、`DoIOOperation` 与后台 150 ms 监视线程实时检测 `mach_continuous_time() - mach_absolute_time()` 跃增（>50 ms）及内核 `X1EAudioOutputRunning` 跌落重启，立即在叶锁 `gClockLock` 下原子刷新双设备时钟锚点与 `*seed`、清空混音环并拦截过期错位时间戳包。
   - **降噪麦多客户端并发锁**：为 `kNsDevice` 增加 `gNsIoLock` 并联动 `gWakeEpoch` 重锚。
3. **验证与部署记录**：
   - 离线验证：DSP 7/7 + HAL/RNNoise 10/10（ASan + UBSan + ThreadSanitizer 全绿，0 竞争、0 警告）；
   - 实机验证：`X1EAudio.driver`（`arm64e + arm64`，SHA-256 `bc3c7590caa39baead254e5ea7471669b1f8cae4313b00923b5dd69238a6def3`）部署至 Yoga Slim 7x，4 路并发播放 0 Overload、0 `periodErr`、0 `paFail`。
