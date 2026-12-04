#include "audio_pipeline.h"

#include <mmreg.h>

#include <cstring>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/audio_fifo.h>
#include <libavutil/channel_layout.h>
#include <libavutil/opt.h>
#include <libswresample/swresample.h>
}

namespace sc {

namespace {

// Defined locally so we don't depend on uuid.lib / INITGUID ordering across toolchains.
const CLSID kCLSID_MMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID kIID_IMMDeviceEnumerator = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const IID kIID_IAudioClient = {0x1CB9AD4C, 0xDBFA, 0x4C32, {0xB1, 0x78, 0xC2, 0xF5, 0x68, 0xA7, 0x03, 0xB2}};
const IID kIID_IAudioCaptureClient = {0xC8ADBD64, 0xE71E, 0x48A0, {0xA4, 0xDE, 0x18, 0x5C, 0x39, 0x5C, 0xD3, 0x17}};
const IID kIID_IAudioRenderClient = {0xF294ACFC, 0x3146, 0x4483, {0xA7, 0xBF, 0xAD, 0xDC, 0xA7, 0xC2, 0x60, 0xE2}};

constexpr int64_t kGapToleranceUs = 30'000;
constexpr int64_t kMaxSilenceFillUs = 30'000'000;
constexpr int64_t kSilenceFillLagUs = 200'000;  // real packets arrive within ~20 ms; beyond this, nothing is playing

struct CoTaskFree {
    void operator()(void* p) const { CoTaskMemFree(p); }
};

std::wstring DefaultRenderId() {
    ComPtr<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator,
                                reinterpret_cast<void**>(en.GetAddressOf()))))
        return {};
    ComPtr<IMMDevice> dev;
    if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) return {};
    LPWSTR id = nullptr;
    if (FAILED(dev->GetId(&id))) return {};
    std::wstring s(id);
    CoTaskMemFree(id);
    return s;
}

std::wstring DeviceId(IMMDevice* dev) {
    LPWSTR id = nullptr;
    if (!dev || FAILED(dev->GetId(&id))) return {};
    std::wstring s(id);
    CoTaskMemFree(id);
    return s;
}

}  // namespace

AudioPipeline::~AudioPipeline() {
    CloseDevice();
    if (fifo_) av_audio_fifo_free(fifo_);
    if (enc_) avcodec_free_context(&enc_);
}

bool AudioPipeline::Init(std::string& err) {
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_AAC);
    if (!codec) {
        err = "AAC encoder missing";
        return false;
    }
    enc_ = avcodec_alloc_context3(codec);
    enc_->sample_rate = kRate;
    enc_->sample_fmt = AV_SAMPLE_FMT_FLTP;
    av_channel_layout_default(&enc_->ch_layout, 2);
    enc_->bit_rate = 192000;
    enc_->time_base = {1, kRate};
    enc_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    int ret = avcodec_open2(enc_, codec, nullptr);
    if (ret < 0) {
        err = "Opening AAC encoder failed: " + AvErr(ret);
        return false;
    }
    params_ = CodecParPtr(avcodec_parameters_alloc(), [](AVCodecParameters* p) { avcodec_parameters_free(&p); });
    avcodec_parameters_from_context(params_.get(), enc_);

    fifo_ = av_audio_fifo_alloc(AV_SAMPLE_FMT_FLTP, 2, kRate);
    if (!fifo_) {
        err = "av_audio_fifo_alloc failed";
        return false;
    }
    return OpenDevice(err);
}

bool AudioPipeline::OpenDevice(std::string& err) {
    CloseDevice();
    lastReopenUs_ = NowUs();
    if (!processModeUnavailable_) {
        std::string perr;
        if (OpenProcessLoopback(perr)) return true;
        processModeUnavailable_ = true;  // don't retry on every reopen
        Log("Audio: process loopback unavailable (%s); falling back to device loopback, "
            "so the clipper's own sounds will be recorded",
            perr.c_str());
        CloseDevice();
    }
    return OpenEndpointLoopback(err);
}

// --- Process loopback ------------------------------------------------------------------------

