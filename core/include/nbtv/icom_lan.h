#ifndef NBTV_ICOM_LAN_H
#define NBTV_ICOM_LAN_H

#ifdef __cplusplus
extern "C" {
#endif

typedef enum nbtv_icom_lan_status {
    NBTV_ICOM_OK,
    NBTV_ICOM_INVALID,
    NBTV_ICOM_TIMEOUT,
    NBTV_ICOM_AUTH,
    NBTV_ICOM_MODEL_MISMATCH,
    NBTV_ICOM_MODE_UNCONFIRMED,
    NBTV_ICOM_CANCELLED,
    NBTV_ICOM_PROTOCOL_ERROR
} nbtv_icom_lan_status;

int nbtv_icom_lan_supported(int model);

/* Authenticates to the selected radio for one operation, then closes the session.
   model is the catalog ID. change_mode=0 only queries, 1 requests USB-D and
   verifies it. Credentials and the optional cancellation context are borrowed
   for this call. The callback must be thread-safe and return nonzero to cancel. */
nbtv_icom_lan_status nbtv_icom_lan_run(const char *host, int port, const char *username,
                                      const char *password, int model, int change_mode,
                                      int (*should_cancel)(void *), void *context,
                                      double *frequency_hz);

#ifdef __cplusplus
}
#endif
#endif
