#include "audio_engine.h"

#include <audioclient.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/channel_layout.h>
#include <libswresample/swresample.h>
}

namespace sc {

namespace {

// Defined locally so we don't depend on uuid.lib / INITGUID ordering across toolchains.
const CLSID kCLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID kIID_IMMDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const IID kIID_IAudioClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
const IID kIID_IAudioCaptureClient = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
const IID kIID_IAudioSessionManager2 = {0x77AA99A0, 0x1BD6, 0x484F, {0x8B, 0xC7, 0x2C, 0x65, 0x4C, 0x9A, 0x9B, 0x6F}};
const IID kIID_IAudioSessionControl2 = {0xBFB7FF88, 0x7239, 0x4FC9, {0x8F, 0xA2, 0x07, 0xC9, 0x50, 0xBE, 0x9C, 0x6D}};
const IID kIID_IActivateAudioInterfaceCompletionHandler = {
    0x41D949AB, 0x9862, 0x444A, {0x80, 0xF6, 0xC2, 0x61, 0x33, 0x4D, 0xA5, 0xEB}};
const IID kIID_IAgileObject = {0x94EA2B94, 0xE9CC, 0x49E0, {0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90}};
const PROPERTYKEY kPKEY_Device_FriendlyName = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};

constexpr int kRate = 48000;
constexpr int64_t kCommitLag = kRate * 3 / 10;   // encode audio once it's 300 ms old
constexpr int64_t kTrackCap = kRate * 4;         // per-track mixing window
constexpr int64_t kReanchor = kRate * 30 / 1000; // 30 ms timestamp disagreement -> resync

int64_t UsToPos(int64_t us) { return us * 48 / 1000; }
int64_t PosToUs(int64_t pos) { return pos * 1000 / 48; }

enum Category { kGame = 0, kVoice, kDesktop, kMic, kCategoryCount };
const char* kCategoryName[] = {"Game", "Voice chat", "Desktop", "Microphone"};

std::wstring Lower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}
std::wstring BaseName(const std::wstring& p) {
    const size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(s + 1);
}
bool Contains(const std::vector<std::wstring>& v, const std::wstring& x) {
    return std::find(v.begin(), v.end(), x) != v.end();
}
// "steam.exe" matches steam.exe and helpers named after it (steamwebhelper.exe), by name only.
// Deliberately NOT by process ancestry: Steam/Epic launch games as their own child processes.
bool NameMatches(const std::vector<std::wstring>& list, const std::wstring& exe) {
    for (const auto& item : list) {
        const std::wstring stem = item.size() > 4 ? item.substr(0, item.size() - 4) : item;
        if (exe == item || (stem.size() >= 3 && exe.compare(0, stem.size(), stem) == 0)) return true;
    }
    return false;
}

std::wstring ExeOfPid(DWORD pid) {
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) return {};
    wchar_t buf[MAX_PATH * 2];
    DWORD n = static_cast<DWORD>(std::size(buf));
    std::wstring r;
    if (QueryFullProcessImageNameW(h, 0, buf, &n)) r = Lower(BaseName(std::wstring(buf, n)));
    CloseHandle(h);
    return r;
}

bool ProcessAlive(DWORD pid) {
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, pid);
    if (!h) return false;
    const bool alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
    CloseHandle(h);
    return alive;
}

struct ProcTable {
    std::unordered_map<DWORD, DWORD> parent;
    std::unordered_map<DWORD, std::wstring> exe;

    static ProcTable Take() {
        ProcTable t;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
        if (snap == INVALID_HANDLE_VALUE) return t;
        PROCESSENTRY32W pe{sizeof(pe)};
        for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
            t.parent[pe.th32ProcessID] = pe.th32ParentProcessID;
            t.exe[pe.th32ProcessID] = Lower(pe.szExeFile);
        }
        CloseHandle(snap);
        return t;
    }
    DWORD Parent(DWORD pid) const {
        auto it = parent.find(pid);
        return it == parent.end() ? 0 : it->second;
    }
    std::wstring Exe(DWORD pid) const {
        auto it = exe.find(pid);
        return it == exe.end() ? std::wstring() : it->second;
    }
    // pid itself or one of its ancestors is `root`
    bool InTree(DWORD pid, DWORD root) const {
        for (int d = 0; pid && d < 32; ++d, pid = Parent(pid))
            if (pid == root) return true;
        return false;
    }
    // pid itself or one of its ancestors runs an exe from `list`
    bool TreeExeIn(DWORD pid, const std::vector<std::wstring>& list) const {
        if (list.empty()) return false;
        for (int d = 0; pid && d < 32; ++d, pid = Parent(pid))
            if (Contains(list, Exe(pid))) return true;
        return false;
    }
};