namespace {

// Mirrors audioclientactivationparams.h (not shipped by every toolchain).
struct ProcessLoopbackParams {
    DWORD targetProcessId;
    UINT32 mode;  // PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE = 1
};
struct ActivationParams {
    UINT32 type;  // AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK = 1
    ProcessLoopbackParams loopback;
};

const IID kIID_IActivateAudioInterfaceCompletionHandler = {
    0x41D949AB, 0x9862, 0x444A, {0x80, 0xF6, 0xC2, 0x61, 0x33, 0x4D, 0xA5, 0xEB}};
const IID kIID_IAgileObject = {0x94EA2B94, 0xE9CC, 0x49E0, {0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90}};

class ActivationHandler final : public IActivateAudioInterfaceCompletionHandler {
public:
    ActivationHandler() : done_(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}
    ~ActivationHandler() { CloseHandle(done_); }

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
        if (SUCCEEDED(op->GetActivateResult(&hr, &unk)) && SUCCEEDED(hr))
            hr = unk.As(&client);
        result = hr;
        SetEvent(done_);
        return S_OK;
    }

    HANDLE done_;
    HRESULT result = E_PENDING;
    ComPtr<IAudioClient> client;

private:
    LONG refs_ = 1;
};

}  // namespace

bool AudioPipeline::OpenProcessLoopback(std::string& err) {
    ActivationParams params{};
    params.type = 1;
    params.loopback.targetProcessId = GetCurrentProcessId();
    params.loopback.mode = 1;  // everything EXCEPT this process tree

    PROPVARIANT pv{};
    pv.vt = VT_BLOB;
    pv.blob.cbSize = sizeof(params);
    pv.blob.pBlobData = reinterpret_cast<BYTE*>(&params);

    ComPtr<ActivationHandler> handler;
    handler.Attach(new ActivationHandler());
    ComPtr<IActivateAudioInterfaceAsyncOperation> op;
    HRESULT hr = ActivateAudioInterfaceAsync(L"VAD\\Process_Loopback", kIID_IAudioClient, &pv, handler.Get(), &op);
    if (FAILED(hr)) {
        err = "ActivateAudioInterfaceAsync " + HrStr(hr);
        return false;
    }
    if (WaitForSingleObject(handler->done_, 5000) != WAIT_OBJECT_0) {
        err = "activation timed out";
        return false;
    }
    if (FAILED(handler->result)) {
        err = "activation " + HrStr(handler->result);
        return false;
    }
    captureClient_ = handler->client;

    // Process loopback has no mix format; ask for 48 kHz stereo float and let WASAPI convert.
    WAVEFORMATEX wfx{};
    wfx.wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    wfx.nChannels = 2;
    wfx.nSamplesPerSec = kRate;
    wfx.wBitsPerSample = 32;
    wfx.nBlockAlign = static_cast<WORD>(wfx.nChannels * wfx.wBitsPerSample / 8);
    wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
    AVSampleFormat fmt = AV_SAMPLE_FMT_FLT;

    const DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                        AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    hr = captureClient_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2'000'000, 0, &wfx, nullptr);
    if (FAILED(hr)) {  // some builds only take integer PCM here
        wfx.wFormatTag = WAVE_FORMAT_PCM;
        wfx.wBitsPerSample = 16;
        wfx.nBlockAlign = static_cast<WORD>(wfx.nChannels * 2);
        wfx.nAvgBytesPerSec = wfx.nSamplesPerSec * wfx.nBlockAlign;
        fmt = AV_SAMPLE_FMT_S16;
        hr = captureClient_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 2'000'000, 0, &wfx, nullptr);
    }
    if (FAILED(hr)) {
        err = "Initialize " + HrStr(hr);
        return false;
    }
    captureEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (FAILED(hr = captureClient_->SetEventHandle(captureEvent_))) {
        err = "SetEventHandle " + HrStr(hr);
        return false;
    }
    if (FAILED(hr = captureClient_->GetService(kIID_IAudioCaptureClient, reinterpret_cast<void**>(capture_.GetAddressOf())))) {
        err = "GetService " + HrStr(hr);
        return false;
    }
    if (!SetupResampler(kRate, 2, wfx.nBlockAlign, fmt, AV_CH_LAYOUT_STEREO, err)) return false;
    if (FAILED(hr = captureClient_->Start())) {
        err = "Start " + HrStr(hr);
        return false;
    }
    processMode_ = true;
    Log("Audio: process loopback (all apps except this one), 48 kHz stereo %s -> AAC 192 kb/s",
        av_get_sample_fmt_name(fmt));
    return true;
}

