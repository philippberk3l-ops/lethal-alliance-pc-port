/* bridge.cpp - plain C names for the ATRAC3plus decoder, for mpeg.c (written for this port) */
#include "at3_decoders.h"

extern "C" {
void *la_at3p_open(int channels, int block_align) { int ba = block_align; return atrac3p_alloc(channels, &ba); }
void la_at3p_close(void *ctx) { if (ctx) atrac3p_free((ATRAC3PContext *)ctx); }
void la_at3p_reset(void *ctx) { if (ctx) atrac3p_flush_buffers((ATRAC3PContext *)ctx); }
/* one frame to float samples, one array per channel; returns the samples made, or < 0 */
int la_at3p_decode(void *ctx, const unsigned char *frame, int size, float *left, float *right)
{
    float *out[2] = {left, right};
    int n = 0;
    int r = atrac3p_decode_frame((ATRAC3PContext *)ctx, out, &n, frame, size);
    return r < 0 ? r : n;
}
}