// PIDs of every non-system audio session on every active output device.
std::set<DWORD> SessionPids() {
    std::set<DWORD> pids;
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator,
                                reinterpret_cast<void**>(en.GetAddressOf()))))
        return pids;
    ComPtr<IMMDeviceCollection> devs;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &devs))) return pids;
    UINT nd = 0;
    devs->GetCount(&nd);
    for (UINT d = 0; d < nd; ++d) {
        ComPtr<IMMDevice> dev;
        ComPtr<IAudioSessionManager2> mgr;
        ComPtr<IAudioSessionEnumerator> sessions;
        if (FAILED(devs->Item(d, &dev)) ||
            FAILED(dev->Activate(kIID_IAudioSessionManager2, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(mgr.GetAddressOf()))) ||
            FAILED(mgr->GetSessionEnumerator(&sessions)))
            continue;
        int ns = 0;
        sessions->GetCount(&ns);
        for (int i = 0; i < ns; ++i) {
            ComPtr<IAudioSessionControl> ctl;
            ComPtr<IAudioSessionControl2> ctl2;
            if (FAILED(sessions->GetSession(i, &ctl)) ||
                FAILED(ctl->QueryInterface(kIID_IAudioSessionControl2, reinterpret_cast<void**>(ctl2.GetAddressOf()))))
                continue;
            AudioSessionState st = AudioSessionStateExpired;
            ctl2->GetState(&st);
            DWORD pid = 0;
            if (st == AudioSessionStateExpired || ctl2->IsSystemSoundsSession() == S_OK || FAILED(ctl2->GetProcessId(&pid)) ||
                pid == 0)
                continue;
            pids.insert(pid);
        }
    }
    return pids;
}

// --- Process loopback activation -----------------------------------------------------------------

struct ProcessLoopbackParams {  // mirrors audioclientactivationparams.h
    UINT32 type;                // AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK = 1
    DWORD targetProcessId;
    UINT32 mode;  // 0 = include target tree, 1 = exclude target tree
};

class ActivationHandler final : public IActivateAudioInterfaceCompletionHandler {
public:
    ActivationHandler() : done(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~ActivationHandler() { CloseHandle(done); }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
        if (riid == IID_IUnknown || riid == kIID_IActivateAudioInterfaceCompletionHandler || riid == kIID_IAgileObject) {
            *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return InterlockedIncrement(&refs_); }
    ULONG STDMETHODCALLTYPE Release() override {
        ULONG r = InterlockedDecrement(&refs_);
        if (!r) delete this;
        return r;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation* op) override {
        ComPtr<IUnknown> unk;
        HRESULT hr = E_FAIL;
        if (SUCCEEDED(op->GetActivateResult(&hr, &unk)) && SUCCEEDED(hr)) hr = unk.As(&client);
        result = hr;
        SetEvent(done);
        return S_OK;
    }
    HANDLE done;
    HRESULT result = E_PENDING;
    ComPtr<IAudioClient> client;

private:
    LONG refs_ = 1;
};

HRESULT ActivateProcessLoopback(DWORD pid, bool include, ComPtr<IAudioClient>& out) {
    ProcessLoopbackParams params{1, pid, include ? 0u : 1u};
    PROPVARIANT pv{};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(params);
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&params);
    ComPtr<ActivationHandler> h;
    h.Attach(new ActivationHandler());
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    HRESULT hr = ActivateAudioInterfaceAsync(L"VAD\\Process_Loopback", kIID_IAudioClient, &pv, h.Get(), &op);
    if (FAILED(hr)) return hr;
    if (WaitForSingleObject(h->done, 3000) != WAIT_OBJECT_0) return HRESULT_FROM_WIN32(ERROR_TIMEOUT);
    if (FAILED(h->result)) return h->result;
    out = h->client;
    return S_OK;
}