// --- Endpoint loopback (fallback) --------------------------------------------------------------

bool AudioPipeline::OpenEndpointLoopback(std::string& err) {
    processMode_ = false;
    ComPtr<IMMDeviceEnumerator> en;
    HRESULT hr = CoCreateInstance(kCLSID_MMDeviceEnumerator, nullptr, CLSCTX_ALL, kIID_IMMDeviceEnumerator,
                                  reinterpret_cast<void**>(en.GetAddressOf()));
    if (FAILED(hr)) {
        err = "MMDeviceEnumerator failed " + HrStr(hr);
        return false;
    }
    hr = en->GetDefaultAudioEndpoint(eRender, eConsole, &device_);
    if (FAILED(hr)) {
        err = "No default audio output device " + HrStr(hr);
        return false;
    }

    hr = device_->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr, reinterpret_cast<void**>(captureClient_.GetAddressOf()));
    if (FAILED(hr)) {
        err = "Activate(IAudioClient) failed " + HrStr(hr);
        return false;
    }
    WAVEFORMATEX* raw = nullptr;
    hr = captureClient_->GetMixFormat(&raw);
    if (FAILED(hr)) {
        err = "GetMixFormat failed " + HrStr(hr);
        return false;
    }
    std::unique_ptr<WAVEFORMATEX, CoTaskFree> wfx(raw);

    // Work out the sample format FFmpeg should read.
    AVSampleFormat inFmt = AV_SAMPLE_FMT_NONE;
    uint64_t channelMask = 0;
    WORD tag = wfx->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE && wfx->cbSize >= 22) {
        auto* ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(wfx.get());
        channelMask = ext->dwChannelMask;
        // KSDATAFORMAT_SUBTYPE_* GUIDs differ only in Data1: 1 = PCM, 3 = IEEE float.
        tag = static_cast<WORD>(ext->SubFormat.Data1);
    }
    if (tag == WAVE_FORMAT_IEEE_FLOAT && wfx->wBitsPerSample == 32) inFmt = AV_SAMPLE_FMT_FLT;
    else if (tag == WAVE_FORMAT_PCM && wfx->wBitsPerSample == 16) inFmt = AV_SAMPLE_FMT_S16;
    else if (tag == WAVE_FORMAT_PCM && wfx->wBitsPerSample == 32) inFmt = AV_SAMPLE_FMT_S32;
    if (inFmt == AV_SAMPLE_FMT_NONE) {
        err = "Unsupported mix format (tag " + std::to_string(tag) + ", " + std::to_string(wfx->wBitsPerSample) + " bit)";
        return false;
    }

    constexpr REFERENCE_TIME kBuffer = 10'000'000;  // 1 s, generous so a stalled thread doesn't drop audio
    hr = captureClient_->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, kBuffer, 0, wfx.get(), nullptr);
    if (FAILED(hr)) {
        err = "Loopback Initialize failed " + HrStr(hr);
        return false;
    }
    hr = captureClient_->GetService(kIID_IAudioCaptureClient, reinterpret_cast<void**>(capture_.GetAddressOf()));
    if (FAILED(hr)) {
        err = "GetService(IAudioCaptureClient) failed " + HrStr(hr);
        return false;
    }

    // Silent keep-alive stream on the same endpoint.
    if (SUCCEEDED(device_->Activate(kIID_IAudioClient, CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(renderClient_.GetAddressOf()))) &&
        SUCCEEDED(renderClient_->Initialize(AUDCLNT_SHAREMODE_SHARED, 0, kBuffer / 10, 0, wfx.get(), nullptr)) &&
        SUCCEEDED(renderClient_->GetService(kIID_IAudioRenderClient, reinterpret_cast<void**>(render_.GetAddressOf()))) &&
        SUCCEEDED(renderClient_->GetBufferSize(&renderBufferFrames_))) {
        BYTE* buf = nullptr;
        if (SUCCEEDED(render_->GetBuffer(renderBufferFrames_, &buf)))
            render_->ReleaseBuffer(renderBufferFrames_, AUDCLNT_BUFFERFLAGS_SILENT);
        renderClient_->Start();
    } else {
        Log("Audio: silent keep-alive stream unavailable; gaps will be filled from timestamps");
        render_.Reset();
        renderClient_.Reset();
    }

    if (!SetupResampler(static_cast<int>(wfx->nSamplesPerSec), wfx->nChannels, wfx->nBlockAlign, inFmt, channelMask, err))
        return false;

    hr = captureClient_->Start();
    if (FAILED(hr)) {
        err = "Loopback Start failed " + HrStr(hr);
        return false;
    }
    Log("Audio: device loopback %d Hz, %d ch, %s -> AAC 48 kHz stereo 192 kb/s", inRate_, inChannels_,
        av_get_sample_fmt_name(inFmt));
    return true;
}

