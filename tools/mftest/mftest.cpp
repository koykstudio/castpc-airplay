// mftest: can Windows' own Media Foundation decode what an AirPlay sender sends?
// Spike tool for castpc-airplay (2026-12-07). Not shipped. Build: g++ -O2 mftest.cpp -o mftest.exe
//   -lmfplat -lmfuuid -lole32 -ld3d11 -lstrmiids -lwmcodecdspuuid -luuid -static
//   mftest aac  <frames file> <AudioSpecificConfig hex> <out.wav>   (frames: u16 length + bytes, repeated)
//   mftest alac <frames file> <magic cookie hex> <out.wav>
//   mftest h264 <annex-b file> hw|sw [fps]                           (fps > 0: feed in real time)
#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mftransform.h>
#include <mferror.h>
#include <d3d11.h>
#include <strmif.h>
#include <codecapi.h>
#include <cstdio>
#include <cstdint>
#include <cmath>
#include <vector>
#include <string>
#include <map>

static const GUID kAAC = {0x00001610, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID kALAC = {0x00006C61, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID kPCM = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID kFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID kH264 = {0x34363248, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID kNV12 = {0x3231564E, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID kLowLatency = {0x9c27891a, 0xed7a, 0x40e1, {0x88, 0xe8, 0xb2, 0x27, 0x27, 0xa0, 0x24, 0xee}}; // MF_LOW_LATENCY

static const GUID kIIDCodecAPI = {0x901db4c7, 0x31ce, 0x41a2, {0x85, 0xdc, 0x8f, 0xa0, 0xbf, 0x41, 0xb8, 0xda}};
static double now_ms() {
    static LARGE_INTEGER f; if (!f.QuadPart) QueryPerformanceFrequency(&f);
    LARGE_INTEGER c; QueryPerformanceCounter(&c); return c.QuadPart * 1000.0 / f.QuadPart;
}
static std::vector<uint8_t> unhex(const char *s) {
    std::vector<uint8_t> v; for (; s[0] && s[1]; s += 2) { unsigned b; sscanf(s, "%2x", &b); v.push_back((uint8_t) b); } return v;
}
static std::vector<uint8_t> readall(const char *p) {
    std::vector<uint8_t> v; FILE *f = fopen(p, "rb"); if (!f) return v;
    fseek(f, 0, SEEK_END); v.resize(ftell(f)); fseek(f, 0, SEEK_SET); fread(v.data(), 1, v.size(), f); fclose(f); return v;
}
#define CHECK(x) do { HRESULT _hr = (x); if (FAILED(_hr)) { printf("FAILED 0x%08lx: %s (line %d)\n", (unsigned long) _hr, #x, __LINE__); return 1; } } while (0)

static IMFTransform *find_decoder(const GUID &cat, const GUID &major, const GUID &sub, UINT32 flags, std::string &name) {
    MFT_REGISTER_TYPE_INFO in = {major, sub};
    IMFActivate **acts = nullptr; UINT32 n = 0;
    if (FAILED(MFTEnumEx(cat, flags, &in, nullptr, &acts, &n)) || !n) return nullptr;
    IMFTransform *t = nullptr;
    WCHAR *w = nullptr; UINT32 len;
    if (SUCCEEDED(acts[0]->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &w, &len))) {
        char buf[256]; WideCharToMultiByte(CP_UTF8, 0, w, -1, buf, sizeof buf, 0, 0); name = buf; CoTaskMemFree(w);
    }
    acts[0]->ActivateObject(IID_PPV_ARGS(&t));
    for (UINT32 i = 0; i < n; i++) acts[i]->Release();
    CoTaskMemFree(acts);
    return t;
}

static IMFSample *make_sample(const uint8_t *p, DWORD n, LONGLONG t, LONGLONG d) {
    IMFSample *s; IMFMediaBuffer *b; BYTE *dst;
    MFCreateSample(&s); MFCreateMemoryBuffer(n, &b);
    b->Lock(&dst, nullptr, nullptr); memcpy(dst, p, n); b->Unlock(); b->SetCurrentLength(n);
    s->AddBuffer(b); b->Release(); s->SetSampleTime(t); s->SetSampleDuration(d);
    return s;
}

// Pulls every ready output. Returns the number of samples; appends audio bytes to pcm if given.
static int drain(IMFTransform *t, std::vector<uint8_t> *pcm, std::vector<LONGLONG> *times, bool provide) {
    int got = 0;
    for (;;) {
        MFT_OUTPUT_STREAM_INFO si = {}; t->GetOutputStreamInfo(0, &si);
        MFT_OUTPUT_DATA_BUFFER ob = {}; DWORD status = 0;
        IMFSample *s = nullptr;
        if (provide && !(si.dwFlags & (MFT_OUTPUT_STREAM_PROVIDES_SAMPLES | MFT_OUTPUT_STREAM_CAN_PROVIDE_SAMPLES))) {
            IMFMediaBuffer *b; MFCreateSample(&s); MFCreateMemoryBuffer(si.cbSize ? si.cbSize : 1 << 20, &b); s->AddBuffer(b); b->Release();
            ob.pSample = s;
        }
        HRESULT hr = t->ProcessOutput(0, 1, &ob, &status);
        if (hr == MF_E_TRANSFORM_STREAM_CHANGE) {
            IMFMediaType *mt; if (SUCCEEDED(t->GetOutputAvailableType(0, 0, &mt))) { t->SetOutputType(0, mt, 0); mt->Release(); }
            if (s) s->Release();
            continue;
        }
        if (FAILED(hr)) { if (s) s->Release(); if (hr != MF_E_TRANSFORM_NEED_MORE_INPUT) printf("ProcessOutput 0x%08lx\n", (unsigned long) hr); break; }
        if (ob.pSample) {
            if (pcm) {
                IMFMediaBuffer *b; ob.pSample->ConvertToContiguousBuffer(&b); BYTE *p; DWORD n;
                b->Lock(&p, nullptr, &n); pcm->insert(pcm->end(), p, p + n); b->Unlock(); b->Release();
            }
            if (times) { LONGLONG ts = 0; ob.pSample->GetSampleTime(&ts); times->push_back(ts); }
            got++;
            if (ob.pSample != s) ob.pSample->Release();
        }
        if (s) s->Release();
        if (ob.pEvents) ob.pEvents->Release();
    }
    return got;
}

static void write_wav(const char *path, const std::vector<uint8_t> &pcm, int rate, int ch, int bits, bool fl) {
    FILE *f = fopen(path, "wb"); if (!f) return;
    uint32_t n = (uint32_t) pcm.size(), r = rate, br = rate * ch * bits / 8, sz = 36 + n, fmtlen = 16;
    uint16_t fmt = fl ? 3 : 1, c = ch, ba = ch * bits / 8, b = bits;
    fwrite("RIFF", 1, 4, f); fwrite(&sz, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f); fwrite(&fmtlen, 4, 1, f);
    fwrite(&fmt, 2, 1, f); fwrite(&c, 2, 1, f); fwrite(&r, 4, 1, f); fwrite(&br, 4, 1, f); fwrite(&ba, 2, 1, f); fwrite(&b, 2, 1, f);
    fwrite("data", 1, 4, f); fwrite(&n, 4, 1, f); fwrite(pcm.data(), 1, n, f); fclose(f);
}

static int audio(bool alac, const char *frames_path, const char *cfg_hex, const char *wav) {
    std::vector<uint8_t> cfg = unhex(cfg_hex), all = readall(frames_path);
    std::string name;
    IMFTransform *t = find_decoder(MFT_CATEGORY_AUDIO_DECODER, MFMediaType_Audio, alac ? kALAC : kAAC,
                                   MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_LOCALMFT | MFT_ENUM_FLAG_SORTANDFILTER, name);
    if (!t) { printf("no %s decoder registered\n", alac ? "ALAC" : "AAC"); return 1; }
    printf("decoder: %s\n", name.c_str());
    IMFMediaType *in; MFCreateMediaType(&in);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    in->SetGUID(MF_MT_SUBTYPE, alac ? kALAC : kAAC);
    in->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100);
    in->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
    std::vector<uint8_t> ud;
    if (alac) {
        in->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        ud = cfg;
    } else {
        in->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);  // raw
        uint8_t heaac[12] = {0};                    // HEAACWAVEINFO after WAVEFORMATEX: payload 0, profile 0xFE
        heaac[2] = 0xFE;
        ud.assign(heaac, heaac + 12); ud.insert(ud.end(), cfg.begin(), cfg.end());
    }
    in->SetBlob(MF_MT_USER_DATA, ud.data(), (UINT32) ud.size());
    HRESULT hr = t->SetInputType(0, in, 0);
    printf("SetInputType(%s, config %s): 0x%08lx %s\n", alac ? "ALAC" : "AAC", cfg_hex, (unsigned long) hr, SUCCEEDED(hr) ? "accepted" : "REFUSED");
    if (FAILED(hr)) return 2;
    IMFMediaType *out = nullptr; bool fl = false; UINT32 bits = 16;
    for (DWORD i = 0; SUCCEEDED(t->GetOutputAvailableType(0, i, &out)); i++) {
        GUID sub; out->GetGUID(MF_MT_SUBTYPE, &sub);
        if (sub == kPCM || sub == kFloat) { fl = sub == kFloat; out->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bits); break; }
        out->Release(); out = nullptr;
    }
    if (!out) { printf("no PCM output type\n"); return 1; }
    CHECK(t->SetOutputType(0, out, 0));
    t->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    std::vector<uint8_t> pcm; size_t pos = 0; int frames = 0, fails = 0; double t0 = now_ms();
    while (pos + 2 <= all.size()) {
        uint16_t n; memcpy(&n, &all[pos], 2); pos += 2;
        if (pos + n > all.size()) break;
        IMFSample *s = make_sample(&all[pos], n, frames * 100000LL, 100000LL); pos += n;
        hr = t->ProcessInput(0, s, 0); s->Release();
        if (FAILED(hr)) { if (fails++ < 3) printf("ProcessInput frame %d: 0x%08lx\n", frames, (unsigned long) hr); }
        drain(t, &pcm, nullptr, true);
        frames++;
    }
    t->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0); drain(t, &pcm, nullptr, true);
    double ms = now_ms() - t0;
    size_t samples = pcm.size() / (2 * bits / 8);
    double rms = 0;
    if (fl) { const float *p = (const float *) pcm.data(); for (size_t i = 0; i < pcm.size() / 4; i++) rms += p[i] * p[i]; rms = sqrt(rms / std::max<size_t>(1, pcm.size() / 4)); }
    else { const int16_t *p = (const int16_t *) pcm.data(); for (size_t i = 0; i < pcm.size() / 2; i++) rms += (p[i] / 32768.0) * (p[i] / 32768.0); rms = sqrt(rms / std::max<size_t>(1, pcm.size() / 2)); }
    printf("decoded %d frames -> %zu samples/channel (%.2f s of audio, %.1f per frame), %s %u-bit, RMS %.3f, %d input errors, %.1f ms total (%.3f ms/frame)\n",
           frames, samples, samples / 44100.0, frames ? (double) samples / frames : 0, fl ? "float" : "int", bits, rms, fails, ms, frames ? ms / frames : 0);
    write_wav(wav, pcm, 44100, 2, bits, fl);
    return 0;
}