// --- Track: a 48 kHz mixing window + AAC encoder ------------------------------------------------

struct Track {
    std::string title;
    int channels = 2;
    AVCodecContext* enc = nullptr;
    CodecParPtr params;
    std::vector<float> buf[2];
    int64_t basePos = 0;    // timeline position of pts 0
    int64_t committed = 0;  // everything before this has been encoded

    ~Track() {
        if (enc) avcodec_free_context(&enc);
    }

    bool Open(const std::string& t, int ch, int bitrate, int64_t startPos, std::string& err) {
        title = t;
        channels = ch;
        const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
        enc = codec ? avcodec_alloc_context3(codec) : nullptr;
        if (!enc) {
            err = "AAC encoder missing";
            return false;
        }
        enc->sample_rate = kRate;
        enc->sample_fmt = AV_SAMPLE_FMT_FLTP;
        av_channel_layout_default(&enc->ch_layout, ch);
        enc->bit_rate = bitrate;
        enc->time_base = {1, kRate};
        enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
        int ret = avcodec_open2(enc, codec, nullptr);
        if (ret < 0) {
            err = "Opening AAC encoder failed: " + AvErr(ret);
            return false;
        }
        params = CodecParPtr(avcodec_parameters_alloc(), [](AVCodecParameters* p) { avcodec_parameters_free(&p); });
        avcodec_parameters_from_context(params.get(), enc);
        buf[0].assign(kTrackCap, 0.f);
        buf[1].assign(kTrackCap, 0.f);
        basePos = committed = startPos;
        return true;
    }

    void Add(int64_t pos, const float* l, const float* r, int n, float gain) {
        for (int i = 0; i < n; ++i) {
            const int64_t p = pos + i;
            if (p < committed || p >= committed + kTrackCap) continue;  // too late / too far ahead
            const size_t idx = static_cast<size_t>(p % kTrackCap);
            buf[0][idx] += l[i] * gain;
            buf[1][idx] += r[i] * gain;
        }
    }

    void Commit(int64_t upto, size_t index, PacketRing& ring) {
        const int fs = enc->frame_size > 0 ? enc->frame_size : 1024;
        while (committed + fs <= upto) {
            AVFrame* f = av_frame_alloc();
            f->nb_samples = fs;
            f->format = AV_SAMPLE_FMT_FLTP;
            f->sample_rate = kRate;
            av_channel_layout_copy(&f->ch_layout, &enc->ch_layout);
            if (av_frame_get_buffer(f, 0) < 0) {
                av_frame_free(&f);
                return;
            }
            auto* d0 = reinterpret_cast<float*>(f->data[0]);
            auto* d1 = channels > 1 ? reinterpret_cast<float*>(f->data[1]) : nullptr;
            for (int i = 0; i < fs; ++i) {
                const size_t idx = static_cast<size_t>((committed + i) % kTrackCap);
                const float l = std::clamp(buf[0][idx], -1.f, 1.f), r = std::clamp(buf[1][idx], -1.f, 1.f);
                if (d1) {
                    d0[i] = l;
                    d1[i] = r;
                } else {
                    d0[i] = 0.5f * (l + r);
                }
                buf[0][idx] = buf[1][idx] = 0.f;
            }
            f->pts = committed - basePos;
            committed += fs;
            int ret = avcodec_send_frame(enc, f);
            av_frame_free(&f);
            if (ret < 0) {
                Log("avcodec_send_frame(%s): %s", title.c_str(), AvErr(ret).c_str());
                continue;
            }
            for (;;) {
                AVPacket* pkt = av_packet_alloc();
                if (avcodec_receive_packet(enc, pkt) < 0) {
                    av_packet_free(&pkt);
                    break;
                }
                ring.PushAudio(index, WrapPacket(pkt), PosToUs(basePos + pkt->pts));
            }
        }
    }
};

// --- Source: one WASAPI capture stream placed on the shared timeline ---------------------------

