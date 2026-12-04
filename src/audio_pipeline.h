#pragma once

#include "common.h"
#include "packet_ring.h"

#include <audioclient.h>
#include <mmdeviceapi.h>

struct AVAudioFifo;
struct AVCodecContext;
struct SwrContext;

namespace sc {

// WASAPI loopback of the default output device -> 48 kHz stereo AAC.
// A silent render stream is kept running on the same device so loopback keeps
// delivering packets (and timestamps) even when nothing is playing.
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
