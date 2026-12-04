#include "video_pipeline.h"

#include <dxgi1_5.h>

#include <algorithm>
#include <iterator>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/opt.h>
}

namespace sc {

namespace {

struct OutputCandidate {
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIOutput> output;
    DXGI_OUTPUT_DESC desc{};
    bool primary = false;
};

std::vector<OutputCandidate> EnumerateOutputs() {
    std::vector<OutputCandidate> list;
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return list;

    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; ++o) {
            OutputCandidate c;
            c.adapter = adapter;
            c.output = output;
            output->GetDesc(&c.desc);
            MONITORINFO mi{sizeof(mi)};
            if (GetMonitorInfoW(c.desc.Monitor, &mi)) c.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
            if (c.desc.AttachedToDesktop) list.push_back(std::move(c));
            output.Reset();
        }
        adapter.Reset();
    }
    std::stable_sort(list.begin(), list.end(),
                     [](const OutputCandidate& x, const OutputCandidate& y) { return x.primary && !y.primary; });
    return list;
}

int EvenDown(int v) { return std::max(2, v & ~1); }

}  // namespace

std::vector<std::wstring> ListMonitors() {
    std::vector<std::wstring> names;
    const auto outputs = EnumerateOutputs();
    for (size_t i = 0; i < outputs.size(); ++i) {
        const RECT& r = outputs[i].desc.DesktopCoordinates;
        std::wstring dev = outputs[i].desc.DeviceName;  // \\.\DISPLAY1
        const size_t bs = dev.find_last_of(L'\\');
        if (bs != std::wstring::npos) dev = dev.substr(bs + 1);
        names.push_back(std::to_wstring(i + 1) + L": " + std::to_wstring(r.right - r.left) + L"x" +
                        std::to_wstring(r.bottom - r.top) + L"  " + dev + (outputs[i].primary ? L"  (primary)" : L""));
    }
    return names;
}

VideoPipeline::~VideoPipeline() {
    outViews_.clear();
    if (enc_) avcodec_free_context(&enc_);
    av_buffer_unref(&hwFrames_);
    av_buffer_unref(&hwDevice_);
    if (dup_) dup_.Reset();
}

bool VideoPipeline::Init(const Config& cfg, std::string& err) {
    fps_ = cfg.fps;

    auto outputs = EnumerateOutputs();
    if (outputs.empty()) {
        err = "No monitors found via DXGI.";
        return false;
    }
    const size_t idx = std::min<size_t>(static_cast<size_t>(cfg.monitor), outputs.size() - 1);
    adapter_ = outputs[idx].adapter;
    if (FAILED(outputs[idx].output.As(&output_))) {
        err = "IDXGIOutput1 unavailable (Windows 8+ required).";
        return false;
    }
    {
        DXGI_ADAPTER_DESC1 ad{};
        adapter_->GetDesc1(&ad);
        const RECT& r = outputs[idx].desc.DesktopCoordinates;
        Log("Capturing monitor %zu (%ldx%ld at %ld,%ld%s) on adapter \"%s\"", idx, r.right - r.left, r.bottom - r.top,
            r.left, r.top, outputs[idx].primary ? ", primary" : "", ToUtf8(ad.Description).c_str());
    }

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    HRESULT hr = D3D11CreateDevice(adapter_.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT, levels,
                                   static_cast<UINT>(std::size(levels)), D3D11_SDK_VERSION, &device_, nullptr,
                                   &context_);
    if (FAILED(hr)) {
        err = "D3D11CreateDevice failed " + HrStr(hr);
        return false;
    }
    if (FAILED(device_.As(&videoDevice_)) || FAILED(context_.As(&videoContext_))) {
        err = "D3D11 video interfaces unavailable.";
        return false;
    }
    {
        ComPtr<ID3D10Multithread> mt;
        if (SUCCEEDED(device_.As(&mt))) mt->SetMultithreadProtected(TRUE);
        // Let our encode work compete with the game for GPU time.
        ComPtr<IDXGIDevice> dxgiDev;
        if (SUCCEEDED(device_.As(&dxgiDev))) dxgiDev->SetGPUThreadPriority(7);
    }

    if (!CreateDuplication(err)) return false;

    // Output size: cap height, keep aspect, even dimensions for 4:2:0.
    int ow = static_cast<int>(inW_), oh = static_cast<int>(inH_);
    if (cfg.maxHeight > 0 && oh > cfg.maxHeight) {
        ow = static_cast<int>(static_cast<int64_t>(ow) * cfg.maxHeight / oh);
        oh = cfg.maxHeight;
    }
    outW_ = static_cast<UINT>(EvenDown(ow));
    outH_ = static_cast<UINT>(EvenDown(oh));

    // FFmpeg D3D11 device wrapping ours.
    hwDevice_ = av_hwdevice_ctx_alloc(AV_HWDEVICE_TYPE_D3D11VA);
    if (!hwDevice_) {
        err = "av_hwdevice_ctx_alloc failed";
        return false;
    }
    auto* devCtx = reinterpret_cast<AVHWDeviceContext*>(hwDevice_->data);
    auto* d3dCtx = static_cast<AVD3D11VADeviceContext*>(devCtx->hwctx);
    d3dCtx->device = device_.Get();
    d3dCtx->device->AddRef();  // FFmpeg releases it when the context is freed
    int ret = av_hwdevice_ctx_init(hwDevice_);
    if (ret < 0) {
        err = "av_hwdevice_ctx_init: " + AvErr(ret);
        return false;
    }

    hwFrames_ = av_hwframe_ctx_alloc(hwDevice_);
    if (!hwFrames_) {
        err = "av_hwframe_ctx_alloc failed";
        return false;
    }
    auto* fc = reinterpret_cast<AVHWFramesContext*>(hwFrames_->data);
    fc->format = AV_PIX_FMT_D3D11;
    fc->sw_format = AV_PIX_FMT_NV12;
    fc->width = static_cast<int>(outW_);
    fc->height = static_cast<int>(outH_);
    fc->initial_pool_size = 0;  // individual textures, allocated on demand and recycled
    static_cast<AVD3D11VAFramesContext*>(fc->hwctx)->BindFlags = D3D11_BIND_RENDER_TARGET;
    ret = av_hwframe_ctx_init(hwFrames_);
    if (ret < 0) {
        err = "av_hwframe_ctx_init: " + AvErr(ret);
        return false;
    }

    if (!CreateInputResources(inW_, inH_, err)) return false;
    if (!CreateEncoder(cfg, err)) return false;

    Log("Video: %ux%u -> %ux%u @ %d fps, %s cq=%d", inW_, inH_, outW_, outH_, fps_, ToUtf8(cfg.encoder).c_str(),
        QualityToCq(cfg.quality));
    return true;
}