struct Source {
    std::string label;
    DWORD pid = 0;
    Category cat = kDesktop;
    float gain = 1.f;
    ComPtr<IAudioClient> client;
    ComPtr<IAudioCaptureClient> cap;
    HANDLE event = nullptr;
    SwrContext* swr = nullptr;
    int inBlock = 0;
    bool anchored = false;
    int64_t nextPos = 0;  // timeline position of the next resampled sample
    bool dead = false;
    std::vector<float> l, r;

    ~Source() {
        if (client) client->Stop();
        if (event) CloseHandle(event);
        if (swr) swr_free(&swr);
    }

    bool Setup(const WAVEFORMATEX* wfx, std::string& err) {
        AVSampleFormat fmt = AV_SAMPLE_FMT_NONE;
        uint64_t mask = 0;
        WORD tag = wfx->wFormatTag;
        if (tag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
            auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wfx);
            mask = ext->dwChannelMask;
            tag = static_cast<WORD>(ext->SubFormat.Data1);  // KSDATAFORMAT_SUBTYPE_*: 1 = PCM, 3 = float
        }
        if (tag == WAVE_FORMAT_IEEE_FLOAT && wfx->wBitsPerSample == 32) fmt = AV_SAMPLE_FMT_FLT;
        else if (tag == WAVE_FORMAT_PCM && wfx->wBitsPerSample == 16) fmt = AV_SAMPLE_FMT_S16;
        else if (tag == WAVE_FORMAT_PCM && wfx->wBitsPerSample == 32) fmt = AV_SAMPLE_FMT_S32;
        if (fmt == AV_SAMPLE_FMT_NONE) {
            err = "unsupported format (tag " + std::to_string(tag) + ", " + std::to_string(wfx->wBitsPerSample) + " bit)";
            return false;
        }
        inBlock = wfx->nBlockAlign;
        AVChannelLayout in{}, out{};
        if (!(mask && av_channel_layout_from_mask(&in, mask) == 0 && in.nb_channels == wfx->nChannels)) {
            av_channel_layout_uninit(&in);
            av_channel_layout_default(&in, wfx->nChannels);
        }
        av_channel_layout_default(&out, 2);
        int ret = swr_alloc_set_opts2(&swr, &out, AV_SAMPLE_FMT_FLTP, kRate, &in, fmt,
                                      static_cast<int>(wfx->nSamplesPerSec), 0, nullptr);
        av_channel_layout_uninit(&in);
        av_channel_layout_uninit(&out);
        if (ret < 0 || (ret = swr_init(swr)) < 0) {
            err = "swresample: " + AvErr(ret);
            return false;
        }
        return true;
    }

    bool Start(std::string& err) {
        HRESULT hr = client->GetService(kIID_IAudioCaptureClient, reinterpret_cast<void**>(cap.GetAddressOf()));
        if (FAILED(hr)) {
            err = "GetService " + HrStr(hr);
            return false;
        }
        if (FAILED(hr = client->Start())) {
            err = "Start " + HrStr(hr);
            return false;
        }
        return true;
    }

    // Moves everything WASAPI has into the target track. Returns false if the stream died.
    void Drain(Track* target) {
        std::vector<uint8_t> zeros;
        for (;;) {
            UINT32 next = 0;
            HRESULT hr = cap->GetNextPacketSize(&next);
            if (FAILED(hr)) {
                Log("Audio: %s stream ended (%s)", label.c_str(), HrStr(hr).c_str());
                dead = true;
                return;
            }
            if (next == 0) return;
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD flags = 0;
            UINT64 devPos = 0, qpc = 0;
            if (FAILED(hr = cap->GetBuffer(&data, &frames, &flags, &devPos, &qpc))) {
                Log("Audio: %s GetBuffer failed (%s)", label.c_str(), HrStr(hr).c_str());
                dead = true;
                return;
            }
            // Place the packet on the timeline from its QPC stamp; small jitter is ignored so
            // consecutive packets stay sample-contiguous.
            const int64_t pktPos = UsToPos(qpc ? static_cast<int64_t>(qpc / 10) : NowUs());
            if (!anchored || std::llabs(pktPos - nextPos) > kReanchor) {
                nextPos = pktPos;
                anchored = true;
            }
            if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                zeros.assign(static_cast<size_t>(frames) * inBlock, 0);
                data = zeros.data();
            }
            const int outCap = swr_get_out_samples(swr, static_cast<int>(frames));
            if (outCap > 0) {
                l.resize(static_cast<size_t>(outCap));
                r.resize(static_cast<size_t>(outCap));
                uint8_t* outp[2] = {reinterpret_cast<uint8_t*>(l.data()), reinterpret_cast<uint8_t*>(r.data())};
                const uint8_t* inp[1] = {data};
                const int got = swr_convert(swr, outp, outCap, inp, static_cast<int>(frames));
                if (got > 0) {
                    if (target) target->Add(nextPos, l.data(), r.data(), got, gain);
                    nextPos += got;
                }
            }
            cap->ReleaseBuffer(frames);
        }
    }
};

