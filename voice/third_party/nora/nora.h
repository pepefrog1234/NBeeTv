/* NORA, Narrow OFDM Radio Autoencoder: neural digital voice for HF radio, 29 carriers on 800 to 2200 Hz.
 * Plain C99, no dependencies beyond libm. MIT license.
 *
 * Speech is 16 kHz mono float in +-1. Modem audio is 8 kHz mono float: feed
 * it to (or take it from) an SSB radio with a filter of 1.7 kHz or more around 1500 Hz.
 */
#ifndef NORA_H
#define NORA_H

#ifdef __cplusplus
extern "C" {
#endif

#define NORA_SPEECH_RATE 16000
#define NORA_MODEM_RATE 8000
#define NORA_SPEECH_FRAME 480 /* speech samples per data symbol (30 ms) */

typedef struct nora nora_t;

/* Load weights/nora.bin. NULL on failure, also for a weights file of Mondrian. */
nora_t *nora_open(const char *weights_path);
void nora_close(nora_t *m);

/* ---- transmit ---- */
/* Station ID sent on the slow data channel; NULL or "" sends idle bits.
 * Returns 0, or -1 if the callsign cannot be packed. */
int nora_tx_set_id(nora_t *m, const char *callsign, const char *grid);
/* Start a new transmission (resets encoder and framing). */
void nora_tx_reset(nora_t *m);
/* Feed speech, get modem audio. Any n; out needs room for n/2 + 1024
 * samples. Returns the number of modem samples written. */
int nora_tx(nora_t *m, const float *speech, int n, float *out);
/* End the transmission: flushes the last frame and the closing pilot.
 * Also sends the end marker that mutes receivers at once.
 * out needs room for 2048 samples. */
int nora_tx_end(nora_t *m, float *out);

/* ---- receive ---- */
typedef struct {
    int sync;          /* 1 while locked to a signal */
    float snr_db;      /* estimated SNR in 3 kHz */
    float freq_offset; /* Hz */
    char callsign[12]; /* last decoded station ID, "" if none */
    char grid[8];
    int overs_ended;  /* NBeeTV: number of confirmed end markers since rx_reset */
} nora_status_t;

void nora_rx_reset(nora_t *m);
/* Feed modem audio, get speech. Any n. Returns the number of speech samples
 * written (0 while unlocked). Speech normally comes 1920 samples at a time,
 * but at the moment of lock the receiver decodes everything it had buffered
 * while searching, up to ten frames in one call: out needs room for
 * NORA_RX_MAX_OUT(n) samples. */
#define NORA_RX_MAX_OUT(n) (2 * (n) + 19200)
int nora_rx(nora_t *m, const float *modem, int n, float *out);
void nora_rx_status(const nora_t *m, nora_status_t *st);

/* For a constellation display: the equalized symbols of the last frame
 * (NORA_SCOPE_POINTS I/Q pairs, 4 symbols x 29 carriers) and the SNR of
 * each of the 29 carriers in dB. Either pointer may be NULL. Returns the
 * number of points, 0 while unlocked. Costs nothing extra. */
#define NORA_SCOPE_POINTS 116
#define NORA_CARRIERS 29
int nora_rx_scope(const nora_t *m, float *iq, float *carrier_snr_db);

/* The pilots with their chirp taken off, two views for a display.
 * nora_rx_impulse: while locked, the channel's impulse response as the
 * latest pilot saw it: power at NORA_IMPULSE_POINTS delays, 0.125 ms
 * apart, from -1.5 ms to +6.375 ms around the receiver's timing. A single
 * path is one spike; multipath shows as more. Returns the number of points,
 * 0 while unlocked.
 * nora_rx_search: what the last search for a signal saw: the pilot
 * correlation across one 240 ms frame pair, in NORA_SEARCH_POINTS bins of
 * 1 ms, as a ratio to its mean (a lock needs a spike of about
 * NORA_SEARCH_THRESHOLD). Searches run only while unlocked. Returns the
 * number of searches made so far, so a caller can tell when it is new. */
#define NORA_IMPULSE_POINTS 64
#define NORA_SEARCH_POINTS 240
#define NORA_SEARCH_THRESHOLD 5.0f
int nora_rx_impulse(const nora_t *m, float *power);
long nora_rx_search(const nora_t *m, float *ratio);

/* For a data display: the newest soft bits of the 25 bit/s slow data channel
 * as received, before any decoding, oldest first (positive = 0, negative =
 * 1, size = confidence). Copies up to n of them (at most
 * NORA_DATA_HIST) and returns the number of bits received since the
 * receiver was reset, so a caller can tell how many are new. */
#define NORA_DATA_HIST 48
long nora_rx_data(const nora_t *m, float *soft, int n);

/* ---- for tests: the network halves on their own ---- */
/* One 480-sample speech frame -> 26 complex voice symbols (52 floats). */
void nora_encode_frame(nora_t *m, const float *speech480, float *sym52);
/* 26 equalized symbols (52 floats) + 26 log10-SNR values -> speech.
 * Returns samples written to out (0 or 480). */
int nora_decode_frame(nora_t *m, const float *sym52, const float *csi26, float *out);
/* For tests: on = 0 turns off the random phases of the noise part, which makes
 * the decoder repeatable. A receiver reset turns them back on. */
void nora_decoder_noise(nora_t *m, int on);

#ifdef __cplusplus
}
#endif
#endif
