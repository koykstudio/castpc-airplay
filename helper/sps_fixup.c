/**
 *  castpc-airplay: H.264 SPS fix-up for low-latency decoding.
 *  Copyright (C) 2026  Koyk Studio. GPL-3.0-or-later (see LICENSE).
 *
 *  Windows' H.264 decoder (Media Foundation) holds back up to 4 frames (67 ms at 60 fps) when the SPS doesn't
 *  promise "no reordering", even in low-latency mode; Apple's VideoToolbox streams carry no such promise. Mirroring
 *  streams have no B-frames, so we rewrite each SPS to say so: VUI bitstream_restriction with
 *  max_num_reorder_frames = 0 and max_dec_frame_buffering = 1. Everything else is copied bit for bit.
 */
#include <stdint.h>
#include <string.h>
#include "sps_fixup.h"

typedef struct { const uint8_t *b; size_t n, p; int err; } rd_t;
typedef struct { uint8_t *b; size_t cap, p; int err; } wr_t;

static uint32_t rbit(rd_t *r) {
    if (r->p >= r->n * 8) { r->err = 1; return 0; }
    uint32_t v = (r->b[r->p >> 3] >> (7 - (r->p & 7))) & 1; r->p++; return v;
}
static uint32_t ru(rd_t *r, int n) { uint32_t v = 0; while (n--) v = (v << 1) | rbit(r); return v; }
static uint32_t rue(rd_t *r) { int z = 0; while (!rbit(r) && !r->err && z < 32) z++; return z >= 32 ? (r->err = 1, 0) : ((1u << z) - 1 + ru(r, z)); }
static void wbit(wr_t *w, uint32_t v) {
    if (w->p >= w->cap * 8) { w->err = 1; return; }
    if (v) w->b[w->p >> 3] |= (uint8_t) (0x80 >> (w->p & 7)); else w->b[w->p >> 3] &= (uint8_t) ~(0x80 >> (w->p & 7));
    w->p++;
}
static void wu(wr_t *w, int n, uint32_t v) { while (n--) wbit(w, (v >> n) & 1); }
static void wue(wr_t *w, uint32_t v) { v++; int n = 0; while ((v >> n) > 1) n++; wu(w, n, 0); wu(w, n + 1, v); }
static uint32_t cu(rd_t *r, wr_t *w, int n) { uint32_t v = ru(r, n); wu(w, n, v); return v; }
static uint32_t cue(rd_t *r, wr_t *w) { uint32_t v = rue(r); wue(w, v); return v; }

static void copy_hrd(rd_t *r, wr_t *w) {
    uint32_t cnt = cue(r, w); cu(r, w, 4); cu(r, w, 4);
    for (uint32_t i = 0; i <= cnt && !r->err && i < 32; i++) { cue(r, w); cue(r, w); cu(r, w, 1); }
    cu(r, w, 5); cu(r, w, 5); cu(r, w, 5); cu(r, w, 5);
}
static void copy_scaling_list(rd_t *r, wr_t *w, int size) {
    int last = 8, next = 8;
    for (int j = 0; j < size; j++) {
        if (next) { uint32_t k = cue(r, w); int32_t d = (k & 1) ? (int32_t) ((k + 1) / 2) : -(int32_t) (k / 2); next = (last + d + 256) % 256; }
        last = next ? next : last;
    }
}

static size_t unescape(const uint8_t *in, size_t n, uint8_t *out) {
    size_t o = 0; int z = 0;
    for (size_t i = 0; i < n; i++) { if (z >= 2 && in[i] == 3) { z = 0; continue; } out[o++] = in[i]; z = in[i] ? 0 : z + 1; }
    return o;
}
static size_t escape(const uint8_t *in, size_t n, uint8_t *out) {
    size_t o = 0; int z = 0;
    for (size_t i = 0; i < n; i++) { if (z >= 2 && in[i] <= 3) { out[o++] = 3; z = 0; } out[o++] = in[i]; z = in[i] ? 0 : z + 1; }
    return o;
}

/* nal: one SPS NAL unit without start code (header byte first). Writes the new NAL to out; returns its size,
   or 0 when the SPS is left as it is (not understood, or it already says no reordering). */