std::unique_ptr<Source> OpenAppSource(DWORD pid, const std::wstring& exe, std::string& err) {
    auto s = std::make_unique<Source>();
    s->pid = pid;
    s->label = ToUtf8(exe) + " (" + std::to_string(pid) + ")";
    HRESULT hr = ActivateProcessLoopback(pid, true, s->client);
    if (FAILED(hr)) {
        err = "activate " + HrStr(hr);
        return nullptr;
    }
    // Process loopback has no mix format; ask for 48 kHz stereo float and let WASAPI convert.
    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = kRate;
    wfx.wBitsPerSample = 32;
    wfx.nBlockAlign = 8;
    wfx.nAvgBytesPerSec = kRate * 8;
    const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    hr = s->client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2'000'000, 0, &wfx, nullptr);
    if (FAILED(hr)) {  // some builds only take integer PCM here
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = 4;
        wfx.nAvgBytesPerSec = kRate * 4;
        hr = s->client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2'000'000, 0, &wfx, nullptr);
    }
    if (FAILED(hr)) {
        err = "Initialize " + HrStr(hr);
        return nullptr;
    }
    s->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);  // required by EVENTCALLBACK; we poll anyway
    if (FAILED(hr = s->client->SetEventHandle(s->event))) {
        err = "SetEventHandle " + HrStr(hr);
        return nullptr;
    }
    if (!s->Setup(&wfx, err) || !s->Start(err)) return nullptr;
    return s;
}

// Endpoint capture: loopback of an output device, or a microphone.
std::unique_ptr<Source> OpenEndpointSource(EDataFlow flow, const std::wstring& deviceId, std::string& err) {
    ComPtr<IMMDeviceEnumerator> en;
    HRESULT hr = CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator,
                                  reinterpret_cast<void**>(en.GetAddressOf()));
    if (FAILED(hr)) {
        err = "MMDeviceEnumerator " + HrStr(hr);
        return nullptr;
    }
    ComPtr<IMMDevice> dev;
    if (!deviceId.empty()) hr = en->GetDevice(deviceId.c_str(), &dev);
    if (deviceId.empty() || FAILED(hr)) hr = en->GetDefaultAudioEndpoint(flow, eConsole, &dev);
    if (FAILED(hr)) {
        err = std::string(flow == eCapture ? "no microphone " : "no output device ") + HrStr(hr);
        return nullptr;
    }
    auto s = std::make_unique<Source>();
    s->label = flow == eCapture ? "microphone" : "desktop (device loopback)";
    if (FAILED(hr = dev->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(s->client.GetAddressOf())))) {
        err = "Activate " + HrStr(hr);
        return nullptr;
    }
    WAVEFORMATEX* raw = nullptr;
    if (FAILED(hr = s->client->GetMixFormat(&raw))) {
        err = "GetMixFormat " + HrStr(hr);
        return nullptr;
    }
    std::unique_ptr<WAVEFORMATEX, decltype(&CoTaskMemFree)> wfx(raw, &CoTaskMemFree);
    hr = s->client->Initialize(AUDCLNT_SHAREMODE_SHARED, flow == eRender ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0, 10'000'000, 0,
                               wfx.get(), nullptr);
    if (FAILED(hr)) {
        err = "Initialize " + HrStr(hr);
        return nullptr;
    }
    if (!s->Setup(wfx.get(), err) || !s->Start(err)) return nullptr;
    return s;
}

