# NBeeTV

[繁體中文](README.md) · [简体中文](README.zh-CN.md) · [日本語](README.ja.md) · [Español](README.es.md) · **English**

NBeeTV sends and receives color pictures through the audio connection of an amateur radio transceiver. You can send voice alongside the pictures. On HF SSB, you can update a small picture every 0.67 seconds or send a 288×216 photo that builds up over 10 seconds. On VHF or UHF FM, you can send a 192×144 picture about once a second. Use a camera, video file or image sequence as the source.

[Download the desktop app and command-line tools](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [What’s new in v0.5.4](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.5.4)

![NBeeTV on macOS showing a received picture, the waterfall and recent pictures](docs/images/app-receiving.en.png)

A neural network converts each picture into values that are transmitted on OFDM carriers. The receiver reconstructs the picture with a matching model and displays the signal-to-noise ratio (SNR) and sync status alongside it, so you can compare picture quality with reception conditions.

## Download and install

Official releases include the image models and the RADE voice codecs. Choose the package for your operating system and processor. Use `arm64` for Apple silicon or Windows on Arm, and `x86_64` for Intel or AMD.

| Platform | Package name ends in | Getting started |
| --- | --- | --- |
| macOS 14 or later | `-macos-arm64-app.zip` or `-macos-x86_64-app.zip` | Unzip the Apple-notarized `NBTV.app` and drag it to Applications. |
| Windows 10/11 x64 or Windows 11 Arm64 | `-windows-x86_64.zip` or `-windows-arm64.zip` | Extract the whole ZIP first, then open the extracted `nbtv-gui.exe` (do not run it from inside the ZIP file). Keep the `models/` folder next to it. The package includes the command-line tools and FFmpeg. |
| Linux x86_64 or arm64 | `-linux-x86_64.tar.gz` or `-linux-arm64.tar.gz` | Extract and run `./nbtv-gui`. Keep the `models/` folder next to it. The GUI requires glibc 2.35 or later. Install FFmpeg to read and write video. |
| macOS 11 or later, command-line tools only | `-macos-arm64.tar.gz` or `-macos-x86_64.tar.gz` | Extract and run the tools in Terminal. |

If you’re upgrading from v0.3.1, download the new version manually once. Starting with v0.4.0, the desktop app offers to update when a new stable release is available. With your approval, it downloads the update, verifies its SHA-256 checksum and waits until the station is idle before restarting.

If the mode menu in the Windows or Linux desktop app will not open and reads “No modes available”, the `models/` folder is not next to the program. Extract the whole downloaded archive and start the app from the extracted folder.

## Your first reception and transmission

1. **Connect the radio audio.** Enter your callsign in Settings. Under **Audio**, choose the input device carrying audio from the radio and the output device feeding the radio. On macOS, grant microphone access the first time you receive. On HF, select upper sideband (USB) or the corresponding data mode. Open the filter to cover 352–2648 Hz and turn off speech compression and noise reduction. Set the transmit audio level low enough to keep the radio’s ALC from engaging.
2. **Receive a picture.** Choose an HF or FM mode under **Transmit and receive mode** in the main window. The app automatically identifies the sender’s mode within that group. Received pictures appear in the main view and under **Recent**.
3. **Set up push-to-talk (PTT).** If you use the radio’s VOX, choose the VOX option under **PTT control**. You can also use serial RTS or DTR, send CAT commands through Hamlib, or connect to an existing `rigctld` server. With CAT selected, click **Test CAT PTT** to key the transmitter briefly and confirm it returns to receive.
4. **Send a picture.** On the right, choose **Camera**, **Video file** or **Images** for an image sequence. Check the preview, then click **Start transmitting**. The app prepares the next picture in a sequence so the signal continues through each change. Use **Canvas** to add text that wraps to fit the picture, or **Scheduled TX** to set a transmission time.

To save selected pictures as an MP4, click **Select** under **Recent**, choose the pictures you want and export. The video follows reception order. The display and video export have separate settings for stamping each picture’s SNR and receive model name in the top-left corner.

You can also decode recordings inside the app. Drag an audio file recorded on your radio’s SD card or by a web SDR (WAV, FLAC, MP3 and so on) into the main window, or click **Decode Recording…** above the spectrum. The app searches all HF and FM modes and adds the decoded pictures to **Recent** with the times from the recording. With **Send voice too** on and the matching layout selected, it also decodes the voice, which you can save as a WAV file. Any sample rate works, including 8 and 12 kHz, without converting first.

## Choose a mode

**Transmit and receive mode** sets the transmit mode and the set of modes the receiver searches. **Choose HF to search modes 8–14, or FM to search modes 3–7 and 15.** Changing modes within a group preserves receiver sync. Switching between HF and FM starts a new search. The times below are for pictures sent without voice.

| Channel | Mode | Picture size | Time per picture | When to use it |
| --- | --- | --- | --- | --- |
| HF | 14 | 96×72 | 0.67 s | Fast updates from a camera or image sequence. |
| HF | 12 | 96×72 | 1.04 s | About one picture per second, with more detail than mode 14. |
| HF | 11, 13 | 96×72 | 2.72 s | Both take the same time on air. Mode 13 uses a larger network and needs more processing power to decode. |
| HF | **8** | **192×144** | **5.44 s** | Two groups per picture (2.72 s each). The first group gives the receiver a preview. |
| HF | **9** | **288×216** | **10.00 s** | Four groups per picture. The first group gives the receiver a preview. |
| HF | **10** | **288×216** | **10.88–29.92 s** | Choose 4–11 groups per picture at 2.72 s each. Each additional group refines the same picture. |
| FM | 3 | 96×72 | 0.67 s | Fast updates at the smaller picture size. |
| FM | 4 | 192×144 | 1.01 s | About one larger picture per second. This mode needs more processing power. |
| FM | 5, 6, 7 | 192×144 | 2.29, 2.88 and 4.43 s, respectively | Choose the speed for your station. The slower modes preserve more detail. |
| FM | 15 | 192×144 | 2.72 s | Includes pilot signals. The IC-705 recording below illustrates reception in this mode. |

Both stations need matching image models. In modes 8, 9 and 10 the receiver can reconstruct a picture from a subset of the groups. The number of groups received affects the detail you see.

## Send voice or video dialogue alongside pictures

Turn on **Send voice too** and select the same voice layout at both stations. To transmit dialogue, choose **Video file** as the picture source, then change **Voice source** from **Microphone** to **Video soundtrack**. When you switch the picture source to **Camera** or **Images**, **Voice source** goes back to **Microphone** automatically.

| Channel and layout | Voice source | Effect on pictures |
| --- | --- | --- |
| HF **Overlay V1** | Microphone or video soundtrack | The app sets voice power 2 dB below picture power. Pictures keep their original timing, and stations receiving pictures only can still decode them. |
| HF **Overlay V2** | Microphone or video soundtrack | The app sets voice power 4.5 dB below picture power in mode 11 and 3 dB below in other HF modes. In v0.4.0 the difference is 3 dB in all HF modes. Picture timing stays the same, and stations receiving pictures only can still decode them. |
| HF modes 8, 9 and 10 **HF Split V2** | Microphone or video soundtrack | RADE V2 voice occupies 360–1220 Hz and pictures occupy 1335–2611 Hz. Select the same mode and layout at both stations. The fine-tuned one-group options take 4.896, 4.608 and 4.896 s per picture respectively. The original models support 2 groups in mode 8, 4 in mode 9 and 4–11 in mode 10, and the receiver selects the model from the frame header. |
| HF modes 11–14 **HF Split V2** | Microphone or video soundtrack | Uses the standard 96×72 models with cross-frame merging; picture intervals are 4.896, 1.872, 4.896 and 1.200 s respectively. On macOS, received-video exports include an AAC track when decoded voice is available. |
| FM **Standard** or **Narrow** | Microphone or video soundtrack | RADE V2 voice and pictures occupy separate frequency bands. Each picture takes 1.5 times the listed duration with Standard, or 1.8 times with Narrow. |

Transmit and receive tests cover both 8 kHz and 16 kHz video soundtracks. The app attenuates the entire soundtrack by 5 dB after limiting. The transmit meter shows the encoder input peak, which is capped at −27 dBFS. At the receiver, the FARGAN vocoder reconstructs 16 kHz speech for dialogue. RADE V2 uses an experimental waveform, so use compatible versions at both stations. Under HF multipath fading, overlaying voice can reduce the number of picture groups received. The voice decoder can also miss an end-of-transmission marker or report it twice. [HF overlay tests and power comparison](docs/TECHNICAL.md#hf-voice-overlay)

## Simulation and on-air results

![Picture quality in three modes at four signal-to-noise ratios on a simulated HF channel](docs/images/reception.png)

The left column shows the source photo. The four columns to its right show simulated two-path fading at 20, 10, 5 and 0 dB SNR. The rows show modes 14, 12 and 11 from top to bottom. Each cell shows the median-quality picture among those received. As the signal weakens, fine detail blurs. The receiver can also lose sync and miss a picture.

**On-air recordings** cover two other cases. KiwiSDR receivers recorded modes 12, 13 and 14 on the 7 and 14 MHz HF bands. An IC-705 recorded mode 15 on 430.300 MHz FM-D for 35 minutes 30 seconds. The decoder recovered 285 pictures, 262 with valid headers. The total number transmitted during that recording is unknown. [Technical notes and comparison with the source video](docs/TECHNICAL.md)

## Try a picture on the command line

Open a terminal on macOS or Linux and run this example from the extracted command-line tools directory. It downloads the project’s 96×72 test picture, sends it three times in mode 14, applies reproducible HF multipath fading and writes the decoded PPM pictures to `received/`. You can run the whole example without a radio.

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.5.4/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

You should receive three pictures, each with the callsign N0CALL. You can also give `nbtv-rx` your own 12 or 48 kHz WAV recording. Use `nbtv-sim` to measure reception rate and picture quality over multiple runs, or `nbtv-learned` to test the image models alone. Use `nbtv-voice` and `nbtv-duplex` to encode, decode and mix voice using files. For HF overlays on the command line, adjust the relative voice power with the `--voice-gain` option of `nbtv-duplex mux`.

If your radio records 8 kHz WAV files, as the IC-705 does, convert the recording to 12 kHz with `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav` and pass `radio-12k.wav` to `nbtv-rx`.

## Build and documentation

The core uses C++20 and requires CMake 3.20 or later. From the repository root, build the command-line tools and run the tests with these commands.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

To build the desktop app, enable `NBTV_BUILD_MACOS_APP` on macOS or `NBTV_BUILD_DESKTOP_APP` on Windows and Linux. Add `-DNBTV_VOICE=ON` when configuring CMake to include voice support.

- [macOS operation and build guide](apps/macos/README.md) · [Windows and Linux operation and build guide](apps/desktop/README.md)
- [OFDM, channel simulation and on-air measurements](docs/TECHNICAL.md) · [Image models, training and weights](tools/learned/README.md)
- Upload a radio recording to claim a digitally signed reception card from [station BX4ACP](https://nbeetv.yakumo.tw). [Host a reception card site for your own station](apps/web/README.md)

The code is licensed under the [GNU GPL version 3](LICENSE). The image models were trained on COCO photographs, whose licenses vary by photographer. The voice module uses rade_c and Opus under their respective [third-party licenses](voice/LICENSES/README.md).