bool VideoPipeline::CreateDuplication(std::string& err) {
    dup_.Reset();
    HRESULT hr = E_FAIL;

    // DuplicateOutput1 handles HDR/high bit depth desktops by converting to the format we ask for.
    // It requires per-monitor DPI awareness, which main() sets.
    ComPtr<IDXGIOutput5> out5;
    if (SUCCEEDED(output_.As(&out5))) {
        const DXGI_FORMAT fmts[] = {DXGI_FORMAT_B8G8R8A8_UNORM};
        hr = out5->DuplicateOutput1(device_.Get(), 0, 1, fmts, &dup_);
    }
    if (FAILED(hr)) hr = output_->DuplicateOutput(device_.Get(), &dup_);
    if (FAILED(hr)) {
        err = "DuplicateOutput failed " + HrStr(hr);
        if (hr == DXGI_ERROR_UNSUPPORTED) err += " (monitor is driven by a different GPU than this adapter)";
        if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) err += " (too many duplication sessions open)";
        return false;
    }

    DXGI_OUTDUPL_DESC dd{};
    dup_->GetDesc(&dd);
    if (inW_ == 0) {
        inW_ = dd.ModeDesc.Width;
        inH_ = dd.ModeDesc.Height;
    } else if (dd.ModeDesc.Width != inW_ || dd.ModeDesc.Height != inH_) {
        Log("Desktop resolution changed to %ux%u, rebuilding input", dd.ModeDesc.Width, dd.ModeDesc.Height);
        if (!CreateInputResources(dd.ModeDesc.Width, dd.ModeDesc.Height, err)) return false;
    }
    if (dd.Rotation != DXGI_MODE_ROTATION_IDENTITY && dd.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED)
        Log("Warning: rotated display (%d) is captured unrotated", static_cast<int>(dd.Rotation));
    return true;
}