const wchar_t* kNeverGame[] = {
    L"explorer.exe", L"chrome.exe", L"msedge.exe", L"firefox.exe", L"brave.exe", L"opera.exe", L"vivaldi.exe",
    L"vlc.exe", L"mpv.exe", L"mpc-hc64.exe", L"mpc-be64.exe", L"potplayermini64.exe", L"applicationframehost.exe",
    L"searchhost.exe", L"startmenuexperiencehost.exe", L"shellexperiencehost.exe", L"lockapp.exe",
    L"textinputhost.exe", L"obs64.exe", L"steam.exe", L"steamwebhelper.exe",
};

}  // namespace

// ------------------------------------------------------------------------------------------------

struct AudioEngine::Impl {
    Config cfg;
    DWORD selfPid = GetCurrentProcessId();
    std::vector<std::unique_ptr<Track>> tracks;
    int trackOf[kCategoryCount] = {-1, -1, -1, -1};

    bool perApp = true;  // process loopback available
    std::map<DWORD, std::unique_ptr<Source>> apps;
    std::map<DWORD, int64_t> retryAfter;  // pid -> NowUs() before which we don't retry activation
    std::set<DWORD> loggedSkips;
    std::unique_ptr<Source> endpoint;  // fallback desktop capture
    std::unique_ptr<Source> mic;

    DWORD gamePid = 0;
    std::wstring gameExe;
    int64_t lastScan = 0, lastGameCheck = 0, lastEndpointTry = 0, lastMicTry = 0;

    Track* TrackFor(Category c) { return trackOf[c] >= 0 ? tracks[static_cast<size_t>(trackOf[c])].get() : nullptr; }

    void OpenMic() {
        lastMicTry = NowUs();
        std::string err;
        mic = OpenEndpointSource(eCapture, cfg.micDevice, err);
        if (!mic) {
            Log("Audio: microphone unavailable: %s", err.c_str());
            return;
        }
        mic->cat = kMic;
        mic->gain = cfg.micVolume / 100.f;
        Log("Audio: microphone -> %s (volume %d%%)", tracks[static_cast<size_t>(trackOf[kMic])]->title.c_str(),
            cfg.micVolume);
    }

    void OpenEndpoint() {
        lastEndpointTry = NowUs();
        std::string err;
        endpoint = OpenEndpointSource(eRender, L"", err);
        if (!endpoint) {
            Log("Audio: device loopback unavailable: %s", err.c_str());
            return;
        }
        endpoint->cat = kDesktop;
        Log("Audio: device loopback -> %s (per-app capture unavailable; the clipper's own sounds will be recorded)",
            TrackFor(kDesktop)->title.c_str());
    }

    void DetectGame() {
        lastGameCheck = NowUs();
        if (gamePid && !ProcessAlive(gamePid)) {
            Log("Audio: game %s exited", ToUtf8(gameExe).c_str());
            gamePid = 0;
            gameExe.clear();
            lastScan = 0;  // re-route now
        }
        HWND fg = GetForegroundWindow();
        DWORD pid = 0;
        if (!fg || !GetWindowThreadProcessId(fg, &pid) || !pid || pid == selfPid || pid == gamePid) return;
        const std::wstring exe = ExeOfPid(pid);
        if (exe.empty()) return;
        const bool listed = Contains(cfg.gameApps, exe);
        if (!listed) {
            if (NameMatches(cfg.voiceApps, exe) || NameMatches(cfg.blacklist, exe)) return;
            for (auto* n : kNeverGame)
                if (exe == n) return;
            // Fullscreen (exclusive or borderless): the window covers its whole monitor.
            RECT wr;
            MONITORINFO mi{sizeof(mi)};
            if (!GetWindowRect(fg, &wr) || !GetMonitorInfoW(MonitorFromWindow(fg, MONITOR_DEFAULTTONEAREST), &mi)) return;
            const RECT& m = mi.rcMonitor;
            if (!(wr.left <= m.left && wr.top <= m.top && wr.right >= m.right && wr.bottom >= m.bottom)) return;
        }
        gamePid = pid;
        gameExe = exe;
        Log("Audio: game is %s (pid %lu)%s", ToUtf8(exe).c_str(), static_cast<unsigned long>(pid),
            listed ? " [game_apps]" : " [fullscreen]");
        lastScan = 0;
    }

