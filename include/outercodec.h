#ifndef SQ_OUTERCODEC_H
#define SQ_OUTERCODEC_H

#include "squawk.h"

/*
 * Test-only simulator of the far side voice codec (Discord/phone Opus).
 * Used by `squawk sim --outer-kbps` to prove the chain survives real damage.
 */
typedef struct sq_outer sq_outer;

sq_outer *sq_outer_create(int kbps);
void      sq_outer_destroy(sq_outer *o);

/* in/out: SQ_FRAME samples. Returns SQ_FRAME or <0. */
int sq_outer_process(sq_outer *o, const float in[SQ_FRAME], float out[SQ_FRAME]);

#endif /* SQ_OUTERCODEC_H */