bool AudioPipeline::SetupResampler(int rate, int channels, int blockAlign, AVSampleFormat fmt, uint64_t mask,
                                   std::string& err) {
    const int oldRate = inRate_;
    inRate_ = rate;
    inChannels_ = channels;
    inBlockAlign_ = blockAlign;
    if (oldRate && oldRate != inRate_) inFramesSinceAnchor_ = inFramesSinceAnchor_ * inRate_ / oldRate;

    AVChannelLayout inLayout{};
    if (!(mask && av_channel_layout_from_mask(&inLayout, mask) == 0 && inLayout.nb_channels == channels)) {
        av_channel_layout_uninit(&inLayout);
        av_channel_layout_default(&inLayout, channels);
    }
    int ret = swr_alloc_set_opts2(&swr_, &enc_->ch_layout, AV_SAMPLE_FMT_FLTP, kRate, &inLayout, fmt, rate, 0, nullptr);
    av_channel_layout_uninit(&inLayout);
    if (ret < 0 || (ret = swr_init(swr_)) < 0) {
        err = "swresample init failed: " + AvErr(ret);
        return false;
    }
    return true;
}

void AudioPipeline::CloseDevice() {
    if (captureClient_) captureClient_->Stop();
    if (renderClient_) renderClient_->Stop();
    capture_.Reset();
    captureClient_.Reset();
    render_.Reset();
    renderClient_.Reset();
    device_.Reset();
    if (captureEvent_) CloseHandle(captureEvent_);
    captureEvent_ = nullptr;
    if (swr_) swr_free(&swr_);
}

void AudioPipeline::Feed(const uint8_t* data, UINT32 frames, bool silent) {
    if (!frames || !swr_) return;
    std::vector<uint8_t> zeros;
    if (silent || !data) {
        zeros.assign(static_cast<size_t>(frames) * inBlockAlign_, 0);
        data = zeros.data();
    }
    const int outCap = swr_get_out_samples(swr_, static_cast<int>(frames));
    if (outCap <= 0) return;
    uint8_t** out = nullptr;
    if (av_samples_alloc_array_and_samples(&out, nullptr, 2, outCap, AV_SAMPLE_FMT_FLTP, 0) < 0) return;
    const uint8_t* in[1] = {data};
    const int got = swr_convert(swr_, out, outCap, in, static_cast<int>(frames));
    if (got > 0) av_audio_fifo_write(fifo_, reinterpret_cast<void**>(out), got);
    av_freep(&out[0]);
    av_freep(&out);
    inFramesSinceAnchor_ += frames;
}

void AudioPipeline::FeedSilence(int64_t inFrames) {
    while (inFrames > 0) {
        const UINT32 chunk = static_cast<UINT32>(std::min<int64_t>(inFrames, inRate_ / 10));
        Feed(nullptr, chunk, true);
        inFrames -= chunk;
    }
}

void AudioPipeline::EncodeAvailable(PacketRing& ring, bool /*flush*/) {
    const int frameSize = enc_->frame_size > 0 ? enc_->frame_size : 1024;
    while (av_audio_fifo_size(fifo_) >= frameSize) {
        AVFrame* f = av_frame_alloc();
        f->nb_samples = frameSize;
        f->format = AV_SAMPLE_FMT_FLTP;
        f->sample_rate = kRate;
        av_channel_layout_copy(&f->ch_layout, &enc_->ch_layout);
        if (av_frame_get_buffer(f, 0) < 0) {
            av_frame_free(&f);
            return;
        }
        av_audio_fifo_read(fifo_, reinterpret_cast<void**>(f->data), frameSize);
        f->pts = samplesEncoded_;
        samplesEncoded_ += frameSize;
        int ret = avcodec_send_frame(enc_, f);
        av_frame_free(&f);
        if (ret < 0) {
            Log("avcodec_send_frame(audio): %s", AvErr(ret).c_str());
            return;
        }
        for (;;) {
            AVPacket* pkt = av_packet_alloc();
            ret = avcodec_receive_packet(enc_, pkt);
            if (ret < 0) {
                av_packet_free(&pkt);
                break;
            }
            const int64_t tsUs = anchorUs_ + av_rescale_q(pkt->pts, enc_->time_base, {1, 1000000});
            ring.PushAudio(WrapPacket(pkt), tsUs);
        }
    }
}