    void ScanSessions() {
        lastScan = NowUs();
        const ProcTable pt = ProcTable::Take();
        const std::set<DWORD> sessions = SessionPids();

        std::set<DWORD> gameAncestors;
        for (DWORD p = pt.Parent(gamePid); gamePid && p && gameAncestors.size() < 32; p = pt.Parent(p))
            gameAncestors.insert(p);

        std::map<DWORD, Category> desired;
        for (DWORD pid : sessions) {
            const std::wstring exe = pt.Exe(pid);
            if (exe.empty() || pt.InTree(pid, selfPid)) continue;
            // Capturing a game's ancestor (e.g. steam.exe) would capture the whole game too.
            if (gameAncestors.count(pid)) {
                if (loggedSkips.insert(pid).second)
                    Log("Audio: not capturing %s separately (it launched the game; its tree contains the game)",
                        ToUtf8(exe).c_str());
                continue;
            }
            const bool game = (gamePid && pt.InTree(pid, gamePid)) || pt.TreeExeIn(pid, cfg.gameApps);
            if (!game && NameMatches(cfg.blacklist, exe)) continue;
            desired[pid] = game ? kGame : NameMatches(cfg.voiceApps, exe) ? kVoice : kDesktop;
        }
        // A tree capture already covers descendants; capturing them too would double their audio.
        for (auto it = desired.begin(); it != desired.end();) {
            bool covered = false;
            for (DWORD p = pt.Parent(it->first), d = 0; p && d < 32; p = pt.Parent(p), ++d)
                if (desired.count(p)) covered = true;
            it = covered ? desired.erase(it) : std::next(it);
        }

        for (auto it = apps.begin(); it != apps.end();) {
            if (!desired.count(it->first)) {
                Log("Audio: - %s", it->second->label.c_str());
                it = apps.erase(it);
            } else {
                ++it;
            }
        }
        const int64_t now = NowUs();
        for (const auto& [pid, cat] : desired) {
            auto it = apps.find(pid);
            if (it != apps.end()) {
                if (it->second->cat != cat) {
                    Log("Audio: %s -> %s", it->second->label.c_str(), kCategoryName[cat]);
                    it->second->cat = cat;
                }
                continue;
            }
            auto rt = retryAfter.find(pid);
            if (rt != retryAfter.end() && now < rt->second) continue;
            std::string err;
            auto src = OpenAppSource(pid, pt.Exe(pid), err);
            if (!src) {
                Log("Audio: can't capture %s (%lu): %s", ToUtf8(pt.Exe(pid)).c_str(), static_cast<unsigned long>(pid),
                    err.c_str());
                retryAfter[pid] = now + 10'000'000;
                continue;
            }
            src->cat = cat;
            Log("Audio: + %s -> %s", src->label.c_str(), TrackFor(cat) ? TrackFor(cat)->title.c_str() : "(none)");
            apps[pid] = std::move(src);
        }
    }
};

AudioEngine::AudioEngine() : impl_(std::make_unique<Impl>()) {}
AudioEngine::~AudioEngine() = default;

