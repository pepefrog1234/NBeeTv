#pragma once
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct nbtv_signal_recorder nbtv_signal_recorder;
enum {
    NBTV_SIGNAL_IDLE = 0, NBTV_SIGNAL_RECORDING = 1, NBTV_SIGNAL_FINISHING = 2, NBTV_SIGNAL_SAVED = 3,
    NBTV_SIGNAL_SAVED_OVERRUN = 4, NBTV_SIGNAL_SAVED_LIMIT = 5,
    NBTV_SIGNAL_NO_SAMPLES = -1, NBTV_SIGNAL_IO = -2, NBTV_SIGNAL_OVERRUN = -3, NBTV_SIGNAL_SIZE = -4
};
/* Control calls use a single owner thread. push has one producer per recorder
   and never performs file I/O, allocates, or waits for the writer. */
nbtv_signal_recorder* nbtv_signal_create(void);
void nbtv_signal_destroy(nbtv_signal_recorder*);
int nbtv_signal_start(nbtv_signal_recorder*, const char* utf8_path);
void nbtv_signal_push(nbtv_signal_recorder*, const float*, size_t count);
void nbtv_signal_stop(nbtv_signal_recorder*);
/* Finish and join the worker on the owner thread, e.g. on application exit. */
int nbtv_signal_finish(nbtv_signal_recorder*);
/* After stopping a device, finish the take if any samples have arrived.
   A recording armed before transmission stays armed until TX actually starts. */
void nbtv_signal_end_stream(nbtv_signal_recorder*);
int nbtv_signal_state(const nbtv_signal_recorder*);
#ifdef __cplusplus
}
#endif
