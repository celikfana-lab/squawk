#ifndef SQ_AUDIO_H
#define SQ_AUDIO_H

#include "squawk.h"

typedef struct sq_audio sq_audio;

/* device == NULL -> default device. Streams are 48 kHz mono float32. */
sq_audio *sq_audio_capture_open(const char *device, const char *app_name,
                                const char *stream_name);
sq_audio *sq_audio_playback_open(const char *device, const char *app_name,
                                 const char *stream_name);
void      sq_audio_close(sq_audio *a);

/* frames of 48 kHz mono float32; returns frames or <0 on error */
long sq_audio_read(sq_audio *a, float *pcm, size_t frames);
long sq_audio_write(sq_audio *a, const float *pcm, size_t frames);
int  sq_audio_drain(sq_audio *a);

/* Virtual audio devices via pactl (PipeWire/Pulse).
 * sq_virtual_create makes:
 *   <sink_name>            : null sink (apps can play into it; monitor = what they played)
 *   <source_name>          : remap-source of that sink's monitor (apps can use as a mic)
 * Idempotent: unloads leftovers from a previous run first. Returns 0 on success. */
int sq_virtual_create(const char *sink_name, const char *source_name);
int sq_virtual_destroy(const char *sink_name, const char *source_name);
int sq_virtual_set_default(const char *sink_name, const char *source_name);

#endif /* SQ_AUDIO_H */