bool VideoPipeline::CreateInputResources(UINT w, UINT h, std::string& err) {
    inView_.Reset();
    vp_.Reset();
    vpEnum_.Reset();
    outViews_.clear();
    latest_.Reset();
    inW_ = w;
    inH_ = h;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = device_->CreateTexture2D(&td, nullptr, &latest_);
    if (FAILED(hr)) {
        err = "CreateTexture2D(latest) failed " + HrStr(hr);
        return false;
    }
    {
        ComPtr<ID3D11RenderTargetView> rtv;
        if (SUCCEEDED(device_->CreateRenderTargetView(latest_.Get(), nullptr, &rtv))) {
            const float black[4] = {0, 0, 0, 1};
            context_->ClearRenderTargetView(rtv.Get(), black);
        }
    }

    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cd{};
    cd.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cd.InputFrameRate = {static_cast<UINT>(fps_), 1};
    cd.InputWidth = w;
    cd.InputHeight = h;
    cd.OutputFrameRate = {static_cast<UINT>(fps_), 1};
    cd.OutputWidth = outW_ ? outW_ : w;
    cd.OutputHeight = outH_ ? outH_ : h;
    cd.Usage = D3D11_VIDEO_USAGE_OPTIMAL_SPEED;
    hr = videoDevice_->CreateVideoProcessorEnumerator(&cd, &vpEnum_);
    if (FAILED(hr)) {
        err = "CreateVideoProcessorEnumerator failed " + HrStr(hr);
        return false;
    }
    UINT support = 0;
    if (FAILED(vpEnum_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &support)) ||
        !(support & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) {
        err = "GPU video processor can't output NV12";
        return false;
    }
    hr = videoDevice_->CreateVideoProcessor(vpEnum_.Get(), 0, &vp_);
    if (FAILED(hr)) {
        err = "CreateVideoProcessor failed " + HrStr(hr);
        return false;
    }

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
    ivd.FourCC = 0;
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    hr = videoDevice_->CreateVideoProcessorInputView(latest_.Get(), vpEnum_.Get(), &ivd, &inView_);
    if (FAILED(hr)) {
        err = "CreateVideoProcessorInputView failed " + HrStr(hr);
        return false;
    }

    // Full-range RGB in, BT.709 limited-range YUV out (matches the encoder's color tags).
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE inCs{};
    inCs.RGB_Range = 0;  // 0-255
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE outCs{};
    outCs.YCbCr_Matrix = 1;  // BT.709
    outCs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    videoContext_->VideoProcessorSetStreamColorSpace(vp_.Get(), 0, &inCs);
    videoContext_->VideoProcessorSetOutputColorSpace(vp_.Get(), &outCs);
    videoContext_->VideoProcessorSetStreamFrameFormat(vp_.Get(), 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);
    videoContext_->VideoProcessorSetStreamAutoProcessingMode(vp_.Get(), 0, FALSE);
    return true;
}

bool VideoPipeline::CreateEncoder(const Config& cfg, std::string& err) {
    const std::string name = ToUtf8(cfg.encoder);
    const AVCodec* codec = avcodec_find_encoder_by_name(name.c_str());
    if (!codec) {
        err = "Encoder '" + name + "' not found in this FFmpeg build";
        return false;
    }
    enc_ = avcodec_alloc_context3(codec);
    enc_->width = static_cast<int>(outW_);
    enc_->height = static_cast<int>(outH_);
    enc_->time_base = {1, fps_};
    enc_->framerate = {fps_, 1};
    enc_->pix_fmt = AV_PIX_FMT_D3D11;
    enc_->sw_pix_fmt = AV_PIX_FMT_NV12;
    enc_->hw_frames_ctx = av_buffer_ref(hwFrames_);
    enc_->gop_size = fps_;  // 1 s GOP: clips start at most 1 s earlier than requested
    enc_->max_b_frames = 0; // keeps dts == pts, simplifies cutting
    enc_->color_range = AVCOL_RANGE_MPEG;
    enc_->colorspace = AVCOL_SPC_BT709;
    enc_->color_primaries = AVCOL_PRI_BT709;
    enc_->color_trc = AVCOL_TRC_BT709;
    enc_->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;  // avcC/hvcC extradata for MP4

    // Constant quality with a bitrate ceiling so busy scenes don't blow up RAM.
    enc_->bit_rate = 0;
    const int64_t pixelsPerSec = static_cast<int64_t>(outW_) * outH_ * fps_;
    enc_->rc_max_rate = std::clamp<int64_t>(pixelsPerSec / 4, 8'000'000, 120'000'000);
    enc_->rc_buffer_size = static_cast<int>(enc_->rc_max_rate * 2);

    AVDictionary* opts = nullptr;
    if (name.find("nvenc") != std::string::npos) {
        av_dict_set(&opts, "preset", "p5", 0);
        av_dict_set(&opts, "tune", "hq", 0);
        av_dict_set(&opts, "rc", "vbr", 0);
        av_dict_set_int(&opts, "cq", QualityToCq(cfg.quality), 0);
        av_dict_set(&opts, "spatial-aq", "1", 0);
    }
    int ret = avcodec_open2(enc_, codec, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        err = "Opening " + name + " failed: " + AvErr(ret) + " (NVIDIA driver too old, or no NVENC on this GPU?)";
        return false;
    }

    params_ = CodecParPtr(avcodec_parameters_alloc(), [](AVCodecParameters* p) { avcodec_parameters_free(&p); });
    avcodec_parameters_from_context(params_.get(), enc_);
    return true;
}