bool AudioEngine::Init(const Config& cfg, std::string& err) {
    Impl& m = *impl_;
    m.cfg = cfg;
    const int64_t start = UsToPos(NowUs());

    auto addTrack = [&](const char* title, int ch, int bitrate) {
        auto t = std::make_unique<Track>();
        if (!t->Open(title, ch, bitrate, start, err)) return -1;
        m.tracks.push_back(std::move(t));
        return static_cast<int>(m.tracks.size()) - 1;
    };
    if (cfg.audioSeparate) {
        if ((m.trackOf[kGame] = addTrack("Game", 2, 192000)) < 0) return false;
        if ((m.trackOf[kVoice] = addTrack("Voice chat", 2, 128000)) < 0) return false;
        if ((m.trackOf[kDesktop] = addTrack("Desktop", 2, 128000)) < 0) return false;
        if (cfg.mic && (m.trackOf[kMic] = addTrack("Microphone", 1, 96000)) < 0) return false;
    } else {
        const int mix = addTrack("Mix", 2, 192000);
        if (mix < 0) return false;
        for (int& t : m.trackOf) t = mix;
        if (!cfg.mic) m.trackOf[kMic] = -1;
    }

    // Is per-app capture available? Activating include-mode on ourselves is a harmless probe.
    ComPtr<IAudioClient> probe;
    const HRESULT hr = ActivateProcessLoopback(m.selfPid, true, probe);
    m.perApp = SUCCEEDED(hr);
    if (m.perApp) {
        Log("Audio: per-app capture, %s", cfg.audioSeparate ? "separate tracks (Game / Voice chat / Desktop / Mic)"
                                                            : "single mixed track");
        m.DetectGame();
        m.ScanSessions();
    } else {
        Log("Audio: per-app capture unavailable (%s, needs Windows 10 2004+)", HrStr(hr).c_str());
        m.OpenEndpoint();
    }
    if (cfg.mic) m.OpenMic();
    return true;
}

void AudioEngine::Poll(PacketRing& ring) {
    Impl& m = *impl_;
    const int64_t now = NowUs();

    if (m.perApp) {
        if (now - m.lastGameCheck > 250'000) m.DetectGame();
        if (now - m.lastScan > 1'000'000) m.ScanSessions();
    } else if (!m.endpoint && now - m.lastEndpointTry > 1'000'000) {
        m.OpenEndpoint();
    }
    if (m.cfg.mic && !m.mic && now - m.lastMicTry > 3'000'000) m.OpenMic();

    for (auto it = m.apps.begin(); it != m.apps.end();) {
        it->second->Drain(m.TrackFor(it->second->cat));
        it = it->second->dead ? m.apps.erase(it) : std::next(it);
    }
    if (m.endpoint) {
        m.endpoint->Drain(m.TrackFor(kDesktop));
        if (m.endpoint->dead) m.endpoint.reset();
    }
    if (m.mic) {
        m.mic->Drain(m.TrackFor(kMic));
        if (m.mic->dead) m.mic.reset();
    }

    const int64_t upto = UsToPos(now) - kCommitLag;
    for (size_t i = 0; i < m.tracks.size(); ++i) m.tracks[i]->Commit(upto, i, ring);
}

std::vector<StreamDesc> AudioEngine::Tracks() const {
    std::vector<StreamDesc> out;
    for (const auto& t : impl_->tracks) out.push_back({t->params, {1, kRate}, t->title});
    return out;
}

std::vector<std::wstring> ListAudioApps() {
    std::set<std::wstring> names;
    const DWORD self = GetCurrentProcessId();
    for (DWORD pid : SessionPids()) {
        if (pid == self) continue;
        std::wstring exe = ExeOfPid(pid);
        if (!exe.empty()) names.insert(exe);
    }
    return {names.begin(), names.end()};
}

std::vector<AudioDevice> ListMicrophones() {
    std::vector<AudioDevice> out;
    ComPtr<IMMDeviceEnumerator> en;
    ComPtr<IMMDeviceCollection> devs;
    if (FAILED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator,
                                reinterpret_cast<void**>(en.GetAddressOf()))) ||
        FAILED(en->EnumAudioEndpoints(eCapture, DEVICE_STATE_ACTIVE, &devs)))
        return out;
    UINT n = 0;
    devs->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        ComPtr<IMMDevice> dev;
        LPWSTR id = nullptr;
        if (FAILED(devs->Item(i, &dev)) || FAILED(dev->GetId(&id))) continue;
        AudioDevice d;
        d.id = id;
        CoTaskMemFree(id);
        ComPtr<IPropertyStore> props;
        PROPVARIANT pv;
        PropVariantInit(&pv);
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props)) && SUCCEEDED(props->GetValue(kPKEY_Device_FriendlyName, &pv)) &&
            pv.vt == VT_LPWSTR)
            d.name = pv.pwszVal;
        PropVariantClear(&pv);
        if (d.name.empty()) d.name = d.id;
        out.push_back(std::move(d));
    }
    return out;
}

}  // namespace sc
