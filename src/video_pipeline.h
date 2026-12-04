#pragma once

#include "common.h"
#include "config.h"
#include "packet_ring.h"

#include <d3d11.h>
#include <dxgi1_2.h>

#include <map>
#include <vector>
#include <memory>

struct AVBufferRef;
struct AVCodecContext;

namespace sc {

// Human-readable monitor names in the same order the `monitor` setting indexes (primary first).
std::vector<std::wstring> ListMonitors();

// Desktop Duplication -> D3D11 VideoProcessor (BGRA -> NV12 + scale) -> NVENC.
// Frames never leave the GPU. Everything here runs on one thread.
class VideoPipeline {
public:
    ~VideoPipeline();

    bool Init(const Config& cfg, std::string& err);

    // Grab the newest desktop frame (if any changed) and encode one output frame
    // with presentation index `frameIndex` (in units of 1/fps).
    void Tick(int64_t frameIndex, PacketRing& ring);

    void SetStartUs(int64_t us) { startUs_ = us; }

    CodecParPtr Params() const { return params_; }
    int Fps() const { return fps_; }

private:
    bool CreateDuplication(std::string& err);
    bool CreateTonemapper(std::string& err);
    void Tonemap();
    void RefreshSdrWhite(bool force);
    bool CreateInputResources(UINT w, UINT h, std::string& err);
    bool CreateEncoder(const Config& cfg, std::string& err);
    void AcquireFrame();
    void DrainEncoder(PacketRing& ring);
    ID3D11VideoProcessorOutputView* OutputViewFor(ID3D11Texture2D* tex, UINT slice);

    int fps_ = 60;
    std::wstring gdiName_;  // \\.\DISPLAYn, for the SDR white level lookup

    // HDR desktops are duplicated as FP16 scRGB and tone-mapped to SDR sRGB on the GPU.
    bool hdr_ = false;
    bool hdrBroken_ = false;      // tonemapper failed to build; use Windows' own 8-bit conversion
    float sdrWhiteNits_ = 80.f;   // Windows "SDR content brightness"
    float configWhiteNits_ = 0.f; // 0 = follow Windows
    int64_t lastWhiteQueryUs_ = 0;
    bool loggedWhite_ = false;
    ComPtr<ID3D11Texture2D> hdrTex_;
    ComPtr<ID3D11ShaderResourceView> hdrSrv_;
    ComPtr<ID3D11RenderTargetView> latestRtv_;
    ComPtr<ID3D11VertexShader> vs_;
    ComPtr<ID3D11PixelShader> ps_;
    ComPtr<ID3D11Buffer> cb_;
    int64_t startUs_ = 0;

    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<IDXGIOutput1> output_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<ID3D11VideoDevice> videoDevice_;
    ComPtr<ID3D11VideoContext> videoContext_;

    ComPtr<IDXGIOutputDuplication> dup_;
    int64_t lastDupRetryUs_ = 0;
    bool loggedAcquireError_ = false;

    // Copy of the newest desktop image. Desktop Duplication only delivers frames
    // when something changes, so we keep re-encoding this one in between.
    ComPtr<ID3D11Texture2D> latest_;
    UINT inW_ = 0, inH_ = 0;
    UINT outW_ = 0, outH_ = 0;

    ComPtr<ID3D11VideoProcessorEnumerator> vpEnum_;
    ComPtr<ID3D11VideoProcessor> vp_;
    ComPtr<ID3D11VideoProcessorInputView> inView_;
    std::map<std::pair<ID3D11Texture2D*, UINT>, ComPtr<ID3D11VideoProcessorOutputView>> outViews_;

    AVBufferRef* hwDevice_ = nullptr;
    AVBufferRef* hwFrames_ = nullptr;
    AVCodecContext* enc_ = nullptr;
    CodecParPtr params_;
};

}  // namespace sc
