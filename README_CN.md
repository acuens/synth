# Acuens / synth

[English](README.md)

纯 C99 从零自研的程序化配乐、交互音效与广播级母带引擎：零 FFTW、零 PortAudio、零 libsndfile、零响度库、零 FFmpeg、零 C++。
它是 Acuens 全家的音频底座，与负责画面的 [Acuens UI](https://github.com/acuens/ui) 组成音视频双核。

三个程序共用一颗引擎：

- **`acuens-synth`**，无头音频工厂（约 170 KB）：约 0.3 秒渲染一首 23.2 秒、九轨原创之一的录音棚级母带，纯代码生成，可直接喂给视频编码器。
- **`acuens-synth-studio`**，原生 60 FPS 桌面调音台（约 375 KB），由 `deps.lock` 锁定的 [Acuens UI 1.0.0](https://github.com/acuens/ui) 绘制：试听、对比、静音、独奏、测量、导出。
- **`as_sfx`**（`include/acuens_sfx.h` + `src/as_sfx.c`，代码不到 8 KB），Acuens 全家的交互音效，可被任何程序直接嵌入：零 malloc、零 FFT、零 libm。

## 引擎

- **6 大 DSP 原语**（[架构](docs/ARCHITECTURE.md)）：Radix-2 FFT 与重叠相加分段卷积、零相位 Butterworth 频响整形、6 频段分析；物理与模拟声源（底鼓、三模态军鼓 + 响弦 + 19 条房间反射 + 门限房间云、踩镲、桶鼓、扫频；脉冲音序器、贝斯、玻璃铺底、水晶钟铃、分声部弦乐、6 套重编主奏）；交互音效；总谱与卡点网格；三空间 FFT 卷积混响（1.67 秒主厅、3.44 秒高潮尾音厅、0.78 秒鼓房，外加 0.65 秒的 foley 空气），每个通道的脉冲精确单位 L2 能量；母带。
- **会自我测量的广播级母带**：24 Hz–17.8 kHz 零相位频带修形、中侧声场自动化、tanh 柔饱和、立体声联动 1 ms 前瞻限制器，然后由本项目自研的 ITU-R BS.1770-4 响度（K 加权、400 ms 块、-70 LKFS 与 -10 LU 双重门限）和 4 倍过采样真峰值决定最终增益：`gain_db = min(target_lufs - I, max_tp - TP)`，默认 -12.8 LUFS、-1.36 dBTP。九轨实测与 ffmpeg `ebur128` 的读数差在百分之一 LU 以内。
- **零延迟卡点**：每个事件都落在 `round(t * 48000)` 这个样本上，整形滤波均为零相位。`--verify-sync` 对照干声节奏测量 81 个四分之一秒节拍点与 otp 音效包的 8 个按键：延迟 0 样本。
- **处处同一份字节**：渲染路径不调用任何 libm 超越函数，sin、cos、exp、log、tanh 都是按固定顺序求值的多项式；随机数是 SplitMix64 + xoshiro256**。以 `-ffp-contract=off` 编译后，同一总谱在每次运行、任意线程数、GCC 或 Clang 下都得到相同的 SHA-256。
- **纯文本总谱**：`.asynth` 是人和 AI 智能体都能写的几十行纯文本：速度、调性、音色、每小节的和声、小节内的应答、点缀、急停尾音、混音参数，以及精确到毫秒的 UI 音效卡点（[格式手册](docs/SCORE_FORMAT.md)）。每一行都被校验：畸形输入、越界音高、超过 300 秒的时长一律带行号拒绝。

## 构建

Linux、macOS（12+）、Windows（MSYS2 或 Git Bash 下的 MinGW-w64 gcc / clang）；Bash 3.2 至 5。

```sh
./build.sh build      # build/acuens-synth 与 build/acuens-synth-studio（另有 build/as_sfx.o）
./build.sh test       # 单元测试、CLI 端到端、调音台自检与快照
./build.sh bench      # 渲染速度
./build.sh audit      # 体积、动态库、加固、源码、workflow、隐私
```

调音台只有一个依赖：[Acuens UI](https://github.com/acuens/ui) 1.0.0，在 `deps.lock` 中锁定到不可变的 commit、其归档以及用到的每个文件的 SHA-256。首次构建会把它下载到 `build/_deps/acuens-ui-1.0.0`（用 curl，没有 curl 时用 Python），全部校验通过才保留；之后的构建对缓存文件重新校验，不再下载。离线或使用自己的源码：`ACUENS_UI_DIR=/path/to/ui ./build.sh build`（`./build.sh audit` 仍要求它与 `deps.lock` 一致）。不跟随任何分支：只有 `./build.sh update-deps v1.2.3` 会移动锁定版本。CLI 与引擎没有任何依赖。

CLI 只链 C 库与 libm。调音台再加系统窗口库（Windows：user32、gdi32、imm32、shell32、dwmapi、winmm；macOS：Cocoa 与 AudioToolbox）；在 Linux 上它依然只硬链 `libc.so.6` 与 `libm.so.6`：X11 直接走套接字协议，ALSA 在运行时 `dlopen("libasound.so.2")` 软加载，没有时静默运行，其他功能照常。

## 使用

```sh
acuens-synth list
acuens-synth render A1 -o obsidian_core.wav
acuens-synth render B4 -o flash_otp.wav --ui otp --verify-sync
acuens-synth render presets/custom_demo.asynth -o aurora.wav
acuens-synth render A3 -o - --format raw-f32 | ffmpeg -f f32le -ar 48000 -ac 2 -i - mercury.flac
acuens-synth render-pack out/ --ui beam
acuens-synth analyze any.wav            # 或 "-"：从标准输入读 WAV
acuens-synth score B1 > my_score.asynth
acuens-synth bench
acuens-synth-studio                       # Space、Home、←/→、S、T、1–5、Ctrl+O、Ctrl+E
acuens-synth-studio --snapshot shots/     # 无窗口输出三张 PNG
```

| 编号 | 曲目 | 主奏音色 | 调性 |
| --- | --- | --- | --- |
| A1 | Obsidian Core | 脉冲音序器 | A 小调（Dorian） |
| A2 | Obsidian Midnight | 毛毡电钢琴 | A 小调（Dorian） |
| A3 | Obsidian Mercury | FM 玻璃钟铃 | A 小调（Dorian） |
| A4 | Obsidian Eclipse | 低八度铜管 | A 小调（Dorian） |
| B1 | Glassline Pure | 脉冲音序器 | C 小调 |
| B2 | Glassline Punchy | 脉冲音序器 + 更重的鼓组 | C 小调 |
| B3 | Glassline Impact | 双失真锯齿 | C 小调 |
| B4 | Glassline Flash | 短拨弦 | C 小调 |
| B5 | Glassline Horizon | 八度叠奏合成器 | C 小调 |

## 嵌入交互音效

```c
#include "acuens_sfx.h"
/* lr：交错立体声 float，frames 帧；音效原地叠加 */
as_sfx_bell_chime(lr, frames, 48000, 0.520, 698.46, 1046.50, 0.27);
as_sfx_crown(lr, frames, 48000, 0.0, 14, 0.52, 1.0);
as_sfx_mix_cue_pack(lr, frames, 48000, AS_SFX_PACK_OTP, 9 /* A */, 1.0, AS_SFX_AIR);
```

## 许可证

MIT。九首总谱均为本项目的原创作品。[Acuens UI](https://github.com/acuens/ui) 同为 MIT。