size_t sps_fixup(const uint8_t *nal, size_t n, uint8_t *out, size_t cap) {
    uint8_t rbsp[512], wb[600];
    if (n < 4 || n > sizeof(rbsp) || (nal[0] & 0x1f) != 7 || cap < sizeof(wb) + 64) return 0;
    rd_t r = { rbsp, unescape(nal + 1, n - 1, rbsp), 0, 0 };
    wr_t w = { wb, sizeof(wb), 0, 0 };
    memset(wb, 0, sizeof(wb));
    uint32_t prof = cu(&r, &w, 8); cu(&r, &w, 8); cu(&r, &w, 8); cue(&r, &w);
    if (prof == 100 || prof == 110 || prof == 122 || prof == 244 || prof == 44 || prof == 83 || prof == 86 ||
        prof == 118 || prof == 128 || prof == 138 || prof == 139 || prof == 134 || prof == 135) {
        uint32_t cf = cue(&r, &w); if (cf == 3) cu(&r, &w, 1);
        cue(&r, &w); cue(&r, &w); cu(&r, &w, 1);
        if (cu(&r, &w, 1)) for (int i = 0; i < (cf != 3 ? 8 : 12); i++) if (cu(&r, &w, 1)) copy_scaling_list(&r, &w, i < 6 ? 16 : 64);
    }
    cue(&r, &w);
    uint32_t poc = cue(&r, &w);
    if (poc == 0) cue(&r, &w);
    else if (poc == 1) { cu(&r, &w, 1); cue(&r, &w); cue(&r, &w); uint32_t k = cue(&r, &w); for (uint32_t i = 0; i < k && i < 256; i++) cue(&r, &w); }
    cue(&r, &w); cu(&r, &w, 1); cue(&r, &w); cue(&r, &w);
    if (!cu(&r, &w, 1)) cu(&r, &w, 1);
    cu(&r, &w, 1);
    if (cu(&r, &w, 1)) { cue(&r, &w); cue(&r, &w); cue(&r, &w); cue(&r, &w); }
    uint32_t vui = ru(&r, 1); wu(&w, 1, 1);
    if (vui) {
        if (cu(&r, &w, 1)) { if (cu(&r, &w, 8) == 255) { cu(&r, &w, 16); cu(&r, &w, 16); } }
        if (cu(&r, &w, 1)) cu(&r, &w, 1);
        if (cu(&r, &w, 1)) { cu(&r, &w, 3); cu(&r, &w, 1); if (cu(&r, &w, 1)) { cu(&r, &w, 8); cu(&r, &w, 8); cu(&r, &w, 8); } }
        if (cu(&r, &w, 1)) { cue(&r, &w); cue(&r, &w); }
        if (cu(&r, &w, 1)) { cu(&r, &w, 32); cu(&r, &w, 32); cu(&r, &w, 1); }
        uint32_t nal_hrd = cu(&r, &w, 1); if (nal_hrd) copy_hrd(&r, &w);
        uint32_t vcl_hrd = cu(&r, &w, 1); if (vcl_hrd) copy_hrd(&r, &w);
        if (nal_hrd || vcl_hrd) cu(&r, &w, 1);
        cu(&r, &w, 1);
        if (ru(&r, 1)) {   /* has bitstream_restriction already */
            uint32_t mv = ru(&r, 1), a = rue(&r), b = rue(&r), c = rue(&r), d = rue(&r), reorder = rue(&r), dpb = rue(&r);
            if (r.err) return 0;
            if (reorder == 0) return 0;
            wu(&w, 1, 1); wu(&w, 1, mv); wue(&w, a); wue(&w, b); wue(&w, c); wue(&w, d); wue(&w, 0); wue(&w, dpb ? dpb : 1);
            goto done;
        }
    } else {
        wu(&w, 1, 0); wu(&w, 1, 0); wu(&w, 1, 0); wu(&w, 1, 0);   /* aspect, overscan, signal type, chroma loc */
        wu(&w, 1, 0); wu(&w, 1, 0); wu(&w, 1, 0); wu(&w, 1, 0);   /* timing, nal hrd, vcl hrd, pic_struct */
    }
    wu(&w, 1, 1); wu(&w, 1, 1); wue(&w, 2); wue(&w, 1); wue(&w, 16); wue(&w, 16); wue(&w, 0); wue(&w, 1);
done:
    if (r.err || w.err) return 0;
    wu(&w, 1, 1);                                     /* rbsp_stop_one_bit, then zero padding */
    size_t len = (w.p + 7) / 8;
    out[0] = nal[0];
    return 1 + escape(wb, len, out + 1);
}