void VideoPipeline::AcquireFrame() {
    if (!dup_) {
        const int64_t now = NowUs();
        if (now - lastDupRetryUs_ < 250'000) return;
        lastDupRetryUs_ = now;
        std::string err;
        if (!CreateDuplication(err)) return;  // keep encoding the last image until it's back
        Log("Desktop duplication restored");
        loggedAcquireError_ = false;
    }

    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> res;
    HRESULT hr = dup_->AcquireNextFrame(0, &info, &res);
    if (hr == DXGI_ERROR_WAIT_TIMEOUT) return;  // nothing changed on screen
    if (FAILED(hr)) {
        // ACCESS_LOST: mode change, UAC/secure desktop, fullscreen transition, etc.
        if (!loggedAcquireError_) Log("AcquireNextFrame failed %s, recreating duplication", HrStr(hr).c_str());
        loggedAcquireError_ = true;
        dup_.Reset();
        return;
    }

    if (info.LastPresentTime.QuadPart != 0) {  // 0 = only the mouse moved
        ComPtr<ID3D11Texture2D> tex;
        if (SUCCEEDED(res.As(&tex))) {
            D3D11_TEXTURE2D_DESC d{};
            tex->GetDesc(&d);
            if (d.Width == inW_ && d.Height == inH_ && d.Format == DXGI_FORMAT_B8G8R8A8_UNORM)
                context_->CopyResource(latest_.Get(), tex.Get());
        }
    }
    dup_->ReleaseFrame();
}

ID3D11VideoProcessorOutputView* VideoPipeline::OutputViewFor(ID3D11Texture2D* tex, UINT slice) {
    auto key = std::make_pair(tex, slice);
    auto it = outViews_.find(key);
    if (it != outViews_.end()) return it->second.Get();

    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
    if (td.ArraySize > 1) {
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2DARRAY;
        ovd.Texture2DArray.MipSlice = 0;
        ovd.Texture2DArray.FirstArraySlice = slice;
        ovd.Texture2DArray.ArraySize = 1;
    } else {
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    }
    ComPtr<ID3D11VideoProcessorOutputView> view;
    HRESULT hr = videoDevice_->CreateVideoProcessorOutputView(tex, vpEnum_.Get(), &ovd, &view);
    if (FAILED(hr)) {
        Log("CreateVideoProcessorOutputView failed %s", HrStr(hr).c_str());
        return nullptr;
    }
    return (outViews_[key] = view).Get();
}

void VideoPipeline::Tick(int64_t frameIndex, PacketRing& ring) {
    AcquireFrame();
    if (!vp_ || !inView_) return;  // input rebuild failed (e.g. mid resolution change); retry next tick

    AVFrame* frame = av_frame_alloc();
    int ret = av_hwframe_get_buffer(hwFrames_, frame, 0);
    if (ret < 0) {
        Log("av_hwframe_get_buffer: %s", AvErr(ret).c_str());
        av_frame_free(&frame);
        return;
    }
    auto* tex = reinterpret_cast<ID3D11Texture2D*>(frame->data[0]);
    const UINT slice = static_cast<UINT>(reinterpret_cast<intptr_t>(frame->data[1]));

    if (ID3D11VideoProcessorOutputView* ov = OutputViewFor(tex, slice)) {
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = inView_.Get();
        HRESULT hr = videoContext_->VideoProcessorBlt(vp_.Get(), ov, 0, 1, &stream);
        if (FAILED(hr)) Log("VideoProcessorBlt failed %s", HrStr(hr).c_str());
    }

    frame->pts = frameIndex;
    ret = avcodec_send_frame(enc_, frame);
    av_frame_free(&frame);
    if (ret < 0) {
        Log("avcodec_send_frame(video): %s", AvErr(ret).c_str());
        return;
    }
    DrainEncoder(ring);
}

void VideoPipeline::DrainEncoder(PacketRing& ring) {
    for (;;) {
        AVPacket* pkt = av_packet_alloc();
        int ret = avcodec_receive_packet(enc_, pkt);
        if (ret < 0) {
            av_packet_free(&pkt);
            if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF) Log("avcodec_receive_packet(video): %s", AvErr(ret).c_str());
            return;
        }
        const int64_t tsUs = startUs_ + av_rescale_q(pkt->pts, enc_->time_base, {1, 1000000});
        const bool key = (pkt->flags & AV_PKT_FLAG_KEY) != 0;
        ring.PushVideo(WrapPacket(pkt), tsUs, key);
    }
}

}  // namespace sc
