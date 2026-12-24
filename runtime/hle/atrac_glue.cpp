// C interface to the FFmpeg-derived ATRAC3/ATRAC3+ decoders (third_party/at3_standalone).
#include "at3_decoders.h"

#include <string.h>

extern "C" {

struct AtracDecoder {
    ATRAC3PContext *p;
    ATRAC3Context *a3;
};

AtracDecoder *atrac_dec_new(int plus, int channels, int block_align, const uint8_t *extra, int extra_size) {
    AtracDecoder *d = new AtracDecoder{nullptr, nullptr};
    int ba = block_align;
    if (plus) d->p = atrac3p_alloc(channels, &ba);
    else d->a3 = atrac3_alloc(channels, &ba, extra, extra_size);
    if (!d->p && !d->a3) {
        delete d;
        return nullptr;
    }
    return d;
}

void atrac_dec_free(AtracDecoder *d) {
    if (!d) return;
    if (d->p) atrac3p_free(d->p);
    if (d->a3) atrac3_free(d->a3);
    delete d;
}

void atrac_dec_flush(AtracDecoder *d) {
    if (d->p) atrac3p_flush_buffers(d->p);
    if (d->a3) atrac3_flush_buffers(d->a3);
}

// Decode one frame into planar float; returns samples per channel (<= 0 on error).
int atrac_dec_frame(AtracDecoder *d, const uint8_t *buf, int size, float *left, float *right) {
    // The bit reader may load whole words past the frame end; keep a zeroed tail so
    // the overread never crosses into an unmapped page (seen on Android for the
    // last frame of a voice clip).
    static uint8_t padded[1 << 16];
    if (size < 0 || size > (int)sizeof padded - 4096) return -1;
    memcpy(padded, buf, (size_t)size);
    memset(padded + size, 0, 4096);
    float *out[2] = {left, right};
    int n = 0;
    int r = d->p ? atrac3p_decode_frame(d->p, out, &n, padded, size) : atrac3_decode_frame(d->a3, out, &n, padded, size);
    return r < 0 ? r : n;
}
}
