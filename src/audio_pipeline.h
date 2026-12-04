#pragma once

#include "common.h"
#include "packet_ring.h"

#include <audioclient.h>
#include <mmdeviceapi.h>

extern "C" {
#include <libavutil/samplefmt.h>
}

struct AVAudioFifo;
struct AVCodecContext;
struct SwrContext;

namespace sc {

// Desktop audio -> 48 kHz stereo AAC.
// Preferred source is process loopback that EXCLUDES our own process tree (Windows 10 2004+),
// so the clipper's save sound never ends up in clips. Fallback is plain endpoint loopback of
// the default output, with a silent render stream to keep packets flowing.
// Silence gaps in either mode are filled from QPC timestamps.
// All methods run on the audio thread, which must have COM initialized.
class AudioPipeline {
public:
    ~AudioPipeline();

    bool Init(std::string& err);  // opens the encoder and the device
    void Poll(PacketRing& ring);  // call every ~10 ms

    CodecParPtr Params() const { return params_; }

    static constexpr int kRate = 48000;

private:
    bool OpenDevice(std::string& err);
    bool OpenProcessLoopback(std::string& err);
    bool OpenEndpointLoopback(std::string& err);
    bool SetupResampler(int rate, int channels, int blockAlign, AVSampleFormat fmt, uint64_t mask, std::string& err);
    void CloseDevice();
    void Feed(const uint8_t* data, UINT32 frames, bool silent);
    void FeedSilence(int64_t inFrames);
    void EncodeAvailable(PacketRing& ring, bool flush);

    // Device
    ComPtr<IMMDevice> device_;
    ComPtr<IAudioClient> captureClient_;
    ComPtr<IAudioCaptureClient> capture_;
    ComPtr<IAudioClient> renderClient_;
    ComPtr<IAudioRenderClient> render_;
    UINT32 renderBufferFrames_ = 0;
    int inRate_ = 0;
    int inChannels_ = 0;
    int inBlockAlign_ = 0;
    int64_t lastReopenUs_ = 0;
    bool processMode_ = false;          // process loopback (excludes our own audio)
    bool processModeUnavailable_ = false;
    HANDLE captureEvent_ = nullptr;     // required by process loopback's event-callback mode

    // Timing: anchorUs_ is the NowUs() time of output sample 0. inFramesSinceAnchor_
    // counts device frames consumed so we can detect gaps against WASAPI's QPC stamps.
    bool anchored_ = false;
    int64_t anchorUs_ = 0;
    int64_t inFramesSinceAnchor_ = 0;

    // Conversion + encoding
    SwrContext* swr_ = nullptr;
    AVAudioFifo* fifo_ = nullptr;
    AVCodecContext* enc_ = nullptr;
    int64_t samplesEncoded_ = 0;
    CodecParPtr params_;
};

}  // namespace sc
