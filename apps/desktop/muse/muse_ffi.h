#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MuseBackend MuseBackend;
enum MuseEvent {
    MUSE_NONE = 0,
    MUSE_UNPAIRED = 1,     // inspect or unpair, no consent
    MUSE_PAIRED = 2,       // inspected or just paired, consent recorded
    MUSE_ACCEPTED = 3,     // accepted for this session, not paired yet
    MUSE_ADVERTISING = 4,  // name in out_device
    MUSE_CONNECTED = 5,
    MUSE_DEVICE_INFO = 6,
    MUSE_HANDSHAKE = 7,
    MUSE_APPROVAL = 8,     // call approve or cancel
    MUSE_ALLOWED = 9,
    MUSE_VERIFYING = 10,
    MUSE_SENT = 11,
    MUSE_REVIEW = 12,      // stored pairing requires new disclosure
    MUSE_ERR_BLUETOOTH = -1,
    MUSE_ERR_PAIRING = -2,
    MUSE_ERR_TIMEOUT = -3,
    MUSE_ERR_TOKEN = -4,
    MUSE_ERR_CREDENTIALS = -5,
    MUSE_ERR_NETWORK = -6,
    MUSE_ERR_SERVER = -7,
    MUSE_ERR_REJECTED = -8,
    MUSE_ERR_UNCERTAIN = -9,
    MUSE_ERR_STORAGE = -10,
    MUSE_ERR_CANCELLED = -11,
    MUSE_ERR_SLEEPING = -12,
};

// All calls from the GUI thread. Input buffers are copied before return.
MuseBackend* muse_create(void);
void muse_destroy(MuseBackend*);
void muse_inspect(MuseBackend*);
void muse_accept(MuseBackend*);
void muse_pair(MuseBackend*, const char* token);
void muse_approve(MuseBackend*);
void muse_cancel(MuseBackend*);
void muse_unpair(MuseBackend*);
void muse_send(MuseBackend*, const char* message, const uint8_t* png, size_t png_size);
// Drain local events only. Device text is set on PAIRED, REVIEW, ADVERTISING.
// out_tag is null or a 65-byte buffer. PAIRED and REVIEW identify the same
// pairing across credential refreshes without disclosing the session UUID.
int muse_poll(MuseBackend*, char* out_device, size_t capacity, char out_tag[65]);

#ifdef __cplusplus
}
#endif
