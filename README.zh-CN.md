# NBeeTV

[繁體中文](README.md) · **简体中文** · [日本語](README.ja.md) · [Español](README.es.md) · [English](README.en.md)

NBeeTV 是给业余无线电用的窄带电视（NBTV）软件：通过电台的音频收发彩色图像，还能同时讲话。短波 SSB 上最快每 0.67 秒一张图像，VHF／UHF FM 上约每秒一张 192×144；想要清楚的照片，也能用 10 秒逐步收齐一张 288×216。macOS、Windows、Linux 都有图形界面。

[下载最新版](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [v0.8.0 更新说明](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.8.0)

![NBeeTV 的 macOS 接收界面：收到的图像、信号信息、最近收到与音频瀑布图](docs/images/app-receiving.zh-Hans.png)

## 亮点

- **信号变弱时，图像是变糊，不是消失。** 神经网络把图像直接编码成 OFDM 载波上的数值，不经过量化，也没有“解不出来就整张丢掉”的纠错码。信噪比越低细节越少，但大多还能看出内容。画面静止时，接收端会合并最近几帧，弱信号下更清楚。
- **在真实电台上收过。** 短波 7、14 MHz 经公开的网络 SDR（KiwiSDR）接收的八段录音共 13 分钟，收回 734 张图像；FM 一对电台、接收端带着移动的两小时录音，收到超过 1,200 张。
- **要快、要清楚都有。** 短波最快每 0.67 秒一张 96×72，适合摄像头和视频。模式 8、9、10 把一张 192×144 或 288×216 的照片分组发送：收到第一组就有预览，之后每一组补上细节，漏掉几组也能用已收到的组重建。
- **语音和图像一起送。** 勾选“图像叠加语音”后，FreeDV 的 RADE V2 数字语音和图像分频共用一个语音信道。视频文件的对白也能作为语音来源。纯语音通话可选 RADE V1 或 V2。
- **录下来的信号直接解码（v0.6.0）。** 把电台 SD 卡或网络 SDR 录的音频文件拖进窗口就开始解码，图像模式会自动识别，也不必先转换采样率。
- **上线要用的都在 App 里。** 摄像头、视频文件、图片序列都能作为发射来源；“画布”在图像上印呼号，“定时发射”安排播出时间。PTT 支持电台的 VOX、串口 RTS／DTR、通过 Hamlib 发送的 CAT 指令，或已在运行的 `rigctld`；使用 CAT 指令或 `rigctld` 时，即使 App 意外退出，也有看门进程替你释放 PTT。
- **三个平台、五种语言。** macOS App 经过 Apple 公证；Windows（x64、Arm64）和 Linux（x86_64、arm64）有版面相同的桌面 App，另附命令行工具。界面有繁體中文、简体中文、日本語、Español、English。App 会提示新版本，经你同意才下载并校验 SHA-256。
- **完全开放。** 代码采用 GPL-3.0，图像模型的权重和训练代码都在代码仓库里。

## 下载与安装

到[发布页](https://github.com/pepefrog1234/NBeeTv/releases/latest)按操作系统和处理器选择文件：Apple 芯片和 Windows on Arm 选 `arm64`，Intel 或 AMD 电脑选 `x86_64`。下载包已附带图像模型和 RADE 语音编解码器。

| 平台 | 文件名结尾 | 如何开始使用 |
| --- | --- | --- |
| macOS 14 及以上 | `-macos-arm64-app.zip` 或 `-macos-x86_64-app.zip` | 解压，将通过 Apple 公证的 `NBTV.app` 拖入“应用程序”。 |
| Windows 10／11 x64、Windows 11 Arm64 | `-windows-x86_64.zip` 或 `-windows-arm64.zip` | 先把 ZIP 整个解压，再运行解压出来的 `nbtv-gui.exe`（不要直接在 ZIP 里打开），保留同目录的 `models/`。已附带命令行工具和 FFmpeg。 |
| Linux x86_64／arm64 | `-linux-x86_64.tar.gz` 或 `-linux-arm64.tar.gz` | 解压后运行 `./nbtv-gui`，保留同目录的 `models/`。图形界面需要 glibc 2.35 及以上；用视频文件发射、保存视频、解码 WAV 以外的录音需要另装 FFmpeg。 |
| macOS 11 及以上，仅命令行 | `-macos-arm64.tar.gz` 或 `-macos-x86_64.tar.gz` | 解压后在终端运行。 |

- v0.4.0 以后的 App 会提示新版本，经你同意才下载并校验 SHA-256，等收发空闲时再重新启动。更早的版本请手动下载一次。
- Windows 或 Linux 的 App 如果模式菜单打不开、显示“没有可用的模式”，说明它旁边找不到 `models/`：请把压缩包整个解压，从解压出来的文件夹启动。

## 第一次收发

首次安装后打开 App 时会看到“设置向导”。它会根据电台型号引导你接线、选择收发用的音频设备，并设置电台模式。之后也可以从“设置”打开向导。

1. **连接电台音频。** 在设置中填写呼号；“音频”的输入设备接收电台的声音，输出设备把声音送往电台。macOS 首次接收时须允许使用麦克风。短波 SSB [各频段收发统一使用上边带（USB）](docs/HF-SSB.md)，包括 160、80、40 米。数据模式请选择 USB-D 或 DATA-U。滤波器应覆盖 352–2648 Hz，并关闭语音压缩和降噪；调整发射音量，使电台的 ALC 不动作。在“设置 → 音频”中，可以分别指定电台的输入和输出、用于讲话的麦克风，以及播放接收语音的扬声器。每项选择“系统默认”时才会使用电脑的默认设备。
2. **先接收。** 选好电台音频输入，点击右侧的“图像”。App 会自动识别短波、FM、纯图以及带 RADE V2 语音的信号，收到的图像出现在主画面与“最近收到”中。
3. **设置 PTT。** 使用电台 VOX 时选“不控制（VOX）”；也可以使用串口 RTS／DTR、通过 Hamlib 发送 CAT 指令，或连接已在运行的 `rigctld`。按“测试 CAT PTT”，电台会短暂发射后释放，以确认连接正常。
4. **发送图像。** 在右侧选择摄像头、视频文件或图片序列，确认预览后按“开始发射”。图片序列会提前准备下一张，切图时信号不中断。“画布”可以在图像上加文字（过长会自动换行），“定时发射”可以安排播出时间。

**用 CAT 调整电台。** 在“PTT 控制”中选择 VOX 或 RTS／DTR 时，主窗口会隐藏 CAT 按钮，请在电台上手动调频。选择串口 CAT 或 `rigctld` 时，先关闭定时发射。在接收时打开“CAT”，面板会自动读取一次电台状态。点“读取电台”可手动刷新。读取不会发送 PTT 指令。在频率栏输入 kHz 数值（例如 `7128.005`），按 Enter／Return 或点“设置频率”即可调频。点击电台支持的 USB-D（DATA-U）或 FM-D 就会立即切换模式。普通 USB 和 FM 仅显示当前状态。每次修改后都会回读确认。

**FLEX-6600 搭配 [SmartSDR for Mac](https://documents.roskosch.de/smartsdr-mac/)** 时，启用 Hamlib（rigctld）服务，在 VFO A 选择要控制的 Slice。同一台 Mac 上的 NBeeTV 可使用 `127.0.0.1` 和服务显示的端口（例如 `4532`）。“Programs may”选“Read and tune”即可调频，如需通过同一连接控制 PTT，请选“Read, tune and transmit”。打开 CAT 后请核对面板显示的 Slice。如果在 SmartSDR 中切换了 Slice，请点“读取电台”刷新。

发射前或发射中可选择通联标记。代码为 **1 = CQ、2 = QSY、3 = 73**，0 表示无标记。QSY 以 kHz 输入目的频率，例如 `7128.005`。短波 SSB 的公告和 QSY 均以电台在 USB 模式下显示的频率为准，无需加减音频偏移。从下一张开始编码的图像起，每张图与每个 HQ 组都会重发所选标记。再次点击当前标记即可取消，也可直接改选其他标记。停止发射时会清除标记。接收端将标记显示在呼号旁。

收到的图像可以保存为 PNG，也可以在“最近收到”中点“选择”、勾选几张，按接收顺序保存为 MP4。主画面和视频的左上角是否标出每张图的信噪比与接收模型名称，可以分别设置。启用视频标签时，还会显示每张图的本地接收日期（年-月-日）。

要清空“最近收到”，点“清除…”再点“清除全部”。已保存的文件和等待确认时新收到的图片都会保留。

## 收发模式

选择“图像”后，“发射模式”决定下次发射使用的模式。接收器持续识别短波模式 8–14 和 FM 模式 3–7、15。下表为仅发送图像时的尺寸和时间。

| 信道 | 模式 | 图像 | 每张 | 用途或区别 |
| --- | --- | --- | --- | --- |
| 短波 | 14 | 96×72 | 0.67 秒 | 最快，适合摄像头或图片序列。 |
| 短波 | 12 | 96×72 | 1.04 秒 | 约每秒一张，细节比模式 14 多。 |
| 短波 | 11、13 | 96×72 | 2.72 秒 | 两者时间相同；模式 13 的网络较大，解码计算量较高。 |
| 短波 | **8** | **192×144** | **5.44 秒** | 分两组发送（每组 2.72 秒），收到第一组即可预览。 |
| 短波 | **9** | **288×216** | **10.00 秒** | 分四组发送，收到第一组即可预览。 |
| 短波 | **10** | **288×216** | **10.88–29.92 秒** | 每张可选 4–11 组（每组 2.72 秒），后续各组补充同一张图的细节。 |
| FM | 3 | 96×72 | 0.67 秒 | 快速传小图。 |
| FM | 4 | 192×144 | 1.01 秒 | 约每秒一张大图，对电脑的计算能力要求较高。 |
| FM | 5、6、7 | 192×144 | 2.29、2.88、4.43 秒 | 三种速度，越慢细节越多。 |
| FM | 15 | 192×144 | 2.72 秒 | 带导频的版本，有 IC-705 的实际接收记录（见下文）。 |

收发双方需要相同的图像模型（下载包都已附带）。模式 8、9、10 漏掉几组时，仍会用已收到的组重建，收到的组越多图像越清楚。

## 语音和图像一起送

在发射端点击“图像”，勾选“图像叠加语音”并选择版面。只发图像时取消勾选即可。发射来源是视频文件时，“语音来源”可以从“麦克风”切换为“视频音轨”，把视频的对白一起发出。发射来源换成摄像头或图片序列时，会自动换回“麦克风”。

| 信道 | 版面 | 频率如何分配 | 每张图像的时间 |
| --- | --- | --- | --- |
| 短波模式 8–14 | “短波分频 V2” | 语音 360–1220 Hz，图像 1335–2611 Hz | 模式 11–14 依次为 4.896、1.872、4.896、1.200 秒；模式 8、9、10 可选单组（4.896、4.608、4.896 秒）或原来的多组 |
| FM | “标准”或“窄” | 语音与图像各占一段频带 | 上表时间的 1.5 倍（标准）或 1.8 倍（窄） |

- 以上分频版面的语音使用 FreeDV 的 RADE V2，接收端重建 16 kHz 的语音，适合对白。RADE V2 的波形仍是实验版本，两端请使用兼容的版本。
- macOS、Windows 和 Linux 都可以把收到的图像导出为 MP4。所选收图时段内有解码出的语音时，视频会附带 AAC 音轨。
- v0.6.0 移除了实测效果不佳的短波“叠加 V1”“叠加 V2”，原来的设置会自动改为“短波分频 V2”。对方若仍用旧版的叠加发射，能收到图像，收不到语音。

### 发射中暂停图像，继续讲话

手动发射时，选用“短波分频 V2”和“麦克风”即可点击“暂停图像”。App 会发完当前这张图再暂停。HQ 模式 8–10 只等当前这一组发完（最多约 4.9 秒），跳过剩余的组会损失一些图像细节。点击“恢复图像”从下一张继续，点击“停止发射”结束发射。FM、视频音轨和定时发射不提供此功能。

暂停期间麦克风仍在发送，App 会保持 PTT。使用 VOX 时，能否持续发射取决于电台设置。语音仍在原来的分频频段，**接收端请保持在“图像”模式**，切换到“纯语音 V2”会收不到这段语音。

## 纯语音通话

发射按钮上方有“图像”和“纯语音”两个按钮。切换时不会触发 PTT，发射期间无法切换。

1. 点击“纯语音”旁的 ▾ 选择 V1 或 V2，两端要用相同版本。默认为 V2，重新打开 App 会记住上次的选择。在“图像”下选版本只会设置按钮，仍可收图。
2. 点击“纯语音 V1”或“纯语音 V2”切换。视频会暂停，实时接收和解码录音都只解码语音，“最近收到”里的图像会保留。解码录音时请选择录制时的版本。
3. 点击“开始发射”用麦克风讲话，说完点击“停止发射”。定时发射仍只发送视频画面，不会开启麦克风。
4. 点击“图像”恢复收图。发射来源、HQ 每张组数、语音叠加设置和语音来源都会保留，视频会停在原来的位置。

## FreeDV Reporter

**公开上报默认关闭。** 启用后，使用语音时会在 [qso.freedv.org](https://qso.freedv.org/) 公开你的呼号、网格位置、频率、收发状态、接收报告和你选择发布的消息。App 还会发送操作系统名称和 NBeeTV 版本。

1. 在“设置 → 电台”中填写有效的业余电台呼号，勾选“启用 FreeDV Reporter”，输入 4 位或 6 位 Maidenhead 网格定位码。
2. App 会自动填入 CAT 读回的频率，无需打开 CAT 面板，也不会自动调频。使用 VOX、RTS／DTR 或 CAT 无法读取频率时，App 会使用手动保存的 **kHz** 值（例如 `7140`）。
3. 选择“纯语音 V1／V2”或开启“图像叠加语音”，App 会将 **TX Mode** 上报为 **NBeeTV**。暂停图像时，语音仍在发射，网站也会继续显示发射状态。
4. 如需在网站的 **Message** 栏显示自定义消息，请在主界面频谱上方的“FreeDV 公开消息”中输入文字，按 Enter 或点击“更新”才会生效。点击“清除”或清空文字后按 Enter 即可移除消息。

NBeeTV 将消息限制为单行，最多 80 个 Unicode 码位。离线时也可以提前设置。开启语音并连接后，App 会发送最后确认的消息，断线重连时也会重新发送。消息仅保留到退出程序，不会写入设置。

通过 rigctld 连接时，如果已启用语音或打开了设置窗口，App 会在待机时约每 2 秒读取一次频率。通过 Hamlib 直连串口时，App 会在启用上报、切换电台或开启语音时读取一次。

接收图像和语音时，只有在图像头中的呼号通过验证且语音同步时，才会上报对方呼号和语音信噪比。纯语音同步时会上报信噪比，对方呼号留空。解码录音文件时不上报。

### NBeeTV Spots

点击主窗口顶部的 **Spots** 即可查看 **TX Mode** 为 **NBeeTV** 的在线电台，包括呼号、网格、频率（kHz）、收发状态（TX／RX）和公开消息。状态窗口仅在打开时匿名读取 qso.freedv.org 的实时数据，无需启用公开上报。

如果设备支持 CAT 调频，**双击电台所在行**即可切换到对方的频率。NBeeTV 只会请求电台调频，不会切换模式或按下 PTT。发射时无法调频。使用 VOX 或只能手动调频的设备时，列表仅供查看。

## 与 Horizon FREEDV 通联

**两端收发都用上边带（USB），并将电台调到相同的显示频率。** 所有 SSB 频段都适用，包括 160、80、40 米。数据模式请选择 **USB-D** 或 **DATA-U**。

Horizon 通过 CAT 控制频率和模式时，可能会在这三个频段自动切换到 DATA-L。可在 **Rig Control → Frequency/Mode Control** 中选择 **Enable frequency changes only**，让 Horizon 只控制频率（见 [Horizon 用户手册第 8 页](https://github.com/hb9tih/Horizon-FREEDV/releases/download/v3.0/Horizon-FREEDV-3.0-User-Manual-EN.pdf#page=8)）。手动将电台设为 USB，切换频段后再确认一次边带。

先停止 NBeeTV 发射。Horizon 端先停止调制解调器，按下表在 **MODEM** 菜单中选择模式后再启动。

| 通联方式 | NBeeTV | Horizon FREEDV |
| --- | --- | --- |
| 纯语音 | 收发都点击“纯语音 V2” | **RADEV2** |
| 语音和图像 | 收发都点击“图像”。发射时选模式 8–14，勾选“图像叠加语音”并选择“短波分频 V2”。接收时会自动识别图像模式和组数 | **Voice + image (NBeeTV)** |

Horizon 3.0 可接收模式 8–14，包括模式 10。发射图像时，**Fast** 对应模式 12，**High quality** 对应模式 8 单组，**Max detail** 对应模式 9 四组。

NBeeTV 与 [Horizon FREEDV 3.0](https://github.com/hb9tih/Horizon-FREEDV/releases/tag/v3.0) 的编解码组件已通过上述两种配置的双向离线测试，尚未验证两套软件之间的实际空中通联。

## 解码录音文件

要录下电台信号，在频谱的“信号录音”中选择“录制接收信号 WAV…”或“录制发射信号 WAV…”，然后选择保存位置。两者都会保存为 48 kHz、16 位的单声道 PCM WAV，可以拖回主窗口重新解码。要录下整次发射，请先选好保存位置再开始发射。停发后会自动完成 WAV 文件。

录下来的信号可以直接在 App 里解码：把电台 SD 卡或网络 SDR 录的音频文件拖进主窗口，或点频谱那一栏的“解码录音文件…”。可以一次选择多个文件；macOS 可以直接选择整个文件夹，Windows、Linux 版请把文件夹拖进窗口。

- 选择“图像”会搜索全部短波与 FM 模式。8 kHz、12 kHz 等采样率都不必先转换，解码速度比录音本身快得多。
- 解出的图像按录音的时间放进“最近收到”：文件名记有开始时刻就按文件名（例如 IC-705 的 `20261127_113349.wav`、KiwiSDR 的 `…_2026-11-25T12_48_26Z_…`），否则从文件的修改时间往前推算。
- 分频信号中的 RADE V2 语音会自动解码。完成后点“保存语音…”，可将解码出的语音另存为 WAV。
- 格式：macOS 能读取系统支持的音频文件（WAV、AIFF、M4A、MP3、FLAC…）。Windows、Linux 版自己读取 WAV，其他格式交给 FFmpeg；Windows 下载包附带的 FFmpeg 读不了 FLAC、MP3、AIFF，请先转换为 WAV。

## 接收效果

![同一张照片经过模拟短波信道后，三种模式在不同信噪比下的画质](docs/images/reception.png)

左列为原图，右边四列是 20、10、5、0 dB 下的双径衰落模拟，自上而下是模式 14、12、11，每格取已收到的图像中画质居中的一张。信号变弱时细节逐渐变糊；更弱时才会失去同步而漏图。

经过空中的实际接收记录（方法与细节见[技术说明](docs/TECHNICAL.md)）：

| 信道 | 录音 | 结果 |
| --- | --- | --- |
| 短波 7、14 MHz（SSB） | 2026-11-22 至 27，三个公开的 KiwiSDR 接收，八段共 13 分钟，模式 12、13、14 | 收回 734 张；信噪比中位数 −3.3 dB 的一段也收到 31 张 |
| FM（一对电台，接收端带着移动） | 2026-11-27，四趟共两小时，模式 5、6 | 收到超过 1,200 张 |
| FM 430.300 MHz（IC-705 录音） | 2026-11-28 至 29，35 分 30 秒，模式 15 | 解出 285 张，262 张帧头通过校验；信号强时与原片对比，PSNR 中位数 34.3 dB |

## 不接电台，先用命令行试

在解压后的命令行工具目录中运行（以下为 macOS／Linux 终端）。这几行会下载项目的 96×72 测试图，用模式 14 发送三张，加上可复现的短波多径衰落，再把解出的 PPM 图像保存到 `received/`。

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.8.0/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

应该收到三张图，呼号均为 N0CALL。`nbtv-rx` 也能解码自己的电台录音（12 或 48 kHz 的 WAV；8 kHz 的请先用 `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav` 转换）。其他工具：`nbtv-sim` 批量统计收图率与画质，`nbtv-learned` 单独测试图像模型，`nbtv-voice` 和 `nbtv-duplex` 用文件测试语音和“语音＋图像”。

## 开发与文档

核心用 C++20 编写，需要 CMake 3.20 及以上。在源码根目录运行以下命令，即可构建命令行工具并运行测试：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

要自行构建图形界面：macOS 加 `-DNBTV_BUILD_MACOS_APP=ON`（需使用 Ninja，见下方 macOS App 的说明），Windows／Linux 加 `-DNBTV_BUILD_DESKTOP_APP=ON`；要包含语音再加 `-DNBTV_VOICE=ON`。

含语音的 Windows／Linux 版会自动下载并静态链接 libcurl 8.24.0。Linux 构建时需要 OpenSSL 静态库，连接时需要系统的 CA 证书（Debian／Ubuntu 安装 `libssl-dev` 和 `ca-certificates`）。macOS 版使用系统的 Foundation。

- [macOS App 的操作与构建](apps/macos/README.md) · [Windows／Linux App 的操作与构建](apps/desktop/README.md)
- [技术说明：OFDM、信道模拟与实际接收数据](docs/TECHNICAL.md) · [图像模型、训练与权重](tools/learned/README.md)
- [BX4ACP 收听卡](https://nbeetv.yakumo.tw)：上传电台录音，申请带数字签名的收听卡（[自行搭建收听卡网站](apps/web/README.md)）。

## 许可

NBeeTV 的代码采用 [GNU GPL 第 3 版](LICENSE)。图像模型使用 COCO 的照片训练，照片的授权由各作者决定。

下载包里还包含以下第三方程序，许可证文本都随下载包附上：macOS App 在 `NBTV.app/Contents/Resources`，Windows、Linux 与命令行工具在 `THIRD-PARTY-LICENSES.txt`，FFmpeg 在 `FFMPEG-LICENSE.txt`。

| 程序 | 用在哪里 | 许可证 |
| --- | --- | --- |
| [rade_c](https://github.com/freedv/rade_c)：FreeDV 的 RADE 语音编解码器的 C 实现与权重，© Peter B Marks、David Rowe | 语音（所有下载包） | BSD 两条款 |
| [Opus](https://github.com/xiph/opus)：语音的特征（LPCNet）与合成（FARGAN），© Xiph.Org 等 | 语音（所有下载包） | BSD 三条款 |
| [Dear ImGui](https://github.com/ocornut/imgui)（© Omar Cornut）、[SDL 3](https://libsdl.org)（© Sam Lantinga）、[stb](https://github.com/nothings/stb)（© Sean Barrett） | Windows／Linux App | 依次为 MIT、zlib、公有领域或 MIT |
| [FFmpeg](https://ffmpeg.org)，含 x264、dav1d、zlib | Windows 下载包附带的 `ffmpeg.exe`：独立的程序，没有链接进 NBeeTV | GPL 第 2 版或更高版本；完整源码是每个版本[发布页](https://github.com/pepefrog1234/NBeeTv/releases)上的 `windows-ffmpeg-source.tar` |

rade_c 与 Opus 使用的是哪个提交、构建时修改了哪两处，见 [voice/LICENSES](voice/LICENSES/README.md)。
