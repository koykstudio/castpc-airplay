/**
 *  castpc-airplay: the AirPlay receiver helper of Cast to PC.
 *  Copyright (C) 2026  Koyk Studio. Based on UxPlay (https://github.com/FDH2/UxPlay).
 *
 *  This program is free software: you can redistribute it and/or modify it under the terms of the
 *  GNU General Public License as published by the Free Software Foundation, either version 3 of the
 *  License, or (at your option) any later version. See LICENSE.
 *
 *  It does the AirPlay protocol, pairing, FairPlay and decryption (UxPlay's lib/), and hands the
 *  still-encoded streams to whoever reads its output: H.264/H.265 (Annex B) video, AAC-ELD / AAC-LC /
 *  ALAC audio frames, and events. No GStreamer, no decoding here: the reader decodes them.
 *
 *  Output: a named pipe \\.\pipe\<name> (--pipe; one reader at a time) and/or files in a folder (--dump).
 *  Every message: 'C','P','A',kind (4 bytes), u32 payload length, u64 time in ns (little endian), payload.
 *    kind 'V' video: payload = 1 byte codec (4 = H.264, 5 = H.265), then NAL units in Annex B form.
 *         The time is the sender's capture time moved onto this PC's clock.
 *    kind 'A' audio: payload = 1 byte ct (2 ALAC, 4 AAC-LC, 8 AAC-ELD), then one compressed frame.
 *    kind 'P' pcm (with --pcm): payload = 16-bit stereo 44.1 kHz interleaved samples, decoded here (FFmpeg's LGPL
 *         AAC/ALAC decoders: Windows' own AAC decoder refuses AAC-ELD, the mirroring audio).
 *    kind 'E' event: payload = one UTF-8 line, e.g. "connect 192.168.4.20 name=Lidan's iPhone model=iPhone16,1".
 *  Stops when stdin closes or on Ctrl+C (the app holds our stdin; if the app dies, we end).
 */

#include <winsock2.h>
#include <windows.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "raop.h"
#include "dnssd.h"
#include "stream.h"
#include "logger.h"
#include "sps_fixup.h"
#ifdef CASTPC_PCM
#include <libavcodec/avcodec.h>
#endif

#define HELPER_VERSION "0.1-spike"

static void emit(char kind, uint64_t t, const void *p1, uint32_t n1, const void *p2, uint32_t n2);
static raop_t *raop;
static dnssd_t *dnssd;
static CRITICAL_SECTION out_lock;
static HANDLE pipe_handle = INVALID_HANDLE_VALUE;
static volatile LONG pipe_connected;
static FILE *dump_stream, *dump_h264, *dump_audio;
static int log_level = LOGGER_INFO;
static char pipe_name[256];
static int64_t clock_offset;          /* remote ntp time -> local time */
static bool have_offset;
static unsigned char audio_ct;
static float volume_db = 0.0f;
static uint64_t video_frames, video_bytes, audio_frames, audio_bytes;
static uint64_t first_video_local, last_video_local, arrival_lag_sum;
static unsigned short width_px, height_px;
static bool sps_fix = true;
static uint64_t sps_fixed;
static bool want_pcm;
#ifdef CASTPC_PCM
static AVCodecContext *dec;
static AVPacket *pkt;
static AVFrame *frm;
static unsigned char dec_ct;
static uint64_t pcm_frames, pcm_errors;
static double dec_ms;

static void decoder_open(unsigned char ct)
{
    static const unsigned char eld[] = { 0xf8, 0xe8, 0x50, 0x00 };   /* AAC-ELD 44.1 kHz stereo, 480 per frame */
    static const unsigned char lc[] = { 0x12, 0x10 };                 /* AAC-LC 44.1 kHz stereo */
    static const unsigned char alac[] = { 0x00, 0x00, 0x00, 0x24, 'a', 'l', 'a', 'c', 0, 0, 0, 0,   /* UxPlay's cookie */
        0x00, 0x00, 0x01, 0x60, 0x00, 0x10, 0x28, 0x0a, 0x0e, 0x02, 0x00, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x00, 0xac, 0x44 };
    if (dec && dec_ct == ct) return;
    avcodec_free_context(&dec);
    const unsigned char *cfg = ct == 2 ? alac : ct == 4 ? lc : eld;
    int cfg_len = ct == 2 ? (int) sizeof(alac) : ct == 4 ? (int) sizeof(lc) : (int) sizeof(eld);
    const AVCodec *c = avcodec_find_decoder(ct == 2 ? AV_CODEC_ID_ALAC : AV_CODEC_ID_AAC);
    if (!c) return;
    dec = avcodec_alloc_context3(c);
    dec->extradata = (uint8_t *) av_mallocz(cfg_len + AV_INPUT_BUFFER_PADDING_SIZE);
    memcpy(dec->extradata, cfg, cfg_len); dec->extradata_size = cfg_len;
    dec->sample_rate = 44100;
    av_channel_layout_default(&dec->ch_layout, 2);
    if (avcodec_open2(dec, c, NULL) < 0) { avcodec_free_context(&dec); return; }
    if (!pkt) pkt = av_packet_alloc();
    if (!frm) frm = av_frame_alloc();
    dec_ct = ct;
}

