#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct nbtv_reporter nbtv_reporter;
enum {
    NBTV_REPORTER_OFF = 0,
    NBTV_REPORTER_CALLSIGN = 1,
    NBTV_REPORTER_GRID = 2,
    NBTV_REPORTER_FREQUENCY = 3,
    NBTV_REPORTER_CONNECTING = 4,
    NBTV_REPORTER_ONLINE = 5,
    NBTV_REPORTER_RETRY = 6,
    NBTV_REPORTER_REFUSED = 7
};

enum {
    NBTV_REPORTER_MODE_NBEETV = 0, // mode="RADEV2", containing_mode="NBeeTV" -> "RADEV2 (NBeeTV)"
    NBTV_REPORTER_MODE_RADEV2 = 1, // mode="RADEV2" (no containing_mode)
    NBTV_REPORTER_MODE_RADEV1 = 2, // mode="RADEV1" (no containing_mode)
    NBTV_REPORTER_MODE_NORA_V1 = 3,
    NBTV_REPORTER_MODE_NORA_V2 = 4,
    NBTV_REPORTER_MODE_MONDRIAN = 5
};

// No connection until explicitly activated with a valid station and dial frequency.
// update() returns immediately. Only the background worker touches the network.
nbtv_reporter* nbtv_reporter_create(void);
// Independent, opt-in write-only HamDV map connection. Reuse update/destroy
// with a pure voice mode. This handle never sends FreeDV status messages.
nbtv_reporter* nbtv_hamdv_create(void);
void nbtv_reporter_destroy(nbtv_reporter* reporter);
int nbtv_reporter_validate(const char* callsign, const char* grid, int64_t hz);
const char* nbtv_reporter_mode_label(int mode);
int nbtv_reporter_update(nbtv_reporter* reporter, int active, const char* callsign, const char* grid,
                         int64_t hz, int mode, int transmitting);
void nbtv_reporter_rx(nbtv_reporter* reporter, const char* callsign, double snr_db);
// Pure FreeDV RADE V2 / V1 have no containing_mode and no picture header callsign.
void nbtv_reporter_rx_radev2(nbtv_reporter* reporter, double snr_db);
void nbtv_reporter_rx_radev1(nbtv_reporter* reporter, double snr_db);
// A confirmed live reception only. Use "" until the remote callsign is decoded.
void nbtv_hamdv_rx(nbtv_reporter* reporter, const char* callsign, int mode, double snr_db);

// Public station status, separate from chat and RX spots. Only committed text
// should be passed here. UTF-8, single line, counted in Unicode scalar values.
enum { NBTV_REPORTER_MESSAGE_MAX = 80 };
// Initial message for a new app session. Clearing it stays effective until restart.
const char* nbtv_reporter_default_message(void);
int nbtv_reporter_message_valid(const char* message);
// An empty string clears the message. Setting it never activates reporting.
void nbtv_reporter_set_message(nbtv_reporter* reporter, const char* message);

// Anonymous, read-only station list. No callsign, RX/TX reports or chat login.
// On the UI thread create one viewer, activate it only while the window is open.
typedef struct nbtv_spots nbtv_spots;
typedef struct nbtv_spot {
    uint64_t id;   // Stable per connection, never reused across reconnects.
    int64_t hz;    // Zero when unavailable. Never tune to a missing frequency.
    int transmitting;
    const char* callsign;
    const char* grid;
    const char* message;
    int receiving; // A recent RX report, not just an idle transmitter.
    int related;   // Recent RX on our dial frequency during this transmission.
    int has_snr;   // Zero dB is valid. HamDV retains the last SNR for five minutes.
    double snr_db; // Voice SNR measured by this remote receiver.
    const char* mode;  // HamDV display name, e.g. "NORA V2". Empty when unknown.
    const char* heard; // HamDV callsign heard in the last five minutes, if reported.
} nbtv_spot;
nbtv_spots* nbtv_spots_create(void);
// Separate, read-only public station list. This never logs in as a reporting station.
nbtv_spots* nbtv_hamdv_spots_create(void);
void nbtv_spots_destroy(nbtv_spots* viewer);
void nbtv_spots_set_open(nbtv_spots* viewer, int open);
// Local display context only. Never sent to the server. Supply zero for unknown Hz.
void nbtv_spots_set_local(nbtv_spots* viewer, int transmitting, int64_t hz, const char* callsign);
// Returns NBTV_REPORTER_OFF/CONNECTING/ONLINE/RETRY/REFUSED. The array and strings
// remain valid until the next snapshot or destruction. FreeDV Spots lists NBeeTV
// stations only. The HamDV viewer lists all modes on the public map.
int nbtv_spots_snapshot(nbtv_spots* viewer, const nbtv_spot** rows, int* count);
// Recheck before initiating CAT and again after the async capability read.
int nbtv_spots_current(nbtv_spots* viewer, uint64_t id, int64_t hz);

#ifdef __cplusplus
}
#endif