// Splits Annex B into access units: a new unit starts at each slice with first_mb_in_slice == 0 (first byte after
// the header has its top bit set) or at an SPS/PPS/AUD/SEI that follows a slice.
static std::vector<std::pair<size_t, size_t>> access_units(const std::vector<uint8_t> &d) {
    std::vector<size_t> starts;
    for (size_t i = 0; i + 3 < d.size(); i++) if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) { starts.push_back(i > 0 && d[i - 1] == 0 ? i - 1 : i); i += 2; }
    std::vector<std::pair<size_t, size_t>> aus; size_t cur = SIZE_MAX; bool slice_seen = false;
    for (size_t k = 0; k < starts.size(); k++) {
        size_t s = starts[k]; size_t h = d[s] == 0 && d[s + 1] == 0 && d[s + 2] == 0 ? s + 4 : s + 3;
        int type = d[h] & 0x1f; bool is_slice = type == 1 || type == 5; bool first = is_slice && (d[h + 1] & 0x80);
        bool boundary = (is_slice && first && slice_seen) || (!is_slice && slice_seen);
        if (cur == SIZE_MAX) cur = s;
        else if (boundary) { aus.push_back({cur, s - cur}); cur = s; slice_seen = false; }
        if (is_slice) slice_seen = true;
    }
    if (cur != SIZE_MAX) aus.push_back({cur, d.size() - cur});
    return aus;
}

