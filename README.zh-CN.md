# NBeeTV

**只需 3 kHz 的短波带宽，让世界听见你，也看见你。**

[繁體中文](README.md) · **简体中文** · [日本語](README.ja.md) · [Español](README.es.md) · [English](README.en.md)

NBeeTV 是给业余无线电用的窄带电视（NBTV）软件：通过电台音频收发彩色图像，还能同时讲话。短波 SSB 最快每 0.67 秒一张 96×72，VHF／UHF FM 约每秒一张 192×144；需要高分辨率照片时，也能用 10 秒逐步收齐一张 288×216。macOS、Windows、Linux 均提供版面一致的图形界面与命令行工具。

[下载最新版](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [v0.8.7 更新说明](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.8.7)

![NBeeTV 接收界面：收到的图像、通联标记、信号信息、最近收到与音频瀑布图](docs/images/app-receiving.zh-Hans.png)

## 亮点

- **信号变弱时，图像是变糊，不是消失。** 神经网络将图像直接编码为 OFDM 载波上的数值，不经过量化，也没有“解不出来就整张丢掉”的纠错码。信噪比越低细节越少，但大多仍能看出内容；画面静止时，接收端会合并最近几帧，让弱信号更清晰。
- **经过真实电台实测。** 短波 7、14 MHz 经公开网络 SDR（KiwiSDR）接收的八段录音共 13 分钟，收回 734 张图像；FM 双机移动收讯两小时收到超过 1,200 张。
- **要快、要清楚都有。** 短波最快 0.67 秒一张 96×72，适合摄像头和视频。模式 8、9、10 将 192×144 或 288×216 照片分组发送：收到第一组就有预览，后续各组持续补充细节，漏组仍可重建。
- **新版 GPL-3.0 图像模型与平滑过渡。** 下载包同时附带新版无版权图像模型与旧版兼容模型；接收端会自动识别并解码新旧两代信号，发射端可在“设置 → 图像模型”随时切换。
- **语音和图像一起送，也可纯语音通话。** 勾选“图像叠加语音”后，FreeDV RADE V2 或 NORA V2 数字语音与图像分频共用单一语音信道，可暂停发图继续讲话。纯语音支持 RADE V1、RADE V2，开发中版本还提供 NORA V1、NORA V2 和 Mondrian。
- **录音直接解码，信号直接录制。** 可将接收或发射信号录成 48 kHz WAV，也能把电台 SD 卡或网络 SDR 的录音拖进窗口直接解码，自动识别图像模式、语音与采样率。
- **完整的上线操作体验。** 内置设置向导、CAT 调频与 LSB／LSB-D 防呆提醒、自定义发射快捷键、画布印字、通联标记（CQ／QSY／73）、定时发射、FreeDV Reporter 上报与 NBeeTV Spots（双击调频、右键打开 QRZ.com），并附带 CAT／`rigctld` PTT 看门保护。
- **三个平台、五种语言、完全开放。** macOS App 经 Apple 公证，Windows（x64、Arm64）与 Linux（x86_64、arm64）提供同版面桌面 App 与命令行工具；支持五语界面与 SHA-256 校验更新，代码与新版图像模型均采用 GPL-3.0。

## 下载与安装

到[发布页](https://github.com/pepefrog1234/NBeeTv/releases/latest)按操作系统和处理器选择文件：Apple 芯片与 Windows on Arm 选 `arm64`，Intel 或 AMD 电脑选 `x86_64`。所有下载包均已内置完整图像模型与 RADE 语音编解码器。

| 平台 | 文件名结尾 | 如何开始使用 |
| --- | --- | --- |
| macOS 14 及以上 | `-macos-arm64-app.zip` 或 `-macos-x86_64-app.zip` | 解压，将通过 Apple 公证的 `NBTV.app` 拖入“应用程序”。 |
| Windows 10／11 x64、Windows 11 Arm64 | `-windows-x86_64.zip` 或 `-windows-arm64.zip` | 先将 ZIP 整个解压，再打开解压出来的 `nbtv-gui.exe`（不要直接在 ZIP 里打开），同目录的 `models/` 必须保留。已附带命令行工具和 FFmpeg。 |
| Linux x86_64／arm64 | `-linux-x86_64.tar.gz` 或 `-linux-arm64.tar.gz` | 解压后运行 `./nbtv-gui`，同目录的 `models/` 必须保留。图形界面需要 glibc 2.35 及以上；用视频文件发射、保存视频、解码 WAV 以外的录音请另装 FFmpeg。 |
| macOS 11 及以上（仅命令行） | `-macos-arm64.tar.gz` 或 `-macos-x86_64.tar.gz` | 解压后在终端运行。 |

- App 会检查新版本，经你同意才下载并校验 SHA-256，等收发空闲时再重新启动。
- 若 Windows 或 Linux 版模式菜单无法打开并显示“没有可用的模式”，说明可执行文件旁边找不到 `models/`：请将压缩包完整解压后再启动。

## 快速上手

首次安装打开 App 时会显示“设置向导”，按电台型号引导你接线（支持 USB／串口以及 Icom 原生 LAN、`rigctld` 等网络电台）、选择音频设备并确认电台模式；日后也可随时从“设置”重新打开。

1. **连接电台音频。** 在“设置 → 电台”填写呼号，在“设置 → 音频”分别指定四项设备：电台输入、电台输出、讲话用的麦克风与播放接收语音的扬声器（选“系统默认”才会跟随电脑默认）。macOS 首次接收时须允许麦克风权限。短波 SSB [各频段收发统一使用上边带（USB）](docs/HF-SSB.md)，包括 160、80、40 米；数据模式请选 **USB-D** 或 **DATA-U**。滤波器需覆盖 352–2648 Hz，关闭语音压缩和降噪，并将发射音量调至电台 ALC 不动作。
2. **先试试接收。** 选好电台音频输入，右侧“接收模式”保留默认的“自动”。对方发送纯图、图像加语音或支持的纯语音信号 时，App 会自动识别，收到的图像会显示在主界面和“最近收到”中。
3. **设置 PTT。** 使用电台 VOX 请选“不控制（VOX）”；也支持串口 RTS／DTR、经 Hamlib 发送 CAT 指令，或连接已在运行的 `rigctld`。按“测试 CAT PTT”会短暂发射半秒后释放以确认连接；使用 CAT 或 `rigctld` 时，即使 App 意外退出也有看门进程替你释放 PTT。
4. **发送图像。** 在右侧 TX 选“图像”，再选摄像头、视频文件或图片序列，确认预览后点击“开始发射”（或按发射快捷键）。图片序列会提前准备下一张，切图时信号不中断。“画布”可在图像上加字（过长会自动换行），“定时发射”可安排播出时刻。

### 快捷键、通联标记与导出

- **自定义发射快捷键。** 默认使用 **`⌘⇧T`**（macOS）或 **`Ctrl+Shift+T`**（Windows／Linux）开始或停止发射。在“设置 → 快捷键”点击录制按钮即可改为其他组合键或功能键（`F1–F12`），并提供“清除”与“恢复默认”；系统会自动拦截裸按打字键与关键系统快捷键，在输入文字或对话框打开时不会误触。
- **通联标记（CQ／QSY／73）。** 发射前或发射中均可选择标记（代码 **1 = CQ、2 = QSY、3 = 73**，0 表示无标记）。QSY 填入目的频率（kHz，精确到 0.001 kHz，如 `7128.005`）；短波 SSB 统一填写电台在 USB 模式下显示的频率，无需加减音频偏移。从下一张开始编码的图像起，每张图与每个 HQ 组都会附上所选标记，再次点击即可取消，停发时自动清除。
- **保存图像、导出视频与清理。** 主画面可另存 PNG；在“最近收到”点击“选择”勾选多张，即可按接收顺序导出为 MP4（包含同步期间的 AAC 语音）。主画面与导出视频左上角是否标出每张图的信噪比与接收模型名称可分别设置，启用视频标签时还会一并印出本地接收日期（年-月-日）与语音 SNR。要清空列表请点“清除… → 清除全部”（已保存的文件与确认期间新收到的图像都会保留）。

### CAT 电台控制与 LSB 提醒

- **CAT 调频与模式切换。** 选用串口 CAT 或 `rigctld`（并关闭定时发射）后，主窗口顶栏会显示 **CAT** 按钮；使用 VOX 或 RTS／DTR 时按钮会隐藏。接收中打开“CAT”会自动读取一次电台状态（不发送 PTT 指令），点“读取电台”可手动刷新。输入 kHz 频率（如 `7128.005`）按 Enter／Return 或“设置频率”即可调频；支持的电台点击 **USB-D（DATA-U）** 或 **FM-D** 会立即切换并回读确认（普通 USB 与 FM 仅作显示）。
- **LSB／LSB-D 防呆提醒。** 启用 CAT 期间，App 会在后台监测电台模式；若检测到电台处于 **LSB** 或 **LSB-D**，主窗口下方会显示提醒栏，提示短波 NBeeTV 请切回 USB／USB-D。
- **FLEX-6600 搭配 [SmartSDR for Mac](https://documents.roskosch.de/smartsdr-mac/)。** 启用 Hamlib（rigctld）服务并在 VFO A 选择目标 Slice，在同一台 Mac 上使用 `127.0.0.1` 与服务显示的端口（如 `4532`）。“Programs may”仅调频选“Read and tune”，同时控制 PTT 选“Read, tune and transmit”。若在 SmartSDR 中切换了 Slice，请点“读取电台”刷新。
- **外部 `rigctld` PTT 连接保护。** 从按下到松开 PTT 会维持同一条连接；若旧版服务在回复后断开连接，停发时会另建连接释放 PTT，且断线时绝不自动重新按下 PTT。

**想让自己的 AI 带你设置？** 在“设置 → [AI 连接助手](docs/ai-setup.md)”中选择 Muse 收图通知、Claude 查图或其他只读 MCP 连接。不确定时选“我还不知道怎么选”。预览后点“复制提示词”，粘贴到自己的 AI 对话中。复制不会启用服务或发送数据。

在“设置 → AI 代理（MCP）→ Claude 收图范围”中可将 Claude 的查询范围从默认的 10 分钟延长至最多 24 小时。请保持 NBeeTV 和连接器开启，最多可查看最近 1,024 张。

## 图像模式与新旧模型过渡期

TX 选“图像”时，“发射模式”决定发出的图像格式。接收模式选“自动”或“图像”都会搜索短波和 FM 的各种图像模式。下表列出仅发图像时的分辨率和单张时间。

| 信道 | 模式 | 图像 | 每张 | 用途或区别 |
| --- | --- | --- | --- | --- |
| 短波 | 14 | 96×72 | 0.67 秒 | 最快，适合摄像头或图片序列。 |
| 短波 | 12 | 96×72 | 1.04 秒 | 约每秒一张，细节比模式 14 多。 |
| 短波 | 11、13 | 96×72 | 2.72 秒 | 两者时间相同；模式 13 网络较大，解码计算量较高。 |
| 短波 | **8** | **192×144** | **5.44 秒** | 分两组发送（每组 2.72 秒），收到第一组即显示预览。 |
| 短波 | **9** | **288×216** | **10.00 秒** | 分四组发送，收到第一组即显示预览。 |
| 短波 | **10** | **288×216** | **10.88–29.92 秒** | 每张可选 4–11 组（每组 2.72 秒），后续各组补充细节。 |
| FM | 3 | 96×72 | 0.67 秒 | 快速发送小图。 |
| FM | 4 | 192×144 | 1.01 秒 | 约每秒一张大图，计算量较高。 |
| FM | 5、6、7 | 192×144 | 2.29、2.88、4.43 秒 | 三种速度，越慢细节越多。 |
| FM | 15 | 192×144 | 2.72 秒 | 带导频版本，有 IC-705 实收记录（见下文）。 |

模式 8、9、10 即使漏掉几组，接收端仍会用已收到的组重建图像；收到的组越多，图像越清晰。

### 新旧模型过渡期

NBeeTV 目前处于旧版模型过渡至新版无版权（GPL-3.0）模型的阶段：

- **接收端全自动兼容。** 下载包同时附带全部两代权重（19 份旧版与 19 份新版 `261226-*`）。接收端会自动识别并解码新旧两代信号（包含极弱信号与单组 HQ 首帧回溯），并在画面标出实际解码的模型名称。
- **发射端可自由切换。** 过渡期间默认沿用旧版模型发射以维持与旧版软件的兼容性，首次使用时主窗口上方会显示一次提醒横幅（不阻断操作）。你随时可点击横幅上的“改用新版模型”，或到“设置 → 图像模型”切换为 **新版模型**（对方需使用 **v0.8.5** 及以上版本才能解码新版发射）。旧版模型未来将会移除。

## 语音与纯语音通话

### 语音和图像一起送

在右侧 TX 选“图像”，勾选“图像叠加语音”，再从下拉菜单选择 **RADE V2**（默认）或 **NORA V2**。FM 可同时选“标准”或“窄”。仅发图像时取消勾选即可。

| 信道 | 版面 | 频率分配 | 每张图像的时间 |
| --- | --- | --- | --- |
| 短波模式 8–14 | 短波分频 | RADE V2 约 360–1220 Hz 或 NORA V2 约 390–1190 Hz，图像 1335–2611 Hz | 模式 11–14 依次为 4.896、1.872、4.896、1.200 秒；模式 8、9、10 可选单组（4.896、4.608、4.896 秒）或原版多组 |
| FM | “标准”或“窄” | 语音与图像各占独立频带 | 上表时间的 1.5 倍（标准）或 1.8 倍（窄） |

**图像搭配 NORA V2**　语音占用约 800 Hz，图像频带和传输时间保持不变。接收端选“自动”或“图像”。手动发射使用麦克风时，点击 TX 的“NORA V2”可暂停发图，语音保持在原频带，点击“图像”继续。这种组合不向 FreeDV Reporter 或 HamDV 上报。

- **语音来源规则。** 使用“视频文件”来源时，“语音来源”可在“麦克风”与“视频音轨”之间切换，将视频对白一并发出。在“摄像头”模式下，语音来源会锁定为“麦克风”；切换到“图片序列”时也会自动切回“麦克风”。
- **RADE V2 波形与有声导出。** 分频版面默认采用 FreeDV RADE V2（16 kHz 重建语音），[上游 rade_c v2.0.0 文档](https://github.com/freedv/rade_c/blob/9d7a950dd6139d3a054a57a98aa19fae52471f6c/README.md#rade-v2-status)已将其列为稳定波形。三平台导出 MP4 时，若收图时段内有同步语音，会自动附带 AAC 音轨。

### 发射中暂停图像，继续讲话

手动发射搭配“短波分频 V2”和“麦克风”时，在 TX 点击“RADE V2”即可暂停发图。App 会先发完当前这张（HQ 模式 8–10 只发完当前这一组，最多约 4.9 秒）。点击“图像”从下一张继续，点击“停止发射”结束通话。

默认在图像暂停后，语音会从分频的 790 Hz 切换至标准 RADE V2（中心 1500 Hz），恢复发图前再切回分频，全程保持 PTT 且电台频率不变。**每次切换语音会短暂中断**，请待对方重新同步后再讲话。

- **接收端**选“自动”，实时接收和解码录音都能跟随切换，即使从暂停期间开始也能解码标准 V2。手动选“图像”时，需要先收到分频语音才能跟随切换。
- **其他软件**可用标准 RADE V2（如 Horizon 的 **RADEV2**）收听暂停期间的语音。对方仅支持 RADE V1 时，在 TX 选“RADE V1”。
- **希望全程不中断或兼容更早的分频接收端** 时，发射前到“设置 → 音频”关闭“暂停图像时切换为标准 RADE V2”，语音便会全程留在原分频频段。

### 纯语音通话

右侧“接收模式”和 TX 分开设置。App 会记住接收选项，对方切换模式不会改变你下次的发射方式。

**开发中**　NORA V1、NORA V2 和 Mondrian 都可用于纯语音，只有 NORA V2 也可搭配图像。三者都不向 FreeDV Reporter 上报。这三种模式采用不同的波形，也都无法与 RADE 互通。接收可选“自动”或手动指定模式。例如，收到 NORA V2 后，回话时在 TX 也选“NORA V2”，并用语音报呼号。

- **自动**（默认）可从任一模式开始接收，同时搜索图像，一次只播放一路语音。
- **图像**接收纯图和带分频语音的图像。直接调到纯语音通话时不播放语音。
- **手动指定纯语音模式**只解码所选语音，停止搜索图像，可以降低电脑负担。“最近收到”的图像会保留。

要回话，在 TX 选对方可接收的语音模式，点击“开始发射”讲话，说完点击“停止发射”。待机时选择发射方式不会触发 PTT。切回“图像”会保留原有来源、HQ 组数和语音设置。定时发射只发送图像。

### 听不到 RADE V2 语音时

- 先确认“接收模式”选了“自动”。如需手动指定，标准 RADE V2 选“RADE V2”，分频语音加图像选“图像”。短波两端都使用 USB。
- 接收端会显示语音频偏；若检测到偏高或偏低，会在约两秒内自动尝试校正接收语音（不改动电台频率、CAT 或图像解码）。
- 显示语音已同步却听不到声音时，点击扬声器警告或进入“设置 → 音频”，确认扬声器与电台输出指向**不同**物理设备（两者相同时 App 会自动静音，防止把收到的语音送回发射机）。

## FreeDV Reporter 与 NBeeTV Spots

### HamDV 地图上报

点击主窗口 **Spots** 旁的 **HamDV**，可查看各模式的在线电台、频率、收发状态和消息。列表仅在窗口打开时连接，无需启用本台上报。窗口内也可打开 HamDV 地图。

- **双击调频**　配置好 CAT 后，在接收时双击电台呼号或该行其他位置，即可切换到该行显示的频率。只调整频率，不切换模式或启动发射。右键点击呼号可查询 QRZ.com。
- **接收状态**　正在发射的电台排在最前面。RX 表示最近 5 秒有接收记录。本台发射期间，其他同频电台若有新的接收报告会亮绿点，仅表示时间与频率吻合。收到的呼号和 SNR 显示最近 5 分钟内的最后一次接收。

**公开本台信息**

在“设置 → 电台”填写有效呼号，勾选“启用 HamDV 地图上报”，再输入 4 或 6 位 Maidenhead 网格。优先使用 CAT 读取的频率，读取失败时使用手动保存的 kHz 值。**默认关闭**，与 FreeDV Reporter 独立控制，可同时开启。

- 支持 RADE V1、RADE V2、NORA V1、NORA V2 和 Mondrian 纯语音。自动接收时以实际识别的模式为准，待机时沿用预选的纯语音发射模式。发射时上报实际发射模式。图像、分频图像加语音和录音文件解码不上报。
- [HamDV 地图](https://hamdv.rfcake.com/)会公开呼号、网格、频率、模式、收发状态、信噪比及解出的对方呼号，约可回放 24 小时。连接时也会发送操作系统和 NBeeTV 版本。语音、图像和 FreeDV 自定义消息不会发送给 HamDV。

### FreeDV Reporter 公开上报

**公开上报默认关闭。** 启用后，使用 RADE 语音时会在 [qso.freedv.org](https://qso.freedv.org/) 公开你的呼号、网格、频率、收发状态、接收报告、自定义消息、操作系统与 NBeeTV 版本。

1. 在“设置 → 电台”填好有效呼号，勾选“启用 FreeDV Reporter”并输入 4 位或 6 位 Maidenhead 网格。
2. App 会自动填入 CAT 读回的频率（无需打开 CAT 面板，也不自动调频）；使用 VOX、RTS／DTR 或读不到 CAT 时，改用手动保存的 **kHz** 值（如 `7140`）。`rigctld` 连接在启用语音或打开设置窗口时，待机每 2 秒自动读取一次频率；Hamlib 直连串口则在启用上报、切换电台或开启语音时读取。
3. “图像叠加语音”选择 RADE V2 时上报为 `RADEV2` 搭配 `containing_mode: "NBeeTV"`（显示为 **RADEV2 (NBeeTV)**）；切换至 RADE 纯语音则上报标准 **RADEV2** 或 **RADEV1**（不含 `containing_mode`）。暂停图像讲话期间维持发射状态。
4. 启动时默认公开消息为 `NBeeTV <当前版本>`（如 `NBeeTV 0.8.7`）。可在主画面频谱上方的“FreeDV 公开消息”输入单行文字（最多 80 个 Unicode 码位），按 Enter 或“更新”生效，点“清除”移除。消息仅保留至关闭 App，不写入设置文件。
5. 实时收到分频 RADE V2 时，以 `RADEV2 (NBeeTV)` 上报语音 SNR（须图像头呼号验证通过且当张语音同步才附上对方呼号）；收到标准 RADE V2 或 RADE V1 则分别以 `RADEV2`／`RADEV1` 上报 SNR 且对方呼号留空。本台发射或解码录音文件时不发送接收报告。

### NBeeTV Spots

点击主窗口顶栏的 **Spots** 可查看在线承载模式为 **NBeeTV**（如 **RADEV2 (NBeeTV)**）的电台，包括呼号、网格、频率（kHz）、状态、语音 SNR 与公开消息。该窗口仅在打开时匿名读取实时数据，无需启用公开上报。

- **状态与 SNR。** **TX** 表示正在发射；最近 5 秒内有收讯报告显示 **RX**，否则为**灰点**。本台发射期间，同频电台若有 5 秒内的收讯报告会显示**绿点**（仅表示时间与频率吻合）。**语音 SNR（dB）** 显示接收方测得的数值（含 0 与负值），发射中、缺值或超过 5 秒显示“—”。
- **双击调频。** 电台支持 CAT 调频时，**双击该电台所在行**即可切换至对方频率（不改模式、不按 PTT；发射中禁用）。
- **右键打开 QRZ.com。** 在呼号栏**按鼠标右键**，即可在浏览器中直接打开该电台的 `qrz.com` 呼号页面（不干扰左键双击调频）。

## 与 Horizon FREEDV 通联

**两端收发统一使用上边带（USB）并对准相同的显示频率**（含 160、80、40 米，数据模式选 **USB-D** 或 **DATA-U**）。若 Horizon 通过 CAT 同时控制频率和模式，在这三个频段可能自动切换到 DATA-L，请在 **Rig Control → Frequency/Mode Control** 改选 **Enable frequency changes only**（见 [Horizon 用户手册第 8 页](https://github.com/hb9tih/Horizon-FREEDV/releases/download/v3.0/Horizon-FREEDV-3.0-User-Manual-EN.pdf#page=8)），手动将电台保持在 USB。

修改设置前先停止发射，并按下表在 Horizon 的 **MODEM** 菜单中配对模式：

| 通联方式 | NBeeTV | Horizon FREEDV |
| --- | --- | --- |
| 纯语音 | 接收选“自动”，TX 选“RADE V2” | **RADEV2** |
| 语音和图像 | 接收选“自动”，TX 选“图像”和模式 8–14，勾选“图像叠加语音” | **Voice + image (NBeeTV)** |

Horizon 3.0 可接收模式 8–14（含模式 10）；发射预设 **Fast** 对应模式 12、**High quality** 对应模式 8 单组、**Max detail** 对应模式 9 四组。NBeeTV 与 [Horizon FREEDV 3.0](https://github.com/hb9tih/Horizon-FREEDV/releases/tag/v3.0) 的编解码组件已通过上述两种配置的双向离线测试，尚未验证两套软件之间的实际空中通联。

## 信号录音与解码录音文件

- **录制信号。** 在频谱上方的“信号录音”选“录制接收信号 WAV…”或“录制发射信号 WAV…”，会保存为 48 kHz、16 位单声道 PCM WAV（录制完整发射请先选好保存位置再开始发射），可直接拖回主窗口重新解码。
- **解码录音文件。** 将电台 SD 卡或网络 SDR 录制的音频文件拖进主窗口，或点“解码录音文件…”一次选择多个文件（macOS 可直接选文件夹，Windows／Linux 请拖进窗口）。
- 打开文件前先选“接收模式”。录音和实时接收共用设置，混合多种模式的录音建议选“自动”。解码时不通过扬声器播放，完成后可点击“保存语音…”另存 WAV。
- “自动”和“图像”都会搜索短波和 FM 的新旧两代图像模型。8 kHz、12 kHz 等录音无需提前转换。图像按文件名时间（如 IC-705 的 `20261127_113349.wav`、KiwiSDR 的 `…_2026-11-25T12_48_26Z_…`）或文件修改时间排入“最近收到”。
- **支持格式。** macOS 支持系统可读的所有音频文件（WAV、AIFF、M4A、MP3、FLAC…）；Windows／Linux 版内置 WAV 解码并将其余格式交给 FFmpeg（Windows 附带的精简 FFmpeg 不支持 FLAC、MP3、AIFF，请先转为 WAV 或换用完整版 FFmpeg）。

## 接收效果

![同一张照片经模拟短波多径衰落信道后，新版 GPL-3.0 模型在三种模式与四个信噪比下的画质](docs/images/reception.png)

左列为原图，右边四列为新版 GPL-3.0 模型（模式 14 `261226-25`、模式 12 `261226-23`、模式 11 `261226-16`）经 20、10、5、0 dB 双径衰落信道模拟（不开跨帧合并）的画质中位数结果。信号变弱时细节逐步柔和模糊，极弱时才会失去同步而漏图。

实际空中接收记录（方法与细节见[技术说明](docs/TECHNICAL.md)）：

| 信道 | 录音 | 结果 |
| --- | --- | --- |
| 短波 7、14 MHz（SSB） | 2026-11-22 至 27，三个公开 KiwiSDR 接收，八段共 13 分钟，模式 12、13、14 | 收回 734 张；信噪比中位数 −3.3 dB 的一段也收到 31 张 |
| FM（一对电台，接收端移动） | 2026-11-27，四趟共两小时，模式 5、6 | 收到超过 1,200 张 |
| FM 430.300 MHz（IC-705 录音） | 2026-11-28 至 29，35 分 30 秒，模式 15 | 解出 285 张，262 张帧头通过校验；强信号下与原片对比 PSNR 中位数 34.3 dB |

## 命令行工具试用

不接电台也能直接用命令行体验：在解压后的命令行工具目录执行以下命令（macOS／Linux 示例），下载 96×72 测试图，以模式 14 发送三张、加上可复现的短波多径衰落，并将解出的 PPM 图像保存到 `received/`：

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.8.7/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

执行后应在 `received/` 收到三张呼号为 `N0CALL` 的图像；加上 `--model models/261226-25.bin` 即可在 `nbtv-tx` 与 `nbtv-rx` 中测试新版 GPL-3.0 模型。`nbtv-rx` 也支持直接解码 12 或 48 kHz 电台录音（8 kHz 请先用 `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav` 转换）。其他工具包括 `nbtv-sim`（批量信道统计）、`nbtv-learned`（单测图像模型）、`nbtv-voice` 与 `nbtv-duplex`（语音与分频音频测试）。

## 开发与文档

核心使用 C++20 编写，需要 CMake 3.20 及以上。在源码根目录构建命令行工具并运行测试：

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

自行构建图形界面：macOS 加 `-DNBTV_BUILD_MACOS_APP=ON`（需搭配 `-G Ninja`，见下方 macOS App 说明），Windows／Linux 加 `-DNBTV_BUILD_DESKTOP_APP=ON`；要启用语音与 FreeDV Reporter／Spots 再加 `-DNBTV_VOICE=ON`。

含语音的 Windows／Linux 版会自动下载并静态链接 libcurl 8.24.0 与 yyjson 0.12.0；Linux 构建时需要 OpenSSL 静态库，运行时使用系统 CA 证书（Debian／Ubuntu 安装 `libssl-dev` 与 `ca-certificates`）。macOS 版使用系统 Foundation 与 yyjson 0.12.0。

- [macOS App 的操作与构建](apps/macos/README.md) · [Windows／Linux App 的操作与构建](apps/desktop/README.md)
- [短波 SSB 互通规范](docs/HF-SSB.md) · [技术说明：OFDM、信道模拟与实收数据](docs/TECHNICAL.md) · [图像模型、训练与权重](tools/learned/README.md)
- [BX4ACP 收听卡](https://nbeetv.yakumo.tw)：上传电台录音申请带数字签名的收听卡（[自行搭建收听卡网站](apps/web/README.md)）。

## 许可

Copyright (C) 2026 Lee (BX4ACP) and NBeeTV contributors

NBeeTV 的代码和新版图像模型都采用 [GNU GPL 第 3 版](LICENSE)。分发时必须保留版权声明并附上许可证文本；修改过的要注明改了什么、何时改的，并以同一许可证提供源代码。

图像模型分两代，另有几份实验权重：

- **新版（`models/261226-*`）**：采用 GPL 第 3 版。使用 CC0 照片、开放许可字体和程序生成的图形训练，没有使用旧版权重。
- **实验版（`models/261224-*`、`models/261225-*`）**：和新版一样采用 GPL 第 3 版，也使用 CC0 照片训练，没有使用旧版权重。留作测试对照，不在下载包里。
- **旧版（`models/261202-*` 及更早的文件）**：使用 COCO 的照片训练，照片的授权由各作者决定。过渡期内仍随附，之后会移除。

分发新版模型时，请保留这行声明：

> NBeeTV image models © 2026 Lee (BX4ACP), https://github.com/pepefrog1234/NBeeTv, GPL-3.0

下载包里还包含以下第三方程序，完整条款随下载包附上（macOS App 在 `NBTV.app/Contents/Resources`，Windows／Linux 与命令行工具在 `THIRD-PARTY-LICENSES.txt`，FFmpeg 在 `FFMPEG-LICENSE.txt`）：

| 程序 | 用在哪里 | 许可证 |
| --- | --- | --- |
| [rade_c](https://github.com/freedv/rade_c)（v2.0.0）：FreeDV RADE 语音编解码器 C 实现与权重，© Peter B Marks、David Rowe、Mooneer Salem、Amazon | 语音（所有下载包） | BSD 两条款 |
| [NORA V1／V2](https://github.com/ibelinp/nora-vocoder) 和 [Mondrian Full](https://github.com/ibelinp/mondrian-vocoder) 代码及权重，© Pieter Ibelings (N4IP) | 纯语音及图像搭配 NORA V2（开发中） | MIT |
| [Opus](https://github.com/xiph/opus)（1.6.1）：语音特征（LPCNet）与合成（FARGAN），© Xiph.Org 等 | 语音（所有下载包） | BSD 三条款 |
| [yyjson](https://github.com/ibireme/yyjson)（0.12.0）：FreeDV Reporter／Spots JSON 解析 | macOS、Windows、Linux App | MIT |
| [libcurl](https://curl.se)（8.24.0）与 [OpenSSL](https://openssl-library.org/)（Linux 静态 TLS） | Windows／Linux App 的 FreeDV Reporter／Spots | curl 许可、Apache-2.0 |
| [Dear ImGui](https://github.com/ocornut/imgui)（© Omar Cornut）、[SDL 3](https://libsdl.org)（© Sam Lantinga）、[stb](https://github.com/nothings/stb)（© Sean Barrett） | Windows／Linux App | 依次为 MIT、zlib、公有领域或 MIT |
| [FFmpeg](https://ffmpeg.org)，含 x264、dav1d、zlib | Windows 下载包附带的 `ffmpeg.exe`（独立程序，未链接进 NBeeTV） | GPL 第 2 版或更高版本；完整源码为每个版本[发布页](https://github.com/pepefrog1234/NBeeTv/releases)上的 `windows-ffmpeg-source.tar` |

[语音模块的第三方软件](voice/LICENSES/README.md)列出了 rade_c、Opus、NORA 和 Mondrian 的版本、许可证及集成时的修改。