static void decode_pcm(unsigned char ct, const unsigned char *d, int n, uint64_t t)
{
    if (ct != 2 && ct != 4 && ct != 8) return;
    decoder_open(ct);
    if (!dec) return;
    LARGE_INTEGER f, a, b; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
    av_new_packet(pkt, n); memcpy(pkt->data, d, n);
    int rc = avcodec_send_packet(dec, pkt);
    av_packet_unref(pkt);
    if (rc < 0) { pcm_errors++; return; }
    while (avcodec_receive_frame(dec, frm) == 0) {
        int ns = frm->nb_samples, ch = frm->ch_layout.nb_channels;
        static int16_t *buf; static int buf_cap;
        if (buf_cap < ns * 2) { buf_cap = ns * 2; buf = (int16_t *) realloc(buf, buf_cap * sizeof(int16_t)); }
        for (int i = 0; i < ns; i++) for (int c = 0; c < 2; c++) {
            int src = c < ch ? c : 0; float v;
            switch (frm->format) {
            case AV_SAMPLE_FMT_FLTP: v = ((float *) frm->extended_data[src])[i]; break;
            case AV_SAMPLE_FMT_S16P: v = ((int16_t *) frm->extended_data[src])[i] / 32768.0f; break;
            case AV_SAMPLE_FMT_S16: v = ((int16_t *) frm->data[0])[i * ch + src] / 32768.0f; break;
            case AV_SAMPLE_FMT_S32P: v = ((int32_t *) frm->extended_data[src])[i] / 2147483648.0f; break;
            default: v = 0; break;
            }
            int s = (int) (v * 32767.0f); buf[i * 2 + c] = (int16_t) (s > 32767 ? 32767 : s < -32768 ? -32768 : s);
        }
        emit('P', t, NULL, 0, buf, (uint32_t) (ns * 4));
        pcm_frames++;
    }
    QueryPerformanceCounter(&b); dec_ms += (b.QuadPart - a.QuadPart) * 1000.0 / f.QuadPart;
}
#endif

static uint64_t now_ns(void)
{
    return get_local_time();
}

/* ---------- output ---------- */

static void write_all_pipe(const void *buf, DWORD len)
{
    DWORD done;
    if (!pipe_connected) return;
    if (!WriteFile(pipe_handle, buf, len, &done, NULL) || done != len) {
        InterlockedExchange(&pipe_connected, 0);
        DisconnectNamedPipe(pipe_handle);
        fprintf(stderr, "castpc-airplay: the reader went away\n");
    }
}

static void emit(char kind, uint64_t t, const void *p1, uint32_t n1, const void *p2, uint32_t n2)
{
    unsigned char hdr[16] = { 'C', 'P', 'A', (unsigned char) kind };
    uint32_t len = n1 + n2;
    memcpy(hdr + 4, &len, 4);
    memcpy(hdr + 8, &t, 8);
    EnterCriticalSection(&out_lock);
    write_all_pipe(hdr, 16);
    if (n1) write_all_pipe(p1, n1);
    if (n2) write_all_pipe(p2, n2);
    if (dump_stream) {
        fwrite(hdr, 1, 16, dump_stream);
        if (n1) fwrite(p1, 1, n1, dump_stream);
        if (n2) fwrite(p2, 1, n2, dump_stream);
    }
    LeaveCriticalSection(&out_lock);
}

