# NBeeTV

**With just 3 kHz of HF bandwidth, the world can hear you and see you.**

[繁體中文](README.md) · [简体中文](README.zh-CN.md) · [日本語](README.ja.md) · [Español](README.es.md) · **English**

NBeeTV is narrowband television (NBTV) software for amateur radio. It sends and receives color pictures through your transceiver’s audio, and lets you talk at the same time. On HF SSB it delivers a 96×72 picture as fast as every 0.67 seconds, and on VHF/UHF FM a 192×144 picture arrives about once a second; when you want a crisp photo, it builds up a 288×216 picture progressively in 10 seconds. macOS, Windows and Linux all share the same graphical layout alongside command-line tools.

[Download the latest release](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [What’s new in v0.8.7](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.8.7)

![NBeeTV receiving: received picture, contact tag, signal details, recent pictures and audio waterfall](docs/images/app-receiving.en.png)

## Highlights

- **A weak signal blurs the picture instead of losing it.** A neural network encodes each picture directly as values on OFDM carriers—no quantization and no all-or-nothing error-correcting code that discards the whole picture. Lower SNR simply reduces detail while keeping the subject recognizable; when the scene is still, the receiver merges recent frames for extra clarity.
- **Proven on real radios.** Eight HF recordings on 7 and 14 MHz received via public KiwiSDRs (13 minutes total) recovered 734 pictures; two hours of mobile FM recordings yielded more than 1,200.
- **Fast or detailed, your choice.** HF sends 96×72 frames every 0.67 s for cameras and video, while modes 8, 9 and 10 transmit 192×144 or 288×216 photos progressively in groups—showing a preview on the first group and refining detail with every group that arrives.
- **New GPL-3.0 image models with a smooth transition.** Packages bundle both the new clean-room image models and legacy compatibility models. The receiver automatically detects and decodes both generations, and you can switch transmit models anytime in **Settings → Image Models**.
- **Voice and pictures together, or voice-only calls.** Checking **Add voice** pairs FreeDV RADE V2 or NORA V2 digital speech with pictures in a split voice channel. You can pause pictures and keep talking. Voice-only calls support RADE V1 and RADE V2. The development build also supports NORA V1, NORA V2 and Mondrian.
- **Record signals and decode recordings directly.** Record RX or TX signals to 48 kHz WAV, or drag audio files from a radio SD card or web SDR straight into the window—mode, voice and sample rate are handled automatically.
- **Built for real on-air operation.** Includes a guided Setup Wizard, CAT tuning with automatic LSB/LSB-D warning, customizable transmit hotkey, Canvas text overlay, contact tags (CQ/QSY/73), Scheduled TX, FreeDV Reporter and NBeeTV Spots (double-click to tune, right-click a callsign for QRZ.com), plus a PTT watchdog for CAT and `rigctld`.
- **Three platforms, five languages, fully open.** Apple-notarized macOS app and matching desktop apps plus CLI tools for Windows (x64, Arm64) and Linux (x86_64, arm64). Five UI languages, SHA-256-verified updates, and GPL-3.0 code and new image models.

## Download and install

On the [releases page](https://github.com/pepefrog1234/NBeeTv/releases/latest), pick the archive matching your OS and CPU: `arm64` for Apple silicon and Windows on Arm, `x86_64` for Intel or AMD. Every package includes the complete image models and the RADE voice codec.

| Platform | File name ends in | Getting started |
| --- | --- | --- |
| macOS 14 or later | `-macos-arm64-app.zip` or `-macos-x86_64-app.zip` | Unzip and drag the Apple-notarized `NBTV.app` to Applications. |
| Windows 10/11 x64, Windows 11 Arm64 | `-windows-x86_64.zip` or `-windows-arm64.zip` | Extract the entire ZIP first, then run `nbtv-gui.exe` (do not launch it from inside the ZIP). Keep the `models/` folder next to it. Includes CLI tools and FFmpeg. |
| Linux x86_64/arm64 | `-linux-x86_64.tar.gz` or `-linux-arm64.tar.gz` | Extract and run `./nbtv-gui`, keeping `models/` next to it. The GUI requires glibc 2.35 or later; install FFmpeg for video sources, MP4 export or non-WAV recordings. |
| macOS 11 or later (CLI only) | `-macos-arm64.tar.gz` or `-macos-x86_64.tar.gz` | Extract and run the tools in Terminal. |

- The app checks for updates and, with your approval, downloads the release, verifies its SHA-256 checksum and restarts only when the station is idle.
- If the mode menu on Windows or Linux won’t open and reads **No modes available**, the app cannot find `models/` next to the executable: extract the full archive and launch it from the extracted folder.

## Quick start

On first launch, the **Setup wizard** walks you through connecting your transceiver (USB/serial as well as network radios such as Icom native LAN and `rigctld`), selecting audio devices and confirming the radio mode. You can reopen it anytime from **Settings**.

1. **Connect radio audio.** Enter your callsign under **Settings → Station**, then assign the four audio devices independently under **Settings → Audio**: radio input, radio output, voice microphone and voice speaker (choose **System default** only where you want to follow OS settings). On macOS, grant microphone access on first receive. On HF SSB, [always transmit and receive on USB across every band](docs/HF-SSB.md), including 160, 80 and 40 metres; for data modes select **USB-D** or **DATA-U**. Keep the filter open across 352–2648 Hz, disable speech compression and noise reduction, and adjust TX level so ALC stays inactive.
2. **Receive first.** Select the radio audio input and leave **Receive mode** on **Auto** in the right sidebar. NBeeTV detects pictures, pictures with voice, and supported voice-only signals. Pictures appear in the main view and **Recent**.
3. **Configure PTT.** Choose **None (VOX)** for radio VOX, or use serial RTS/DTR, Hamlib CAT commands or an existing `rigctld` server. **Test CAT PTT** keys the radio for half a second to verify control; with CAT or `rigctld`, a watchdog process releases PTT if the app exits unexpectedly.
4. **Transmit pictures.** Select **Image** in the TX row, choose Camera, Video file or Images, inspect the preview and click **Start transmitting** (or press your transmit hotkey). Image sequences preload the next image without breaking sync. **Canvas** overlays wrapping text and **Scheduled TX** automates timed broadcasts.

### Keyboard shortcuts, contact tags and export

- **Customizable transmit hotkey.** By default, **`⌘⇧T`** (macOS) or **`Ctrl+Shift+T`** (Windows/Linux) starts and stops transmission. In **Settings → Keyboard Shortcuts**, click the recorder button to bind another modifier combo or function key (`F1–F12`), or use **Clear** and **Reset**. Bare typing keys and reserved system shortcuts are rejected, and the hotkey is ignored while typing in text fields or when dialogs are open.
- **Contact tags (CQ/QSY/73).** Select a tag before or during transmission (**1 = CQ, 2 = QSY, 3 = 73**; 0 = none). For QSY, enter the target frequency in kHz (down to 0.001 kHz, e.g. `7128.005`) using the USB dial frequency without adding or subtracting any audio offset. Starting with the next encoded frame, every picture and HQ group repeats the tag until clicked again to clear or transmission stops.
- **Save PNG, export MP4 and clear.** Save the displayed picture as PNG, or click **Select** under **Recent** to export multiple frames in order as an MP4 (including an AAC audio track when voice synced). Top-left SNR and decoded model badges can be toggled separately for the main view and video exports (video labels also stamp the local receive date `YYYY-MM-DD` and voice SNR). To empty the list, click **Clear… → Clear All** (saved files and pictures received while confirming are kept).

### CAT control and LSB warning

- **CAT tuning and mode switching.** Selecting serial CAT or `rigctld` (with Scheduled TX off) shows the **CAT** button in the top bar (hidden for VOX or RTS/DTR). Opening **CAT** while receiving reads the radio once without keying PTT; click **Read radio** to refresh. Enter a frequency in kHz (e.g. `7128.005`) and press Enter/Return or **Set frequency** to tune; on supported radios, clicking **USB-D (DATA-U)** or **FM-D** switches immediately and reads back to confirm (plain USB/FM are read-only).
- **Automatic LSB/LSB-D warning.** While CAT is enabled, the app monitors the radio mode in the background. If it detects **LSB** or **LSB-D**, a warning bar appears along the bottom of the main window reminding you to switch to USB/USB-D for HF NBeeTV.
- **FLEX-6600 with [SmartSDR for Mac](https://documents.roskosch.de/smartsdr-mac/).** Enable the Hamlib (`rigctld`) server, choose the target slice under VFO A, and point NBeeTV on the same Mac to `127.0.0.1` and the server’s port (e.g. `4532`). Set **Programs may** to **Read and tune** for tuning, or **Read, tune and transmit** if also using it for PTT. Click **Read radio** after switching slices in SmartSDR.
- **External `rigctld` PTT safety.** NBeeTV holds one connection from key-down to key-up; if an older server closes the socket after replying, it opens a fresh connection to release PTT on stop and never re-keys automatically after a disconnect.

**Want your AI to walk you through setup?** Open **Settings → [AI setup assistant](docs/ai-setup.md)** for Muse notifications, image queries in Claude or another read-only MCP connection. Start with **I’m not sure which to choose** if needed. Preview the prompt, select **Copy prompt** and paste it into your AI chat. Copying the prompt does not enable services or send any data.

Under **Settings → AI agents (MCP) → Claude image history**, you can extend the default 10-minute window to 24 hours. Keep NBeeTV and the connector running. Claude can access up to the 1,024 most recent images.

## Picture modes and model transition

With **Image** selected in the TX row, **Transmit mode** sets the outgoing picture format. Both **Auto** and **Image** receive modes scan all HF and FM picture modes. The table shows picture dimensions and times without voice.

| Channel | Mode | Picture | Time per picture | Notes |
| --- | --- | --- | --- | --- |
| HF | 14 | 96×72 | 0.67 s | Fastest; suits cameras and image sequences. |
| HF | 12 | 96×72 | 1.04 s | Roughly one picture per second with more detail than mode 14. |
| HF | 11, 13 | 96×72 | 2.72 s | Same air time; mode 13 uses a larger network with higher CPU decode cost. |
| HF | **8** | **192×144** | **5.44 s** | Sent in two groups (2.72 s each); preview arrives on the first group. |
| HF | **9** | **288×216** | **10.00 s** | Sent in four groups; preview arrives on the first group. |
| HF | **10** | **288×216** | **10.88–29.92 s** | Choose 4–11 groups per picture (2.72 s each); later groups add detail. |
| FM | 3 | 96×72 | 0.67 s | Fast small pictures. |
| FM | 4 | 192×144 | 1.01 s | About one large picture per second; higher compute load. |
| FM | 5, 6, 7 | 192×144 | 2.29, 2.88, 4.43 s | Three speeds; slower yields finer detail. |
| FM | 15 | 192×144 | 2.72 s | Pilot-bearing large picture with an IC-705 on-air record (below). |

In modes 8, 9 and 10, missed groups still allow reconstruction from whichever groups arrive, getting sharper with every additional group.

### Model transition period

NBeeTV is transitioning from its legacy image models to the new clean-room (GPL-3.0) models:

- **Fully automatic dual-generation receive.** Every package ships all 38 weights (19 legacy + 19 new `261226-*`). The receiver automatically identifies and decodes both generations—including very weak signals and single-group HQ recovery—and displays the actual decoded model name.
- **Switch transmit models anytime.** During the transition, transmission defaults to legacy models for compatibility with older versions and shows a one-time, non-blocking notice banner. Click **Switch to New Models** on the banner or switch anytime under **Settings → Image Models** to **New models** (the receiving station needs **v0.8.5** or later to decode new-model transmissions). Legacy models will be removed in a future release.

## Voice and voice-only calls

### Voice and pictures together

Select **Image** in the TX row, check **Add voice**, then choose **RADE V2** (default) or **NORA V2** from the dropdown. On FM, select **Standard** or **Narrow** along with the codec. Clear **Add voice** to send pictures alone.

| Channel | Layout | Band allocation | Time per picture |
| --- | --- | --- | --- |
| HF modes 8–14 | HF split | RADE V2 at 360–1220 Hz or NORA V2 at about 390–1190 Hz, pictures 1335–2611 Hz | Modes 11–14: 4.896, 1.872, 4.896, 1.200 s; modes 8, 9, 10: single group (4.896, 4.608, 4.896 s) or multi-group |
| FM | **Standard** or **Narrow** | Dedicated voice and picture bands | 1.5× (Standard) or 1.8× (Narrow) the picture-only times above |

**Pictures with NORA V2** use about 800 Hz for speech. The picture band and transmission time stay the same. Set reception to **Auto** or **Image**. During manual microphone transmission, choose **NORA V2** in TX to pause pictures while keeping speech in the same band. Choose **Image** to resume. This combination sends no reports to FreeDV Reporter or HamDV.

- **Voice source rules.** With a **Video file** source, **Voice source** switches between **Microphone** and **Video soundtrack** to transmit the video’s dialogue. In **Camera** mode, voice source is locked to **Microphone**; switching to **Images** (image sequence) also returns to **Microphone** automatically.
- **RADE V2 waveform and audio MP4 export.** Split layouts default to FreeDV RADE V2 (16 kHz speech reconstruction), listed as a stable waveform in the [upstream rade_c v2.0.0 documentation](https://github.com/freedv/rade_c/blob/9d7a950dd6139d3a054a57a98aa19fae52471f6c/README.md#rade-v2-status). MP4 exports across all three platforms automatically include an AAC audio track whenever speech synced during the selected pictures.

### Pause pictures and keep talking

During manual **HF Split V2** transmission with **Microphone**, select **RADE V2** under TX to pause pictures. NBeeTV finishes the current picture first, or just the current group in HQ modes 8–10 (up to about 4.9 s). Click **Image** to resume with the next picture or **Stop transmitting** to end the call.

By default, pausing pictures shifts speech from the 790 Hz split band to standard RADE V2 (1500 Hz nominal center) and returns before resuming pictures, keeping PTT active and dial frequency unchanged. **Expect a brief speech gap at each transition**—wait for the other station to resync before speaking.

- **Auto** follows both switches live and when decoding recordings. It can pick up standard V2 even if you join during a pause. **Image** receive mode follows only after it has received split-band speech.
- **Other software** can receive speech during the picture pause using standard RADE V2 (**RADEV2** in Horizon). For a station that only supports RADE V1, select **RADE V1** under TX.
- **For uninterrupted split speech or older split receivers**, turn off **Switch to standard RADE V2 when pausing pictures** in **Settings → Audio** before transmitting.

### Voice-only calls

NBeeTV saves **Receive mode** separately from the TX setting. If the other station switches modes, your next transmission still uses your own TX selection.

**In development.** NORA V1, NORA V2 and Mondrian support voice-only calls. NORA V2 also supports pictures. None of these codecs report to FreeDV Reporter. Each uses a different waveform, incompatible with the other two and with RADE. Use **Auto** or select a receive mode manually. For example, if you hear NORA V2, choose **NORA V2** for TX to reply and say your callsign on air.

- **Auto** (default) can start with any supported signal. It continues looking for pictures and plays one voice stream at a time.
- **Image** receives pictures with or without split-band speech. It stays silent if you tune directly into a voice-only call.
- **Selecting a specific voice mode** decodes only that mode. This stops picture searches to save CPU and keeps pictures already in **Recent**.

To reply, choose a TX voice mode the other station can receive. Click **Start transmitting** to talk and **Stop transmitting** when done. Selecting a mode while idle does not key PTT. Switching back to **Image** keeps your source, HQ group count and voice settings. Scheduled TX sends pictures only.

### If you cannot hear RADE V2 speech

- Check that **Receive mode** is set to **Auto**. For manual reception, use **RADE V2** for standard RADE V2 or **Image** for split speech with pictures. Use USB at both ends on HF.
- The receiver displays voice frequency offset and automatically attempts frequency correction over ~2 seconds when offset is detected (without touching radio frequency, CAT or picture decoding).
- If voice shows synced with no audio, click the speaker warning or open **Settings → Audio** and assign **different** physical devices for the speaker and radio output (NBeeTV auto-mutes if both point to the same device so received audio cannot loop into the transmitter).

## FreeDV Reporter and NBeeTV Spots

### HamDV map reporting

Click **HamDV** next to **Spots** in the main window to see stations across all modes. The list connects only while open. Viewing it does not enable station reporting. A link opens the HamDV map.

- **Tune by double-clicking** the station callsign or anywhere on its row while receiving with CAT configured. NBeeTV tunes to the frequency shown on that row without changing modes or keying PTT. Right-click a callsign to look it up on QRZ.com.
- **Reception**. Transmitting stations appear first. RX marks a reception within the last 5 seconds. A green dot means another station on your frequency reported a new reception during your transmission. It indicates a match in time and frequency only. The heard callsign and SNR show the last reception within 5 minutes.

**Share your station**

In **Settings → Station**, enter a valid callsign, select **Enable HamDV map reporting** and enter your 4- or 6-character Maidenhead grid locator. NBeeTV uses the CAT dial frequency when available and falls back to the saved frequency in kHz. Reporting is **off by default**. You can enable HamDV and FreeDV Reporter independently or together.

- Voice-only modes include RADE V1, RADE V2, NORA V1, NORA V2 and Mondrian. Auto RX reports the detected mode and uses the selected voice-only TX mode when idle. Transmission reports use the actual TX mode. Pictures, split-band picture and voice, and recording playback are excluded.
- The [HamDV map](https://hamdv.rfcake.com/) makes the callsign, grid, frequency, mode, TX/RX status, SNR and any decoded remote callsign public, with about 24 hours of replay. NBeeTV also sends the operating system name and app version on connection. It sends no audio, pictures or FreeDV custom messages to HamDV.

### FreeDV Reporter

**Off by default.** When enabled with RADE voice active, [qso.freedv.org](https://qso.freedv.org/) lists your callsign, grid locator, frequency, TX/RX status, reception reports, public message, OS name and NBeeTV version.

1. In **Settings → Station**, enter a valid callsign, enable FreeDV Reporter and fill in your 4- or 6-character Maidenhead grid locator.
2. Frequency is populated automatically via CAT (even with the CAT panel closed, without ever retuning the radio), falling back to the saved manual **kHz** value (e.g. `7140`) for VOX/RTS/DTR or unavailable CAT. With `rigctld`, idle polling runs every ~2 seconds while voice is enabled or Settings is open; direct Hamlib serial reads when enabling reporting, switching radios or enabling voice.
3. With **Add voice** set to RADE V2, NBeeTV reports `RADEV2` with `containing_mode: "NBeeTV"` (shown as **RADEV2 (NBeeTV)**). RADE voice-only calls report standard **RADEV2** or **RADEV1** without `containing_mode`. Pausing pictures keeps TX status active.
4. The startup default message is `NBeeTV <version>` (e.g. `NBeeTV 0.8.7`). Edit it in **FreeDV public message** above the spectrum (single line, up to 80 Unicode code points), press Enter or **Update** to apply, or **Clear** to remove; it lasts only until the app quits.
5. Live split-band RADE V2 reception reports voice SNR under `RADEV2 (NBeeTV)` (attaching the remote callsign only when the picture header verifies and voice syncs during that picture); standard RADE V2 and V1 report SNR under `RADEV2`/`RADEV1` with a blank callsign. No reports are sent while transmitting or decoding recordings.

### NBeeTV Spots

Click **Spots** in the top bar to list online stations carried in **NBeeTV** (e.g. **RADEV2 (NBeeTV)**) with callsign, grid, frequency (kHz), status, voice SNR and public message. Live data is fetched anonymously only while the window is open—public reporting can remain off.

- **Status and SNR.** **TX** = transmitting; **RX** = reception reported within 5 s; **grey dot** = no recent report. While you transmit, a **green dot** highlights stations on your frequency reporting reception within 5 s (indicates time/frequency coincidence only). **Voice SNR (dB)** includes 0 and negative values and shows `—` during TX, missing data or after 5 s.
- **Double-click to tune.** With CAT tuning supported, **double-click a station’s row** to tune to its frequency (never changes mode or keys PTT; disabled while transmitting).
- **Right-click for QRZ.com.** **Right-click a callsign** to open that station’s `qrz.com` page directly in your browser (without interfering with double-click tuning).

## Working with Horizon FREEDV

**Set both radios to the same USB dial frequency for TX and RX** on every SSB band (including 160, 80 and 40 m; select **USB-D** or **DATA-U** for data). If Horizon controls both frequency and mode over CAT, it may switch to DATA-L on those bands—choose **Enable frequency changes only** under **Rig Control → Frequency/Mode Control** ([Horizon manual, page 8](https://github.com/hb9tih/Horizon-FREEDV/releases/download/v3.0/Horizon-FREEDV-3.0-User-Manual-EN.pdf#page=8)) and keep the radio on USB manually.

Stop transmitting before changing settings and match modes in Horizon’s **MODEM** menu:

| Contact | NBeeTV | Horizon FREEDV |
| --- | --- | --- |
| Voice only | Set RX to **Auto** and TX to **RADE V2** | **RADEV2** |
| Voice and pictures | Set RX to **Auto**. For TX, choose **Image**, select mode 8–14 and check **Add voice** | **Voice + image (NBeeTV)** |

Horizon 3.0 receives modes 8–14 (including mode 10) and transmits **Fast** (mode 12), **High quality** (mode 8, 1 group) and **Max detail** (mode 9, 4 groups). Both setups passed two-way offline codec interoperability tests with [Horizon FREEDV 3.0](https://github.com/hb9tih/Horizon-FREEDV/releases/tag/v3.0); live over-the-air testing between the two apps has not yet been performed.

## Signal recording and decoding recordings

- **Signal recording.** Under **Signal recording** above the spectrum, choose **Record RX signal to WAV…** or **Record TX signal to WAV…** to capture 48 kHz, 16-bit mono PCM WAV files (pick the destination before transmitting to record a full TX). Drag saved WAV files straight back into the window to decode.
- **Decode recordings.** Drag radio SD card or web SDR audio files into the main window, or click **Decode Recording…** to pick multiple files (on macOS you can also choose a folder; on Windows/Linux drag the folder in).
- Set **Receive mode** before opening a file. Recordings use the same setting as live reception. Choose **Auto** for mixed signals. Decoding runs silently. Use **Save Voice…** afterward to export the speech as WAV.
- **Auto** and **Image** scan both generations of HF and FM picture models. No prior sample-rate conversion is needed, even at 8 or 12 kHz. Pictures appear in **Recent** with times based on the filename (`20261127_113349.wav` on IC-705, `…_2026-11-25T12_48_26Z_…` on KiwiSDR) or file modification time.
- **Formats.** macOS reads any system-supported audio format (WAV, AIFF, M4A, MP3, FLAC…). Windows and Linux decode WAV natively and delegate other formats to FFmpeg (the compact FFmpeg bundled on Windows does not decode FLAC, MP3 or AIFF—convert to WAV first or swap in a full FFmpeg build).

## How well it receives

![Picture quality of the new GPL-3.0 models across three modes and four SNRs over a simulated HF multipath fading channel](docs/images/reception.png)

The left column shows the original photo; the four columns to its right show median-quality frames from the new GPL-3.0 models (mode 14 `261226-25`, mode 12 `261226-23`, mode 11 `261226-16`) over a simulated two-path fading channel at 20, 10, 5 and 0 dB SNR (without frame merging). As SNR drops, detail softens gracefully before sync is lost at very low levels.

On-air reception records (methods and details in the [technical notes](docs/TECHNICAL.md)):

| Channel | Recording | Result |
| --- | --- | --- |
| HF 7 and 14 MHz (SSB) | 2026-11-22 to 27, three public KiwiSDRs, 8 segments (13 min), modes 12, 13 and 14 | 734 pictures recovered (including 31 in a segment with −3.3 dB median SNR) |
| FM (two radios, mobile RX) | 2026-11-27, 4 trips (2 hours), modes 5 and 6 | More than 1,200 pictures |
| FM 430.300 MHz (IC-705) | 2026-11-28 to 29, 35 min 30 s, mode 15 | 285 pictures decoded, 262 valid headers (34.3 dB median PSNR against source while strong) |

## Try it on the command line

Run these commands inside the extracted CLI tools folder (macOS/Linux example) to download the 96×72 test picture, transmit 3 frames in mode 14, add reproducible HF multipath fading and save decoded PPM frames into `received/`:

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.8.7/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

You should receive three frames with callsign `N0CALL`. Pass `--model models/261226-25.bin` to `nbtv-tx` and `nbtv-rx` to test the new GPL-3.0 models. `nbtv-rx` also decodes 12 or 48 kHz radio WAVs directly (convert 8 kHz files first with `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav`). Other tools: `nbtv-sim`, `nbtv-learned`, `nbtv-voice` and `nbtv-duplex`.

## Development and documentation

The core is written in C++20 and requires CMake 3.20 or later. From the source tree root, build the CLI tools and run tests:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

To build the GUI apps, add `-DNBTV_BUILD_MACOS_APP=ON` on macOS (requires `-G Ninja`; see the macOS guide below) or `-DNBTV_BUILD_DESKTOP_APP=ON` on Windows and Linux; add `-DNBTV_VOICE=ON` to enable voice and FreeDV Reporter/Spots.

Voice-enabled Windows and Linux builds automatically download and statically link libcurl 8.24.0 and yyjson 0.12.0. Linux needs static OpenSSL libraries at build time and system CA certificates at runtime (`libssl-dev` and `ca-certificates` on Debian/Ubuntu). The macOS app uses Foundation and yyjson 0.12.0.

- [macOS app: operation and build](apps/macos/README.md) · [Windows and Linux app: operation and build](apps/desktop/README.md)
- [HF SSB interoperability](docs/HF-SSB.md) · [Technical notes: OFDM, channel simulation and on-air data](docs/TECHNICAL.md) · [Image models, training and weights](tools/learned/README.md)
- [BX4ACP reception cards](https://nbeetv.yakumo.tw): upload a radio recording to request a digitally signed reception card ([host a reception card site yourself](apps/web/README.md)).

## License

Copyright (C) 2026 Lee (BX4ACP) and NBeeTV contributors

NBeeTV’s code and its new image models are licensed under the [GNU GPL version 3](LICENSE). If you distribute them, keep the copyright notices and include the license text. If you modify them, state what you changed and when, and provide the source under the same license.

The image models come in two generations, plus a few experimental weights:

- **New (`models/261226-*`)**: licensed under GPL version 3. Trained on CC0 photographs, openly licensed fonts and program-generated graphics, without using the old weights.
- **Experimental (`models/261224-*`, `models/261225-*`)**: also licensed under GPL version 3 and trained on CC0 photographs, without using the old weights. They are kept as test references and are not in the packages.
- **Old (`models/261202-*` and earlier)**: trained on COCO photographs, whose licenses vary by photographer. They are still included during the transition and will be removed later.

When you distribute the new models, keep this notice:

> NBeeTV image models © 2026 Lee (BX4ACP), https://github.com/pepefrog1234/NBeeTv, GPL-3.0

The packages also contain the third-party software below, with full license texts included (`NBTV.app/Contents/Resources` on macOS, `THIRD-PARTY-LICENSES.txt` on Windows/Linux and CLI tools, and `FFMPEG-LICENSE.txt` for FFmpeg):

| Software | Where it is used | License |
| --- | --- | --- |
| [rade_c](https://github.com/freedv/rade_c) (v2.0.0): C implementation and weights of FreeDV’s RADE voice codec, © Peter B Marks, David Rowe, Mooneer Salem, Amazon | Voice (every package) | BSD 2-Clause |
| [NORA V1/V2](https://github.com/ibelinp/nora-vocoder) and [Mondrian Full](https://github.com/ibelinp/mondrian-vocoder) code and weights, © Pieter Ibelings (N4IP) | Voice-only calls and pictures with NORA V2 (in development) | MIT |
| [Opus](https://github.com/xiph/opus) (1.6.1): speech features (LPCNet) and synthesis (FARGAN), © Xiph.Org and others | Voice (every package) | BSD 3-Clause |
| [yyjson](https://github.com/ibireme/yyjson) (0.12.0): FreeDV Reporter/Spots JSON parser | macOS, Windows and Linux apps | MIT |
| [libcurl](https://curl.se) (8.24.0) and [OpenSSL](https://openssl-library.org/) (Linux static TLS) | FreeDV Reporter/Spots on Windows and Linux | curl license, Apache-2.0 |
| [Dear ImGui](https://github.com/ocornut/imgui) (© Omar Cornut), [SDL 3](https://libsdl.org) (© Sam Lantinga), [stb](https://github.com/nothings/stb) (© Sean Barrett) | Windows and Linux app | MIT, zlib, and public domain or MIT, respectively |
| [FFmpeg](https://ffmpeg.org), with x264, dav1d and zlib | Bundled `ffmpeg.exe` on Windows (separate executable, not linked into NBeeTV) | GPL version 2 or later; complete source in `windows-ffmpeg-source.tar` on each [release page](https://github.com/pepefrog1234/NBeeTv/releases) |

See [voice/LICENSES](voice/LICENSES/README.md) for the versions, licenses and integration changes for rade_c, Opus, NORA and Mondrian.