void AudioPipeline::Poll(PacketRing& ring) {
    const int64_t now = NowUs();

    // Follow the default output device (e.g. switching to a headset). Process loopback isn't
    // tied to one endpoint, so this only applies to the fallback mode.
    if (capture_ && !processMode_ && now - lastReopenUs_ > 2'000'000) {
        lastReopenUs_ = now;
        const std::wstring def = DefaultRenderId();
        if (!def.empty() && def != DeviceId(device_.Get())) {
            Log("Audio: default output device changed, reopening");
            CloseDevice();
        }
    }
    if (!capture_) {
        if (now - lastReopenUs_ < 1'000'000) return;
        std::string err;
        if (!OpenDevice(err)) {
            Log("Audio: reopen failed: %s", err.c_str());
            CloseDevice();
            return;
        }
    }

    // Keep the silent render stream topped up.
    if (render_) {
        UINT32 padding = 0;
        if (SUCCEEDED(renderClient_->GetCurrentPadding(&padding)) && padding < renderBufferFrames_) {
            const UINT32 n = renderBufferFrames_ - padding;
            BYTE* buf = nullptr;
            if (SUCCEEDED(render_->GetBuffer(n, &buf))) render_->ReleaseBuffer(n, AUDCLNT_BUFFERFLAGS_SILENT);
        }
    }

    for (;;) {
        UINT32 next = 0;
        HRESULT hr = capture_->GetNextPacketSize(&next);
        if (FAILED(hr)) {
            Log("Audio: capture error %s, will reopen", HrStr(hr).c_str());
            CloseDevice();
            break;
        }
        if (next == 0) break;

        BYTE* data = nullptr;
        UINT32 frames = 0;
        DWORD flags = 0;
        UINT64 devPos = 0, qpc100ns = 0;
        hr = capture_->GetBuffer(&data, &frames, &flags, &devPos, &qpc100ns);
        if (FAILED(hr)) {
            Log("Audio: GetBuffer error %s, will reopen", HrStr(hr).c_str());
            CloseDevice();
            break;
        }

        const int64_t pktUs = qpc100ns ? static_cast<int64_t>(qpc100ns / 10) : NowUs();
        if (!anchored_) {
            anchored_ = true;
            anchorUs_ = pktUs;
            inFramesSinceAnchor_ = 0;
        } else if (qpc100ns) {
            const int64_t expectedUs = anchorUs_ + inFramesSinceAnchor_ * 1'000'000 / inRate_;
            const int64_t diff = pktUs - expectedUs;
            if (diff > kGapToleranceUs && diff <= kMaxSilenceFillUs) {
                FeedSilence(diff * inRate_ / 1'000'000);  // fill dropouts / device switches
            } else if (diff > kMaxSilenceFillUs || diff < -kGapToleranceUs) {
                Log("Audio: re-anchoring clock by %lld ms", static_cast<long long>(diff / 1000));
                anchorUs_ += diff;  // clock drift or a very long outage
            }
        }

        Feed(data, frames, (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0);
        capture_->ReleaseBuffer(frames);
    }

    // Process loopback delivers nothing while every app is silent. Synthesize silence up to
    // shortly before "now" so the audio track stays continuous and clips end with audio.
    if (capture_) {
        if (!anchored_) {
            anchored_ = true;
            anchorUs_ = now;
            inFramesSinceAnchor_ = 0;
        }
        const int64_t lagUs = now - (anchorUs_ + inFramesSinceAnchor_ * 1'000'000 / inRate_);
        if (lagUs > kSilenceFillLagUs) FeedSilence((lagUs - kSilenceFillLagUs / 2) * inRate_ / 1'000'000);
    }

    EncodeAvailable(ring, false);
}

}  // namespace sc