static void event(const char *fmt, ...)
{
    char line[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fprintf(stderr, "event: %s\n", line);
    emit('E', now_ns(), line, (uint32_t) strlen(line), NULL, 0);
}

static DWORD WINAPI pipe_thread(LPVOID arg)
{
    (void) arg;
    for (;;) {
        BOOL ok = ConnectNamedPipe(pipe_handle, NULL) || GetLastError() == ERROR_PIPE_CONNECTED;
        if (!ok) { Sleep(200); continue; }
        fprintf(stderr, "castpc-airplay: reader connected\n");
        InterlockedExchange(&pipe_connected, 1);
        event("hello castpc-airplay %s", HELPER_VERSION);
        while (pipe_connected) Sleep(200);
    }
    return 0;
}

/* ---------- callbacks from lib/ ---------- */

static void on_log(void *cls, int level, const char *msg)
{
    (void) cls;
    if (level <= log_level) fprintf(stderr, "%s\n", msg);
}

static uint64_t to_local(uint64_t remote, uint64_t local_arrival)
{
    if (!have_offset) {
        clock_offset = (int64_t) (local_arrival ? local_arrival : now_ns()) - (int64_t) remote;
        have_offset = true;
    }
    return (uint64_t) ((int64_t) remote + clock_offset);
}

static void video_process(void *cls, raop_ntp_t *ntp, video_decode_struct *data)
{
    (void) cls; (void) ntp;
    unsigned char codec = data->is_h265 ? 5 : 4;
    uint64_t arrival = now_ns();
    uint64_t t = to_local(data->ntp_time_remote, data->ntp_time_local);
    const unsigned char *payload = data->data;
    uint32_t payload_len = (uint32_t) data->data_len;
    static unsigned char *fixed; static size_t fixed_cap;
    if (!data->is_h265 && sps_fix) {
        /* Rewrite each SPS so Windows' decoder doesn't hold frames back (sps_fixup.c). */
        const unsigned char *d = data->data; size_t n = (size_t) data->data_len, o = 0;
        if (fixed_cap < n + 1024) { fixed_cap = n + 1024; fixed = (unsigned char *) realloc(fixed, fixed_cap); }
        for (size_t i = 0; i + 4 <= n;) {
            size_t s = i + 4, e = s;   /* UxPlay hands NAL units with 4-byte start codes */
            while (e + 4 <= n && !(d[e] == 0 && d[e + 1] == 0 && d[e + 2] == 0 && d[e + 3] == 1)) e++;
            if (e + 4 > n) e = n;
            memcpy(fixed + o, d + i, 4); o += 4;
            size_t m = (d[s] & 0x1f) == 7 ? sps_fixup(d + s, e - s, fixed + o, fixed_cap - o) : 0;
            if (m) { o += m; sps_fixed++; } else { memcpy(fixed + o, d + s, e - s); o += e - s; }
            i = e;
        }
        payload = fixed; payload_len = (uint32_t) o;
    }
    emit('V', t, &codec, 1, payload, payload_len);
    if (dump_h264) fwrite(payload, 1, payload_len, dump_h264);
    if (!video_frames) first_video_local = arrival;
    last_video_local = arrival;
    video_frames++;
    video_bytes += data->data_len;
    if (arrival > t) arrival_lag_sum += arrival - t;
}

static void audio_process(void *cls, raop_ntp_t *ntp, audio_decode_struct *data)
{
    (void) cls; (void) ntp;
    uint64_t t = to_local(data->ntp_time_remote, data->ntp_time_local);
    unsigned char ct = data->ct ? data->ct : audio_ct;
    emit('A', t, &ct, 1, data->data, (uint32_t) data->data_len);
#ifdef CASTPC_PCM
    if (want_pcm) decode_pcm(ct, data->data, data->data_len, t);
#endif
    if (dump_audio) {
        uint16_t n = (uint16_t) data->data_len;
        fwrite(&n, 1, 2, dump_audio);
        fwrite(data->data, 1, data->data_len, dump_audio);
    }
    audio_frames++;
    audio_bytes += data->data_len;
}

static void audio_get_format(void *cls, unsigned char *ct, unsigned short *spf, bool *usingScreen, bool *isMedia,
                             uint64_t *audioFormat)
{
    (void) cls;
    audio_ct = *ct;
    event("audio ct=%d spf=%d screen=%d media=%d format=0x%llx", *ct, *spf, *usingScreen, *isMedia,
          (unsigned long long) *audioFormat);
}

static int video_set_codec_and_size(void *cls, video_codec_t codec, unsigned short width_source,
                                    unsigned short height_source, unsigned short x_offset, unsigned short y_offset,
                                    unsigned short width, unsigned short height)
{
    (void) cls;
    width_px = width_source; height_px = height_source;
    event("video codec=%s source=%dx%d rect=%d,%d,%dx%d", codec == VIDEO_CODEC_H265 ? "h265" : "h264",
          width_source, height_source, x_offset, y_offset, width, height);
    return 0;
}

static void video_reset(void *cls, reset_type_t type) { (void) cls; have_offset = false; event("video-reset %d", (int) type); }
static void conn_init(void *cls) { (void) cls; event("conn-init"); }
static void conn_destroy(void *cls) { (void) cls; have_offset = false; event("conn-destroy"); }
static void conn_reset(void *cls, int reason) { (void) cls; event("conn-reset %d", reason); }
static void conn_feedback(void *cls) { (void) cls; }
static void audio_flush(void *cls) { (void) cls; event("audio-flush"); }
static void video_flush(void *cls) { (void) cls; event("video-flush"); }
static void video_pause(void *cls) { (void) cls; event("video-pause"); }
static void video_resume(void *cls) { (void) cls; event("video-resume"); }
static double audio_set_client_volume(void *cls) { (void) cls; return (double) volume_db; }
static void audio_set_volume(void *cls, float v) { (void) cls; volume_db = v; event("volume %.2f", v); }
static void audio_set_metadata(void *cls, const void *b, int n) { (void) cls; (void) b; event("metadata %d bytes", n); }
static void audio_set_coverart(void *cls, const void *b, int n) { (void) cls; (void) b; event("coverart %d bytes", n); }
static void audio_set_progress(void *cls, uint32_t *s, uint32_t *c, uint32_t *e)
{
    (void) cls;
    event("progress %u %u %u", *s, *c, *e);
}
static void report_client_request(void *cls, char *deviceid, char *model, char *name, bool *admit)
{
    (void) cls;
    /* Spike: everyone is admitted. The app's approval (ask / everyone / PIN) goes here over the pipe. */
    *admit = true;
    event("client-request id=%s model=%s name=%s", deviceid ? deviceid : "", model ? model : "", name ? name : "");
}
static void on_video_play(void *cls, const char *location, const float start)
{
    (void) cls;
    event("hls-play %s start=%.2f", location, start);
}
static void on_video_stop(void *cls) { (void) cls; event("hls-stop"); }
static void on_video_scrub(void *cls, const float p) { (void) cls; event("hls-scrub %.2f", p); }
static void on_video_rate(void *cls, const float r) { (void) cls; event("hls-rate %.2f", r); }
static float on_video_playlist_remove(void *cls) { (void) cls; return 0.0f; }
static void on_video_acquire_playback_info(void *cls, playback_info_t *pi) { (void) cls; (void) pi; }

/* ---------- main ---------- */

static volatile LONG stopping;

static BOOL WINAPI on_ctrl(DWORD type) { (void) type; InterlockedExchange(&stopping, 1); return TRUE; }

static DWORD WINAPI stdin_thread(LPVOID arg)
{
    (void) arg;
    char buf[256];
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD n;
    while (ReadFile(in, buf, sizeof(buf), &n, NULL) && n > 0) { }
    InterlockedExchange(&stopping, 1);
    return 0;
}

static int parse_mac(const char *s, char hw[6])
{
    unsigned int b[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) return -1;
    for (int i = 0; i < 6; i++) hw[i] = (char) b[i];
    return 0;
}

static void print_stats(void)
{
    double secs = last_video_local > first_video_local ? (last_video_local - first_video_local) / 1e9 : 0;
    fprintf(stderr, "stats: video %llu frames %.1f MB %.1f fps %.1f Mbit/s, mean arrival-vs-timestamp %.1f ms; "
            "audio %llu frames %.1f KB; size %ux%u\n",
            (unsigned long long) video_frames, video_bytes / 1e6, secs > 0 ? video_frames / secs : 0,
            secs > 0 ? video_bytes * 8 / secs / 1e6 : 0,
            video_frames ? arrival_lag_sum / (double) video_frames / 1e6 : 0,
            (unsigned long long) audio_frames, audio_bytes / 1e3, width_px, height_px);
    fprintf(stderr, "stats: %llu SPS rewritten", (unsigned long long) sps_fixed);
#ifdef CASTPC_PCM
    fprintf(stderr, "; pcm %llu frames, %llu decode errors, %.3f ms decode per frame",
            (unsigned long long) pcm_frames, (unsigned long long) pcm_errors, pcm_frames ? dec_ms / pcm_frames : 0);
#endif
    fprintf(stderr, "\n");
}

int main(int argc, char *argv[])
{
    const char *name = "Cast to PC", *mac = "02:63:61:73:74:70", *keyfile = "", *dump_dir = NULL;
    unsigned short display[5] = { 1920, 1080, 60, 60, 0 };
    unsigned short tcp[3] = { 0, 0, 0 }, udp[3] = { 0, 0, 0 };
    bool want_pipe = false, stdin_watch = true;
    InitializeCriticalSection(&out_lock);

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--name") && v) { name = v; i++; }
        else if (!strcmp(a, "--mac") && v) { mac = v; i++; }
        else if (!strcmp(a, "--key") && v) { keyfile = v; i++; }
        else if (!strcmp(a, "--pipe") && v) { snprintf(pipe_name, sizeof(pipe_name), "\\\\.\\pipe\\%s", v); want_pipe = true; i++; }
        else if (!strcmp(a, "--dump") && v) { dump_dir = v; i++; }
        else if (!strcmp(a, "--size") && v) { sscanf(v, "%hux%hu", &display[0], &display[1]); i++; }
        else if (!strcmp(a, "--fps") && v) { display[3] = (unsigned short) atoi(v); i++; }
        else if (!strcmp(a, "--ports") && v) {
            /* --ports base: TCP base, base+1, base+2 and UDP base, base+1, base+2 (fixed, for firewall rules) */
            unsigned short b = (unsigned short) atoi(v); i++;
            for (int k = 0; k < 3; k++) { tcp[k] = b + k; udp[k] = b + k; }
        }
        else if (!strcmp(a, "--debug")) log_level = LOGGER_DEBUG;
        else if (!strcmp(a, "--no-sps-fix")) sps_fix = false;
        else if (!strcmp(a, "--pcm")) want_pcm = true;
#ifdef CASTPC_PCM
        else if (!strcmp(a, "--selftest-audio") && i + 3 < argc) {
            /* --selftest-audio <frames file: u16 length + frame, repeated> <ct> <out.pcm>: decode as the pipe would */
            FILE *f = fopen(argv[i + 1], "rb"); unsigned char ct = (unsigned char) atoi(argv[i + 2]);
            dump_stream = fopen(argv[i + 3], "wb");
            if (!f || !dump_stream) return 2;
            uint16_t n; unsigned char fr[65536]; int frames = 0;
            while (fread(&n, 2, 1, f) == 1 && fread(fr, 1, n, f) == n) { decode_pcm(ct, fr, n, 0); frames++; }
            fclose(dump_stream);
            printf("selftest: %d frames in, %llu pcm frames out, %llu errors, %.3f ms per frame\n", frames,
                   (unsigned long long) pcm_frames, (unsigned long long) pcm_errors, pcm_frames ? dec_ms / pcm_frames : 0);
            return 0;
        }
#endif
        else if (!strcmp(a, "--no-stdin")) stdin_watch = false;
        else { fprintf(stderr, "usage: %s [--name N] [--mac aa:bb:cc:dd:ee:ff] [--key file] [--pipe name] [--dump dir] "
                       "[--size WxH] [--fps n] [--ports base] [--pcm] [--no-sps-fix] [--debug] [--no-stdin]\n", argv[0]); return 2; }
    }

    SetConsoleCtrlHandler(on_ctrl, TRUE);
    ntp_global_init();
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);

    if (dump_dir) {
        char p[MAX_PATH];
        CreateDirectoryA(dump_dir, NULL);
        snprintf(p, sizeof(p), "%s\\stream.cpa", dump_dir); dump_stream = fopen(p, "wb");
        snprintf(p, sizeof(p), "%s\\video.h264", dump_dir); dump_h264 = fopen(p, "wb");
        snprintf(p, sizeof(p), "%s\\audio.frames", dump_dir); dump_audio = fopen(p, "wb");
    }
    if (want_pipe) {
        pipe_handle = CreateNamedPipeA(pipe_name, PIPE_ACCESS_OUTBOUND, PIPE_TYPE_BYTE | PIPE_WAIT, 1,
                                       4 << 20, 0, 0, NULL);
        if (pipe_handle == INVALID_HANDLE_VALUE) { fprintf(stderr, "cannot create %s\n", pipe_name); return 1; }
        CreateThread(NULL, 0, pipe_thread, NULL, 0, NULL);
    }

    char hw[6];
    if (parse_mac(mac, hw)) { fprintf(stderr, "bad --mac\n"); return 2; }
    int err = 0;
    dnssd = dnssd_init(name, (int) strlen(name), hw, 6, 0, &err);
    if (err || !dnssd) { fprintf(stderr, "dnssd_init failed: %d\n", err); return 3; }
    /* The feature bits UxPlay advertises by default (uxplay.cpp start_dnssd), minus AirPlay video (bit 0,
       off in UxPlay too unless -hls): mirroring, audio, photo, FairPlay, legacy pairing. */
    static const int on_bits[] = { 1, 2, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 25, 27, 28, 30 };
    for (int b = 0; b < 32; b++) dnssd_set_airplay_features(dnssd, b, 0);
    for (size_t k = 0; k < sizeof(on_bits) / sizeof(on_bits[0]); k++) dnssd_set_airplay_features(dnssd, on_bits[k], 1);

    raop_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.audio_process = audio_process;
    cbs.video_process = video_process;
    cbs.video_pause = video_pause;
    cbs.video_resume = video_resume;
    cbs.conn_feedback = conn_feedback;
    cbs.conn_reset = conn_reset;
    cbs.video_reset = video_reset;
    cbs.video_set_codec_and_size = video_set_codec_and_size;
    cbs.conn_init = conn_init;
    cbs.conn_destroy = conn_destroy;
    cbs.audio_flush = audio_flush;
    cbs.video_flush = video_flush;
    cbs.audio_set_client_volume = audio_set_client_volume;
    cbs.audio_set_volume = audio_set_volume;
    cbs.audio_set_metadata = audio_set_metadata;
    cbs.audio_set_coverart = audio_set_coverart;
    cbs.audio_set_progress = audio_set_progress;
    cbs.audio_get_format = audio_get_format;
    cbs.report_client_request = report_client_request;
    cbs.on_video_play = on_video_play;
    cbs.on_video_scrub = on_video_scrub;
    cbs.on_video_rate = on_video_rate;
    cbs.on_video_stop = on_video_stop;
    cbs.on_video_playlist_remove = on_video_playlist_remove;
    cbs.on_video_acquire_playback_info = on_video_acquire_playback_info;

    raop = raop_init(&cbs);
    if (!raop) { fprintf(stderr, "raop_init failed\n"); return 4; }
    raop_set_log_callback(raop, on_log, NULL);
    raop_set_log_level(raop, log_level);
    if (raop_init2(raop, 1, mac, keyfile)) { fprintf(stderr, "raop_init2 failed\n"); return 4; }
    raop_set_plist(raop, "width", display[0]);
    raop_set_plist(raop, "height", display[1]);
    raop_set_plist(raop, "refreshRate", display[2]);
    raop_set_plist(raop, "maxFPS", display[3]);
    raop_set_tcp_ports(raop, tcp);
    raop_set_udp_ports(raop, udp);
    unsigned short port = raop_get_port(raop);
    raop_start_httpd(raop, &port);
    raop_set_port(raop, port);
    raop_set_dnssd(raop, dnssd);

    uint64_t t0 = now_ns();
    if (dnssd_register_raop(dnssd, port) || dnssd_register_airplay(dnssd, port)) {
        fprintf(stderr, "DNS-SD registration failed\n");
        raop_destroy(raop);
        dnssd_destroy(dnssd);
        return 5;
    }
    fprintf(stderr, "castpc-airplay %s: \"%s\" on TCP %u (registered in %.0f ms)\n", HELPER_VERSION, name, port,
            (now_ns() - t0) / 1e6);
    event("ready port=%u", port);

    if (stdin_watch) CreateThread(NULL, 0, stdin_thread, NULL, 0, NULL);
    int tick = 0;
    while (!stopping) {
        Sleep(250);
        if (++tick % 40 == 0 && video_frames) print_stats();
    }
    print_stats();
    dnssd_unregister_raop(dnssd);
    dnssd_unregister_airplay(dnssd);
    raop_destroy(raop);
    dnssd_destroy(dnssd);
    if (dump_stream) fclose(dump_stream);
    if (dump_h264) fclose(dump_h264);
    if (dump_audio) fclose(dump_audio);
    fprintf(stderr, "castpc-airplay: stopped\n");
    return 0;
}