static int h264(const char *path, bool hw, double fps) {
    std::vector<uint8_t> d = readall(path);
    auto aus = access_units(d);
    printf("%zu access units in %s\n", aus.size(), path);
    std::string name;
    IMFTransform *t = find_decoder(MFT_CATEGORY_VIDEO_DECODER, MFMediaType_Video, kH264, MFT_ENUM_FLAG_SYNCMFT | MFT_ENUM_FLAG_SORTANDFILTER, name);
    if (!t) { printf("no H.264 decoder\n"); return 1; }
    printf("decoder: %s\n", name.c_str());
    IMFAttributes *a = nullptr;
    if (getenv("NO_LOWLAT") == nullptr) {
        if (SUCCEEDED(t->GetAttributes(&a)) && a) { a->SetUINT32(kLowLatency, TRUE); a->Release(); }
        ICodecAPI *api = nullptr;
        if (SUCCEEDED(t->QueryInterface(kIIDCodecAPI, (void **) &api))) {
            VARIANT v; VariantInit(&v); v.vt = VT_UI4; v.ulVal = 1;
            HRESULT hr = api->SetValue(&kLowLatency, &v);
            printf("ICodecAPI low-latency mode: 0x%08lx\n", (unsigned long) hr);
            api->Release();
        }
    }
    if (hw) {
        ID3D11Device *dev; D3D_FEATURE_LEVEL fl;
        CHECK(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_VIDEO_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, nullptr));
        ID3D10Multithread *mt; if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&mt)))) { mt->SetMultithreadProtected(TRUE); mt->Release(); }
        UINT token; IMFDXGIDeviceManager *mgr; CHECK(MFCreateDXGIDeviceManager(&token, &mgr)); CHECK(mgr->ResetDevice(dev, token));
        HRESULT hr = t->ProcessMessage(MFT_MESSAGE_SET_D3D_MANAGER, (ULONG_PTR) mgr);
        printf("D3D11 manager (GPU decode): 0x%08lx %s\n", (unsigned long) hr, SUCCEEDED(hr) ? "accepted" : "refused");
        IDXGIDevice *dx; IDXGIAdapter *ad; DXGI_ADAPTER_DESC desc;
        if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&dx))) && SUCCEEDED(dx->GetAdapter(&ad)) && SUCCEEDED(ad->GetDesc(&desc))) {
            char b[256]; WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, b, sizeof b, 0, 0); printf("GPU: %s\n", b);
        }
    }
    IMFMediaType *in; MFCreateMediaType(&in);
    in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video); in->SetGUID(MF_MT_SUBTYPE, kH264);
    in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
    CHECK(t->SetInputType(0, in, 0));
    IMFMediaType *out = nullptr;
    for (DWORD i = 0; SUCCEEDED(t->GetOutputAvailableType(0, i, &out)); i++) {
        GUID sub; out->GetGUID(MF_MT_SUBTYPE, &sub); if (sub == kNV12) break; out->Release(); out = nullptr;
    }
    if (out) CHECK(t->SetOutputType(0, out, 0));
    t->ProcessMessage(MFT_MESSAGE_NOTIFY_BEGIN_STREAMING, 0);
    t->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);
    std::map<LONGLONG, double> fed; std::vector<double> lat; std::vector<int> lag_frames;
    double t0 = now_ms(); int outputs = 0; LONGLONG dur = 166667;
    for (size_t i = 0; i < aus.size(); i++) {
        if (fps > 0) { double due = t0 + i * 1000.0 / fps; while (now_ms() < due) Sleep(0); }
        LONGLONG ts = (LONGLONG) i * dur;
        IMFSample *s = make_sample(&d[aus[i].first], (DWORD) aus[i].second, ts, dur);
        fed[ts] = now_ms();
        HRESULT hr;
        while ((hr = t->ProcessInput(0, s, 0)) == MF_E_NOTACCEPTING) drain(t, nullptr, nullptr, !hw);
        s->Release();
        std::vector<LONGLONG> times;
        outputs += drain(t, nullptr, &times, !hw);
        for (LONGLONG ot : times) if (fed.count(ot)) { lat.push_back(now_ms() - fed[ot]); lag_frames.push_back((int) (i - ot / dur)); }
    }
    t->ProcessMessage(MFT_MESSAGE_COMMAND_DRAIN, 0);
    std::vector<LONGLONG> times; outputs += drain(t, nullptr, &times, !hw);
    double ms = now_ms() - t0;
    UINT32 w = 0, h = 0; IMFMediaType *cur; if (SUCCEEDED(t->GetOutputCurrentType(0, &cur))) { MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &w, &h); cur->Release(); }
    double sum = 0, mx = 0; for (double v : lat) { sum += v; mx = std::max(mx, v); }
    int lagmax = 0; double lagsum = 0; for (int v : lag_frames) { lagsum += v; lagmax = std::max(lagmax, v); }
    printf("%s: %d frames out of %zu, %ux%u, %.0f ms total = %.0f fps; decode latency (input -> frame out) mean %.2f ms, max %.2f ms; frames held mean %.2f, max %d\n",
           hw ? "GPU" : "CPU", outputs, aus.size(), w, h, ms, outputs * 1000.0 / ms, lat.empty() ? 0 : sum / lat.size(), mx,
           lag_frames.empty() ? 0 : lagsum / lag_frames.size(), lagmax);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 3) { printf("usage: see the top of mftest.cpp\n"); return 2; }
    CoInitializeEx(nullptr, COINIT_MULTITHREADED); MFStartup(MF_VERSION);
    std::string m = argv[1]; int rc;
    if (m == "aac" && argc >= 5) rc = audio(false, argv[2], argv[3], argv[4]);
    else if (m == "alac" && argc >= 5) rc = audio(true, argv[2], argv[3], argv[4]);
    else if (m == "h264" && argc >= 4) rc = h264(argv[2], std::string(argv[3]) == "hw", argc > 4 ? atof(argv[4]) : 0);
    else { printf("bad arguments\n"); rc = 2; }
    MFShutdown(); return rc;
}
