#ifndef SQ_LIVE_H
#define SQ_LIVE_H

#include "squawk.h"

/*
 * Live audio bridge: four 48 kHz mono float32 PulseAudio streams.
 *
 *   mic       plaintext capture      (real microphone, or the call app's output)
 *   speaker   plaintext playback     (real speakers, or a recording sink)
 *   call_out  ciphertext playback    (what the call app hears as "your mic")
 *   call_in   ciphertext capture     (what the call app says)
 *
 * Any device name may be NULL to use the default device.  A monitor source
 * such as "squawk_sink.monitor" is a valid capture device.
 *
 * Reads block until the requested number of frames is available (the server
 * delivers silence continuously, so a live stream never stalls).  Writes are
 * buffered by the server; drain() waits for playback to finish.
 */
typedef struct sq_live sq_live;

typedef struct {
    const char *mic;
    const char *speaker;
    const char *call_out;
    const char *call_in;
} sq_live_config;

sq_live *sq_live_open(const sq_live_config *cfg);
void     sq_live_close(sq_live *l);

/* return frames transferred, or <0 on error */
long sq_live_read_mic(sq_live *l, float *pcm, size_t frames);
long sq_live_read_call(sq_live *l, float *pcm, size_t frames);
long sq_live_write_call(sq_live *l, const float *pcm, size_t frames);
long sq_live_write_speaker(sq_live *l, const float *pcm, size_t frames);
int  sq_live_drain(sq_live *l);

#endif /* SQ_LIVE_H */
