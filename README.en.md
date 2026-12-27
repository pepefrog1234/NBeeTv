# NBeeTV

**With just 3 kHz of HF bandwidth, the world can hear you and see you.**

[繁體中文](README.md) · [简体中文](README.zh-CN.md) · [日本語](README.ja.md) · [Español](README.es.md) · **English**

NBeeTV is narrowband television (NBTV) software for amateur radio. It sends and receives color pictures through your transceiver’s audio, and you can talk at the same time. On HF SSB a picture can arrive as often as every 0.67 seconds, and on VHF/UHF FM a 192×144 picture arrives about once a second. When you want a clear photo, it can build up a 288×216 picture over 10 seconds. The graphical app runs on macOS, Windows and Linux.

[Download the latest release](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [What’s new in v0.8.5](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.8.5)

![NBeeTV receiving on macOS: the received picture, signal details, recent pictures and the audio waterfall](docs/images/app-receiving.en.png)

## Highlights

- **A weak signal blurs the picture instead of losing it.** A neural network encodes each picture directly as values on OFDM carriers. There is no quantization and no error-correcting code that throws the whole picture away when decoding fails. The lower the SNR, the less detail, but you can usually still tell what the picture shows. When the scene is still, the receiver merges the last few frames, which gives a clearer picture on weak signals.
- **Proven on real radios.** Eight HF recordings on 7 and 14 MHz, received by public web SDRs (KiwiSDR) and 13 minutes long in total, yielded 734 pictures. Two hours of FM recordings between a pair of radios, with the receiving station on the move, yielded more than 1,200.
- **Fast or detailed, your choice.** On HF a 96×72 picture can arrive every 0.67 seconds, which suits cameras and video. Modes 8, 9 and 10 send a 192×144 or 288×216 photo in groups: the first group gives a preview, each later group adds detail, and the receiver rebuilds the picture from whatever groups arrive.
- **Voice and pictures together.** With **Add voice** on, FreeDV’s RADE V2 digital voice and the pictures share one voice channel, each in its own part of the band. The dialogue from a video file can be the voice source. For voice-only calls, choose RADE V1 or V2.
- **Decode recordings directly (v0.6.0).** Drag an audio file recorded on your radio’s SD card or by a web SDR into the window and decoding starts. The app detects the picture mode and handles sample-rate conversion.
- **Everything you need on the air is in the app.** A camera, a video file or an image sequence can be the transmit source. **Canvas** puts your callsign on the picture and **Scheduled TX** sets transmission times. PTT works with the radio’s VOX, serial RTS/DTR, CAT commands sent through Hamlib, or a `rigctld` that is already running. With CAT or `rigctld`, a watchdog process releases PTT for you if the app quits unexpectedly.
- **Three platforms, five languages.** The macOS app is Apple-notarized. Windows (x64, Arm64) and Linux (x86_64, arm64) get a desktop app with the same layout, plus the command-line tools. The interface is available in 繁體中文, 简体中文, 日本語, Español and English. The app tells you about new versions and, with your approval, downloads the update and verifies its SHA-256 checksum.
- **Fully open.** The code is GPL-3.0, and the image model weights and training code are in the repository.

## Download and install

On the [releases page](https://github.com/pepefrog1234/NBeeTv/releases/latest), choose the file for your operating system and processor: `arm64` for Apple silicon and Windows on Arm, `x86_64` for Intel or AMD computers. The packages include the image models and the RADE voice codec.

| Platform | File name ends in | Getting started |
| --- | --- | --- |
| macOS 14 or later | `-macos-arm64-app.zip` or `-macos-x86_64-app.zip` | Unzip and drag the Apple-notarized `NBTV.app` to Applications. |
| Windows 10/11 x64, Windows 11 Arm64 | `-windows-x86_64.zip` or `-windows-arm64.zip` | Extract the whole ZIP first, then open the extracted `nbtv-gui.exe` (don’t run it from inside the ZIP). Keep the `models/` folder next to it. The command-line tools and FFmpeg are included. |
| Linux x86_64/arm64 | `-linux-x86_64.tar.gz` or `-linux-arm64.tar.gz` | Extract and run `./nbtv-gui`. Keep the `models/` folder next to it. The GUI needs glibc 2.35 or later. Install FFmpeg to transmit from video files, save videos, or decode recordings other than WAV. |
| macOS 11 or later, command line only | `-macos-arm64.tar.gz` or `-macos-x86_64.tar.gz` | Extract and run the tools in Terminal. |

- Starting with v0.4.0, the app tells you when a new version is out. With your approval, it downloads the update, verifies its SHA-256 checksum and waits until the station is idle before restarting. With an older version, download the new one manually once.
- If the mode menu in the Windows or Linux app won’t open and reads **No modes available**, the app can’t find the `models/` folder next to it. Extract the whole archive and start the app from the extracted folder.

## Your first reception and transmission

On the first launch of a new installation, the **Setup wizard** guides you through connecting your radio, choosing its audio input and output, and setting the operating mode for your radio model. You can also open the wizard from **Settings**.

1. **Connect the radio audio.** Enter your callsign in **Settings**. Under **Audio**, the input device takes the audio from the radio and the output device feeds audio to the radio. On macOS, allow microphone access the first time you receive. For SSB, [transmit and receive on USB on every band](docs/HF-SSB.md), including 160, 80 and 40 metres. For data mode, use USB-D or DATA-U. Open the filter to cover 352–2648 Hz, and turn off speech compression and noise reduction. Set the transmit audio level so that the radio’s ALC doesn’t act. In **Settings → Audio**, you can choose the radio input, radio output, voice microphone and voice speaker independently. Select **System default** for any device that should follow the computer’s settings.
2. **Receive first.** Select the audio input from the radio and click **Image** on the right. The app automatically recognizes HF and FM pictures, including transmissions with RADE V2 voice. Pictures appear in the main view and under **Recent**.
3. **Set up PTT.** If you use the radio’s VOX, choose **None (VOX)**. You can also use serial RTS/DTR, send CAT commands through Hamlib, or connect to a `rigctld` that is already running. Clicking **Test CAT PTT** makes the radio transmit briefly.
4. **Send a picture.** On the right, choose a camera, a video file or an image sequence, check the preview and click **Start transmitting**. With an image sequence, the next picture is prepared in advance, so the signal doesn’t break when the picture changes. **Canvas** adds text to the picture (long text wraps), and **Scheduled TX** sets when transmissions go out.

**Tune the radio with CAT.** With VOX or RTS/DTR, the CAT button is hidden. Tune the radio manually. To show the button, select serial CAT or `rigctld` under **PTT control**. Turn off **Scheduled TX** and open **CAT** while receiving. The panel reads the radio once when it opens. Click **Read radio** to refresh. Reading sends no PTT command. Enter a frequency in kHz (e.g. `7128.005`) and press Enter or Return, or click **Set frequency**. Clicking USB-D (DATA-U) or FM-D switches modes immediately if supported. Standard USB and FM are read-only. The app reads back each change to verify it.

**FLEX-6600 with [SmartSDR for Mac](https://documents.roskosch.de/smartsdr-mac/)** — Enable the Hamlib (rigctld) server and select the slice under VFO A. On the same Mac, use `127.0.0.1` and the port shown by the server (e.g. `4532`). Under **Programs may**, choose **Read and tune** for tuning or **Read, tune and transmit** if you also use this connection for PTT. Check the slice shown when you open **CAT**. If you change slices in SmartSDR, click **Read radio** to refresh.

When an external `rigctld` controls PTT, NBeeTV keeps the same connection open from key-down to key-up. If an older server closes the connection after replying, NBeeTV can open a new connection to release PTT when you stop transmitting. It never automatically keys the radio again after a disconnect. The CAT PTT test in Settings lasts half a second.

Choose a contact tag before or during transmission. The codes are **1 = CQ, 2 = QSY and 3 = 73**. Code 0 means no tag. For QSY, enter the destination frequency in kHz (e.g. `7128.005`). For SSB announcements and QSY, use the USB dial frequency without adding or subtracting an audio offset. Starting with the next picture encoded, the tag repeats in every picture and HQ group until you press the active tag again to clear it, select another tag or stop transmitting. The receiver shows the tag beside the callsign.

You can save a received picture as a PNG, or click **Select** under **Recent**, tick several pictures and save them as an MP4 in the order they were received. The main view and the video have separate settings for marking each picture’s SNR and receive model name in the top-left corner. When enabled, the video label also shows the local date each picture was received (YYYY-MM-DD).

To clear **Recent**, click **Clear…** and confirm with **Clear All**. Saved files and pictures received while the dialog is open are kept.

## Transmit and receive modes

In **Image**, **Transmit mode** selects the outgoing picture mode. Reception automatically covers HF modes 8–14 and FM modes 3–7 and 15. The table shows picture sizes and times for pictures sent without voice.

| Channel | Mode | Picture | Time per picture | Notes |
| --- | --- | --- | --- | --- |
| HF | 14 | 96×72 | 0.67 s | The fastest; suits a camera or an image sequence. |
| HF | 12 | 96×72 | 1.04 s | About one picture per second, with more detail than mode 14. |
| HF | 11, 13 | 96×72 | 2.72 s | Same time on air; mode 13 has a larger network and takes more computing to decode. |
| HF | **8** | **192×144** | **5.44 s** | Sent in two groups (2.72 s each); the first group gives a preview. |
| HF | **9** | **288×216** | **10.00 s** | Sent in four groups; the first group gives a preview. |
| HF | **10** | **288×216** | **10.88–29.92 s** | Choose 4–11 groups per picture (2.72 s each); later groups add detail to the same picture. |
| FM | 3 | 96×72 | 0.67 s | Small pictures, fast. |
| FM | 4 | 192×144 | 1.01 s | About one large picture per second; needs more computing power. |
| FM | 5, 6, 7 | 192×144 | 2.29, 2.88, 4.43 s | Three speeds; the slower, the more detail. |
| FM | 15 | 192×144 | 2.72 s | The version with pilots, with an IC-705 reception record (see below). |

Both stations need the same image models (every package includes them). In modes 8, 9 and 10, a picture is still rebuilt from the groups that arrive when some are missed; the more groups received, the clearer the picture.

## Voice and pictures together

At the transmitting station, click **Image**, check **Add voice** and choose a layout. Uncheck **Add voice** to send pictures alone. When the transmit source is a video file, you can change **Voice source** from **Microphone** to **Video soundtrack** to send the video’s dialogue with it. When you switch the transmit source to a camera or an image sequence, **Voice source** goes back to **Microphone** automatically.

| Channel | Layout | How the band is split | Time per picture |
| --- | --- | --- | --- |
| HF modes 8–14 | **HF Split V2** | Voice 360–1220 Hz, pictures 1335–2611 Hz | Modes 11–14: 4.896, 1.872, 4.896 and 1.200 s; modes 8, 9 and 10: one group (4.896, 4.608 and 4.896 s) or the original multiple groups |
| FM | **Standard** or **Narrow** | Voice and pictures each have their own band | 1.5 times (Standard) or 1.8 times (Narrow) the times in the table above |

- These split layouts use FreeDV’s RADE V2 for voice. The receiver rebuilds 16 kHz speech, which suits dialogue. [FreeDV lists RADE V2 as a stable waveform](https://github.com/freedv/rade_c/blob/28d4483acf7e4926a198b55d4efe1727d1b8dec5/README.md#rade-v2-status). Both stations still need compatible split layouts.
- On macOS, Windows and Linux, you can export received pictures as an MP4. The app adds an AAC audio track when it has decoded speech within the selected picture intervals.
- v0.6.0 removed the HF **Overlay V1** and **Overlay V2** layouts, which performed poorly in on-air tests. Existing settings switch to **HF Split V2** automatically. If the other station still transmits an overlay from an older version, you receive its pictures but not its voice.

### Pause pictures and keep talking

During a manual transmission with **HF Split V2** and **Microphone**, click **Pause image**. The app finishes the current picture first. In HQ modes 8–10, it finishes only the current group (up to about 4.9 seconds). Skipping the remaining groups reduces detail. Click **Resume image** to send the next picture or **Stop transmitting** to end the transmission. This feature is unavailable with FM, video soundtracks or scheduled transmissions.

By default, once the picture has finished, speech moves from the split band at 790 Hz to standard RADE V2 (nominal centre 1500 Hz). It returns to the split band before pictures resume. NBeeTV keeps PTT engaged. With VOX, the radio determines whether transmission continues. **Expect a short break in speech at each change.** Wait for the other station to regain sync before speaking. Both stations should use USB and leave the dial frequency unchanged.

- **NBeeTV v0.8.1 or later** — Stay on **Image**. Once split speech has been received, live reception and recording playback follow the changes automatically. If you start listening during the voice-only segment, select **Voice only V2**.
- **Other software** — Select standard RADE V2 (**RADEV2** in Horizon) to hear speech during the pause. For V1-only stations, use **Voice only V1** in a separate transmission.
- **Earlier split receivers or uninterrupted split speech** — Before transmitting, turn off **Switch to standard RADE V2 when pausing pictures** in **Settings → Audio**. Speech will stay in the original split band throughout.

## Voice-only calls

Use the **Image** and **Voice only** buttons above the transmit button. Switching leaves PTT off. The buttons are locked during transmission.

1. Click ▾ next to **Voice only** and choose the same version at both stations. V2 is the default. The app remembers your choice after a restart. In **Image** mode, choosing V1 or V2 sets up the button and keeps picture reception active.
2. Click **Voice only V1** or **Voice only V2**. Video playback pauses. The app now decodes only speech from live signals and recordings, keeping pictures in **Recent**. For recordings, choose the version used to make them.
3. Click **Start transmitting** to speak into the microphone and **Stop transmitting** when you finish. Scheduled transmissions still send only the video’s pictures and leave the microphone off.
4. Click **Image** to receive pictures again. The app restores the transmit source, HQ group count, voice settings and voice source. The video stays paused at the same position.

### If you cannot hear V2 speech

- Select **Voice only V2** for a station sending standard RADE V2 on its own. Select **Image** for split voice and pictures. On HF, use USB at both ends.
- The receiver displays the voice frequency offset. If it detects a high or low signal frequency, it tries to correct the received voice and shows when correction is active. This can take about two seconds. The radio frequency, CAT settings and picture decoder stay unchanged.
- If voice is in sync but you hear nothing, click the speaker warning or open **Settings → Audio**. Choose different physical devices for the speaker and the output to the radio. NBeeTV mutes playback when both use the same device to keep received audio out of the transmitter.

## FreeDV Reporter

**Reporting is off by default.** If you enable it, [qso.freedv.org](https://qso.freedv.org/) publicly lists your callsign, grid locator, frequency, transmit/receive status, reception reports and any message you choose to publish while you use voice. The app also sends your operating system name and NBeeTV version.

1. In **Settings → Station**, enter a valid amateur callsign, enable FreeDV Reporter and enter your 4- or 6-character Maidenhead locator.
2. The app automatically fills in the frequency read via CAT, even with the CAT panel closed. It never retunes the radio automatically. With VOX, RTS/DTR or an unavailable CAT reading, it uses the manual frequency you saved in **kHz** (e.g. `7140`).
3. With **Add voice** enabled (split-band voice and pictures together), the app reports `RADEV2` with `containing_mode` set to `NBeeTV`, which appears as **RADEV2 (NBeeTV)** on the site and in FreeDV Reporter. Selecting **Voice only V2** or **Voice only V1** reports standard **RADEV2** or **RADEV1** respectively (without `containing_mode`). Pausing pictures keeps the station marked as transmitting while you talk.
4. Each time you open the app, the public message defaults to `NBeeTV` followed by the current version, for example `NBeeTV 0.8.5`. To set the **Message** shown on the site, type in **FreeDV public message** above the spectrum in the main window. Changes take effect only when you press Enter or click **Update**. To remove the message, click **Clear** or empty the field and press Enter.

NBeeTV limits messages to a single line of up to 80 Unicode code points. You can set a message offline. With voice enabled, the app sends the last confirmed message when it connects and resends it on reconnection. The app keeps the message only until you quit and never saves it in Settings.

With rigctld, the app checks the frequency about every 2 seconds while idle if voice is enabled or Settings is open. With a direct Hamlib serial connection, it reads once when you enable reporting, switch radios or enable voice.

When the app receives standard RADE V2 live, it reports the voice SNR under `RADEV2` and leaves the other callsign blank. **Image** mode also detects standard V2, including when a station pauses pictures and switches to standard voice. To listen to a standalone standard V2 transmission, select **Voice only V2**.

For split-band voice, the app reports SNR under `RADEV2` with `containing_mode: "NBeeTV"` (shown as `RADEV2 (NBeeTV)`). It includes the other callsign only if it verifies the picture header and synchronizes to voice during that picture. Voice only V1 reports under `RADEV1` with a blank callsign. The app sends no reception reports while transmitting or decoding recordings.

### NBeeTV Spots

Click **Spots** in the top bar of the main window to see online stations carried in **NBeeTV** (for example, **RADEV2 (NBeeTV)**). The list shows each station’s callsign, grid locator, frequency (kHz), status, voice SNR and public message. The window reads live data anonymously from qso.freedv.org only while open. You can keep public reporting off.

**TX** means the station is transmitting. **RX** means it reported reception in the last 5 seconds. A **grey dot** means no recent report. While you transmit, a **green dot** replaces RX for stations on your exact dial frequency that reported reception during this transmission within the last 5 seconds. NBeeTV uses the CAT frequency when available and the saved manual reporting frequency otherwise. A green dot indicates a match in time and frequency only. It cannot confirm which signal the station heard.

**Voice SNR (dB)** shows the signal-to-noise ratio measured by the receiving station. Both RX and green-dot rows can show zero or negative values. A dash (—) appears while the station is transmitting, when the report lacks an SNR or when it expires after 5 seconds.

If your radio supports CAT tuning, **double-click anywhere in a station’s row** to tune to its frequency. NBeeTV only requests a frequency change. It never sends a mode change or keys PTT from this window. Tuning is disabled during transmission. With VOX or a manually tuned radio, the list is read-only.

## Working with Horizon FREEDV

**Set both radios to the same dial frequency and use upper sideband (USB) for transmit and receive.** This applies on every SSB band, including 160, 80 and 40 metres. For data mode, select **USB-D** or **DATA-U**.

When Horizon controls both frequency and mode via CAT, it may switch the radio to DATA-L on those three bands. To keep control of the sideband, select **Enable frequency changes only** under **Rig Control → Frequency/Mode Control** ([Horizon manual, page 8](https://github.com/hb9tih/Horizon-FREEDV/releases/download/v3.0/Horizon-FREEDV-3.0-User-Manual-EN.pdf#page=8)). Set the radio to USB manually and check the display after each band change.

Stop transmitting in NBeeTV before changing settings. In Horizon, stop the modem, choose the matching mode from the **MODEM** menu, then restart the modem.

| Contact | NBeeTV | Horizon FREEDV |
| --- | --- | --- |
| Voice only | Click **Voice only V2** for both transmit and receive | **RADEV2** |
| Voice and pictures | Click **Image** for both transmit and receive. To transmit, choose a mode from 8 to 14, check **Add voice** and select **HF Split V2**. On receive, NBeeTV detects the picture mode and group count automatically | **Voice + image (NBeeTV)** |

Horizon 3.0 can receive modes 8–14, including mode 10. Its picture transmit presets are **Fast** (mode 12), **High quality** (mode 8, one group) and **Max detail** (mode 9, four groups).

NBeeTV and the [Horizon FREEDV 3.0](https://github.com/hb9tih/Horizon-FREEDV/releases/tag/v3.0) codec libraries passed two-way offline tests for both configurations. We haven’t tested the two applications together over the air.

## Decode recordings

To record the radio signal, open **Signal recording** above the spectrum, choose **Record RX signal to WAV…** or **Record TX signal to WAV…**, and select a file location. Both produce a 48 kHz, 16-bit mono PCM WAV file. Drag it back into the main window to decode it. To capture the full transmission, select the WAV destination before transmitting. The app finishes the file when transmission ends.

You can decode recorded signals in the app: drag an audio file recorded on your radio’s SD card or by a web SDR into the main window, or click **Decode Recording…** above the spectrum. You can choose several files at once. On macOS you can also choose a whole folder; in the Windows and Linux app, drag the folder into the window.

- Select **Image** to search all HF and FM modes. Sample rates such as 8 kHz and 12 kHz need no conversion, and decoding is much faster than the recording itself.
- Decoded pictures go into **Recent** at the time they were recorded. The time comes from the file name when it includes the start time (for example `20261127_113349.wav` from an IC-705 or `…_2026-11-25T12_48_26Z_…` from KiwiSDR); otherwise it is counted back from the file’s modification time.
- The app automatically decodes RADE V2 speech in split signals. After decoding, **Save Voice…** exports the recovered speech as a separate WAV file.
- Formats: on macOS, any audio file the system can read (WAV, AIFF, M4A, MP3, FLAC…). The Windows and Linux app reads WAV itself and hands other formats to FFmpeg. The FFmpeg bundled with the Windows package can’t read FLAC, MP3 or AIFF, so convert those to WAV first.

## How well it receives

![Picture quality in three modes at four SNRs after the same photo passes through a simulated HF channel](docs/images/reception.png)

The left column is the source photo. The four columns to its right show simulated two-path fading at 20, 10, 5 and 0 dB SNR, and the rows show modes 14, 12 and 11 from top to bottom. Each cell shows the median-quality picture among those received. As the signal weakens, detail gradually blurs; only when it gets weaker still does the receiver lose sync and miss pictures.

On-air reception records (methods and details in the [technical notes](docs/TECHNICAL.md)):

| Channel | Recording | Result |
| --- | --- | --- |
| HF 7 and 14 MHz (SSB) | 2026-11-22 to 27, received by three public KiwiSDRs, eight segments totaling 13 minutes, modes 12, 13 and 14 | 734 pictures recovered, including 31 from a segment with a median SNR of −3.3 dB |
| FM (a pair of radios, receiving station on the move) | 2026-11-27, four trips totaling two hours, modes 5 and 6 | More than 1,200 pictures |
| FM 430.300 MHz (IC-705 recording) | 2026-11-28 to 29, 35 min 30 s, mode 15 | 285 pictures decoded, 262 with valid headers; median PSNR of 34.3 dB against the source video while the signal was strong |

## Try it on the command line, without a radio

Run these commands in the extracted command-line tools folder (shown here for a macOS or Linux terminal). They download the project’s 96×72 test picture, send it three times in mode 14, add reproducible HF multipath fading, and save the decoded PPM pictures to `received/`.

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.8.5/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

You should receive three pictures, each with the callsign N0CALL. `nbtv-rx` also decodes your own radio recordings (12 or 48 kHz WAV; convert 8 kHz files first with `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav`). Other tools: `nbtv-sim` measures reception rate and picture quality in batches, `nbtv-learned` tests the image models on their own, and `nbtv-voice` and `nbtv-duplex` test voice and voice plus pictures using files.

## Development and documentation

The core is written in C++20 and needs CMake 3.20 or later. From the root of the source tree, these commands build the command-line tools and run the tests:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

To build the graphical app yourself, add `-DNBTV_BUILD_MACOS_APP=ON` on macOS (it needs Ninja; see the macOS app guide below) or `-DNBTV_BUILD_DESKTOP_APP=ON` on Windows and Linux. Add `-DNBTV_VOICE=ON` as well to include voice.

Voice-enabled Windows and Linux builds automatically download and statically link libcurl 8.24.0. Linux needs the static OpenSSL libraries at build time and the system CA certificates at runtime (`libssl-dev` and `ca-certificates` on Debian and Ubuntu). The macOS app uses Foundation.

- [macOS app: operation and build](apps/macos/README.md) · [Windows and Linux app: operation and build](apps/desktop/README.md)
- [Technical notes: OFDM, channel simulation and on-air data](docs/TECHNICAL.md) · [Image models, training and weights](tools/learned/README.md)
- [BX4ACP reception cards](https://nbeetv.yakumo.tw): upload a radio recording to apply for a digitally signed reception card ([host a reception card site yourself](apps/web/README.md)).

## License

Copyright (C) 2026 Lee (BX4ACP) and NBeeTV contributors

NBeeTV’s code and its new image models are licensed under the [GNU GPL version 3](LICENSE). If you distribute them, keep the copyright notices and include the license text. If you modify them, state what you changed and when, and provide the source under the same license.

The image models come in two generations, plus a few experimental weights:

- **New (`models/261226-*`)**: licensed under GPL version 3. Trained on CC0 photographs, openly licensed fonts and program-generated graphics, without using the old weights.
- **Experimental (`models/261224-*`, `models/261225-*`)**: also licensed under GPL version 3 and trained on CC0 photographs, without using the old weights. They are kept as test references and are not in the packages.
- **Old (`models/261202-*` and earlier)**: trained on COCO photographs, whose licenses vary by photographer. They are still included during the transition and will be removed later.

When you distribute the new models, keep this notice:

> NBeeTV image models © 2026 Lee (BX4ACP), https://github.com/pepefrog1234/NBeeTv, GPL-3.0

The packages also contain the third-party software below, and every package includes the license texts: in `NBTV.app/Contents/Resources` for the macOS app, in `THIRD-PARTY-LICENSES.txt` for the Windows and Linux app and the command-line tools, and in `FFMPEG-LICENSE.txt` for FFmpeg.

| Software | Where it is used | License |
| --- | --- | --- |
| [rade_c](https://github.com/freedv/rade_c): the C implementation and weights of FreeDV’s RADE voice codec, © Peter B Marks, David Rowe, Mooneer Salem, Amazon | Voice (every package) | BSD 2-Clause |
| [Opus](https://github.com/xiph/opus): speech features (LPCNet) and synthesis (FARGAN), © Xiph.Org and others | Voice (every package) | BSD 3-Clause |
| [Dear ImGui](https://github.com/ocornut/imgui) (© Omar Cornut), [SDL 3](https://libsdl.org) (© Sam Lantinga), [stb](https://github.com/nothings/stb) (© Sean Barrett) | Windows and Linux app | MIT, zlib, and public domain or MIT, respectively |
| [FFmpeg](https://ffmpeg.org), with x264, dav1d and zlib | The `ffmpeg.exe` bundled in the Windows packages: a separate program, not linked into NBeeTV | GPL version 2 or later; the complete source code is `windows-ffmpeg-source.tar` on each [release page](https://github.com/pepefrog1234/NBeeTv/releases) |

See [voice/LICENSES](voice/LICENSES/README.md) for the rade_c and Opus versions, licenses and changes applied at build time.
