# NBeeTV SSB interoperability

**Use upper sideband (USB) for both transmit and receive on every band, including 160, 80 and 40 metres.** This convention applies to NBeeTV pictures, pictures with voice and NBeeTV voice-only sessions over SSB. FM and other applications’ independent voice modes are outside its scope.

## Radio and CAT settings

- Set both stations to the same USB dial frequency. USB-D, DATA-U, DIGU and PKTUSB are upper-sideband data modes. A USB audio connection alone does not select a sideband.
- When an application controls the radio mode, select the upper sideband for NBeeTV regardless of frequency. Check the actual mode after a band change or a preset recall. If the controller can only use the usual voice sideband for each band, allow frequency changes only and select USB on the radio.
- Pass the modem audio through without spectral inversion. For picture reception, allow at least 352–2648 Hz through the audio filters. Match the picture and voice settings at both stations.

## Frequencies and QSY

Use the radio’s **USB dial frequency** (the suppressed carrier) for announcements, presets and QSY. For a modem tone at frequency `f_audio`, the RF frequency is `f_dial + f_audio`. An SDR using a signal centre frequency internally must account for its own tuning offset before displaying or exchanging the dial frequency.

For example, a dial reading of 7,128,005 Hz is announced as **7128.005 kHz USB**. Enter `7128.005` in NBeeTV’s QSY field. The existing `NBTV_TAG_QSY` field carries `frequency_hz = 7128005`. A 1,500 Hz tone appears at 7,129,505 Hz on the RF spectrum. Keep that offset out of the QSY value.

QSY is advisory. It carries no sideband flag and does not retune the other station. A receiver must select the correct sideband before it can decode a tag.

## Quick interoperability check

1. With radio transmission disabled, select NBeeTV and recall a 40 m preset. Check the radio or CAT readback for USB or its upper-sideband data equivalent. Repeat on 20 m and return to 40 m.
2. In an offline SDR loopback, inject a 1,500 Hz tone and check that it appears 1,500 Hz **above** the USB dial. Check that 500 Hz and 2,500 Hz tones return in the same order.
3. Send a known NBeeTV test waveform through the loopback. Verify the picture and callsign, then check the QSY value if both applications support contact tags.

This convention requires no changes to the on-air format, image models or RADE codec. See [the C API](https://github.com/pepefrog1234/NBeeTv/blob/main/core/include/nbtv/nbtv.h) and [technical notes](https://github.com/pepefrog1234/NBeeTv/blob/main/docs/TECHNICAL.md).
