# NBeeTV

[繁體中文](README.md) · **简体中文** · [日本語](README.ja.md) · [Español](README.es.md) · [English](README.en.md)

NBeeTV 让业余电台通过音频收发彩色图像，还能把语音和图像一起发送。在短波 SSB 上，可以每 0.67 秒更新一张小图，也可以用 10 秒逐步收齐一张 288×216 的照片。在 VHF／UHF FM 上，可以每约 1 秒传一张 192×144 的图像。摄像头、视频文件和图片序列都能作为图像来源。

[下载桌面版和命令行工具](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [v0.4.0 更新说明](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.4.0)

![NBeeTV 的 macOS 接收界面，显示收到的图片、瀑布图和接收历史](docs/images/app-receiving.zh-Hans.png)

神经网络先把图像转换成一组数值，再通过 OFDM 载波发送。接收端用匹配的模型重建图像，同时显示信噪比与同步状态，便于对照画质和当时的接收条件。

## 下载与安装

正式版包含图像模型和 RADE 语音编解码器。在发布页按操作系统和处理器选择文件。Apple 芯片和 Windows on Arm 选 `arm64`，Intel 或 AMD 电脑选 `x86_64`。

| 平台 | 文件名结尾 | 启动方法 |
| --- | --- | --- |
| macOS 14 及以上 | `-macos-arm64-app.zip` 或 `-macos-x86_64-app.zip` | 解压，将通过 Apple 公证的 `NBTV.app` 拖入“应用程序”。 |
| Windows 10／11 x64、Windows 11 Arm64 | `-windows-x86_64.zip` 或 `-windows-arm64.zip` | 解压后运行 `nbtv-gui.exe`，保留同目录的 `models/`。包含命令行工具和 FFmpeg。 |
| Linux x86_64／arm64 | `-linux-x86_64.tar.gz` 或 `-linux-arm64.tar.gz` | 解压后运行 `./nbtv-gui`，保留同目录的 `models/`。图形界面需要 glibc 2.35 及以上，读写视频需另装 FFmpeg。 |
| macOS 11 及以上，仅命令行 | `-macos-arm64.tar.gz` 或 `-macos-x86_64.tar.gz` | 解压后在终端运行工具。 |

从 v0.3.1 升级需手动下载一次。从 v0.4.0 起，桌面应用会提示新的正式版。得到你的同意后，它会下载并校验 SHA-256，等收发空闲时重新启动。

## 第一次收发

1. **连接电台音频。** 在设置中填写呼号。在“音频”中选择输入设备来接收电台的声音，输出设备用来把声音送往电台。macOS 首次接收须允许麦克风权限。短波使用上边带（USB）或对应的数据模式，滤波器应覆盖 352–2648 Hz，并关闭语音压缩和降噪。调整发射音量，直到电台的 ALC 不再动作。
2. **先收图。** 在主窗口的“收发模式”中选一个短波或 FM 模式。应用会在所选类别内自动识别对方的模式。收到的图片会出现在主画面和“最近收到”中。
3. **设置发射控制。** 使用电台 VOX 时可选“不控制”，也可以使用串口 RTS／DTR、通过 Hamlib 发送 CAT 指令，或连接现有的 `rigctld`。使用 CAT 时按“测试 CAT PTT”，电台会短暂进入发射后释放，便于检查控制连接。
4. **发送图像。** 在右侧选择摄像头、视频文件或图片序列，确认预览后按“开始发射”。图片序列会提前准备下一张，保持切图时的信号连续。“画布”可以给图像加上自动换行的文字，定时发射可以安排播出时间。

要保存接收结果，在“最近收到”中点“选择”，勾选需要的图片后保存为 MP4。视频按接收顺序排列。可以分别为屏幕显示和视频导出设置水印，在左上角标出每张图的信噪比（SNR）和接收模型名称。

## 选择收发模式

“收发模式”决定发射的模式和接收机搜索的范围。**选短波只搜索 9–14，选 FM 只搜索 3–7 和 15。** 同一类别内切换模式会保持接收同步，切换短波与 FM 时才会重新搜索。下表为仅发送图像时的尺寸和时间。

| 信道 | 模式 | 图像 | 每张耗时 | 用途或特点 |
| --- | --- | --- | --- | --- |
| 短波 | 14 | 96×72 | 0.67 秒 | 快速更新摄像头画面或图片序列。 |
| 短波 | 12 | 96×72 | 1.04 秒 | 约每秒一张，比模式 14 保留更多细节。 |
| 短波 | 11、13 | 96×72 | 2.72 秒 | 两者传输时间相同。模式 13 的网络较大，解码需要更多计算。 |
| 短波 | **9** | **288×216** | **10.00 秒** | 固定分四组传输，收到第一组即可预览。 |
| 短波 | **10** | **288×216** | **10.88–29.92 秒** | 每张可选 4–11 组，每组 2.72 秒。后续各组会补充同一张图的细节。 |
| FM | 3 | 96×72 | 0.67 秒 | 快速传小图。 |
| FM | 4 | 192×144 | 1.01 秒 | 约每秒一张大图，对电脑的计算能力要求较高。 |
| FM | 5、6、7 | 192×144 | 分别为 2.29、2.88、4.43 秒 | 三种速度，传输时间较长的模式可保留更多细节。 |
| FM | 15 | 192×144 | 2.72 秒 | 带导频，可参考下文的 IC-705 实际接收记录。 |

收发双方需要匹配的图像模型。模式 9、10 即使缺少部分组，也能利用已收到的组重建图像。收到的组数会影响画质。

## 同时发送语音或视频对白

在两端开启“同时送语音”，并选择相同的语音布局。要发送视频对白，发射来源选“视频文件”，再将“语音来源”从“麦克风”切到“视频音轨”。

| 信道与布局 | 可用的语音来源 | 对图像的影响 |
| --- | --- | --- |
| 短波“叠加 V1” | 麦克风 | 语音和图像以相同的标称功率叠加，图像保持原速。 |
| 短波“叠加 V2” | 麦克风、视频音轨 | 应用固定让语音比图像低 3 dB，图像保持原速，只收图的电台也能接收。 |
| FM“标准”／“窄” | 麦克风、视频音轨 | RADE V2 语音和图像占用不同的频段，每张图的时间分别为表中数值的 1.5 倍和 1.8 倍。 |

8 kHz 和 16 kHz 的视频音轨均已通过收发测试。应用在编码前会自动衰减过大的音量，接收端由 FARGAN 重建 16 kHz 语音，适合发送对白。RADE V2 目前使用实验波形，收发两端请使用兼容版本。短波多径衰落时，混音可能使图像少收几组，语音接收机也可能漏判或重复报告结束标记。[短波叠加测试与功率比较](docs/TECHNICAL.md#hf-voice-overlay)

## 模拟结果

![同一张照片经过模拟短波信道后，三种模式在不同信噪比下的画质](docs/images/reception.png)

左列为原图，右侧各列为 20、10、5、0 dB 下的双径衰落模拟。自上而下是模式 14、12、11。每格取已收到的图像中画质居中的一张。信号变弱时，细节常会逐渐变糊，也可能失去同步而漏图。

**实际电台录音**提供了两组对照资料。模式 12、13、14 有 7 和 14 MHz 短波的 KiwiSDR 录音。模式 15 有 IC-705 在 430.300 MHz FM-D 录下的 35 分 30 秒样本，解出 285 张图像，其中 262 张通过帧头校验。这段录音的总发射张数未知。[技术说明与原片对比](docs/TECHNICAL.md)

## 不接电台，用命令行收一张图

下面使用 macOS／Linux 终端，在解压后的命令行工具目录执行。这些命令会下载项目的 96×72 测试图，以模式 14 发送三次，加入可复现的短波多径衰落，再将解出的 PPM 图像保存到 `received/`。

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.4.0/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

该示例应收到三张图，呼号均为 N0CALL。自己的电台录音也可交给 `nbtv-rx`，支持 12 或 48 kHz WAV。此外，`nbtv-sim` 可批量统计收图率和画质，`nbtv-learned` 可单独测试图像模型，`nbtv-voice` 和 `nbtv-duplex` 可用文件测试语音编解码和混音。命令行上的短波语音功率可通过 `nbtv-duplex mux` 的 `--voice-gain` 选项调整。

如果电台录下的是 8 kHz WAV（例如 IC-705），先用 `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav` 转为 12 kHz，再将 `radio-12k.wav` 交给 `nbtv-rx`。

## 开发与文档

核心使用 C++20，需要 CMake 3.20 及以上。在源码根目录运行以下命令可构建命令行工具并执行测试。

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

自行构建桌面应用时，macOS 启用 `NBTV_BUILD_MACOS_APP`，Windows／Linux 启用 `NBTV_BUILD_DESKTOP_APP`。要包含语音，请在配置 CMake 时加上 `-DNBTV_VOICE=ON`。

- [macOS 操作与构建](apps/macos/README.md) · [Windows／Linux 操作与构建](apps/desktop/README.md)
- [OFDM、信道模拟与实际接收数据](docs/TECHNICAL.md) · [模型、训练与权重](tools/learned/README.md)
- 在 [BX4ACP 收听卡网站](https://nbeetv.yakumo.tw)上传电台录音，即可申请带数字签名的收听卡。[自行搭建收听卡网站](apps/web/README.md)

代码采用 [GNU GPL 第 3 版](LICENSE)。图像模型使用 COCO 照片训练，照片授权由各作者决定。语音模块使用的 rade_c 和 Opus 附有[第三方许可证](voice/LICENSES/README.md)。
