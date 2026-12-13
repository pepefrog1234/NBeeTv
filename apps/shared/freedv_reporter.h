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

// No connection until explicitly activated with a valid station and dial frequency.
// update() returns immediately. Only the background worker touches the network.
nbtv_reporter* nbtv_reporter_create(void);
void nbtv_reporter_destroy(nbtv_reporter* reporter);
int nbtv_reporter_validate(const char* callsign, const char* grid, int64_t hz);
int nbtv_reporter_update(nbtv_reporter* reporter, int active, const char* callsign, const char* grid,
                         int64_t hz, int transmitting);
void nbtv_reporter_rx(nbtv_reporter* reporter, const char* callsign, double snr_db);

// Public station status, separate from chat and RX spots. Only committed text
// should be passed here. UTF-8, single line, counted in Unicode scalar values.
enum { NBTV_REPORTER_MESSAGE_MAX = 80 };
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
} nbtv_spot;
nbtv_spots* nbtv_spots_create(void);
void nbtv_spots_destroy(nbtv_spots* viewer);
void nbtv_spots_set_open(nbtv_spots* viewer, int open);
// Returns NBTV_REPORTER_OFF/CONNECTING/ONLINE/RETRY/REFUSED. The array and strings
// remain valid until the next snapshot or destruction. Only NBeeTV TX modes appear.
int nbtv_spots_snapshot(nbtv_spots* viewer, const nbtv_spot** rows, int* count);
// Recheck before initiating CAT and again after the async capability read.
int nbtv_spots_current(nbtv_spots* viewer, uint64_t id, int64_t hz);

#ifdef __cplusplus
}
#endif
