#pragma once

#include "clip_writer.h"  // StreamDesc
#include "common.h"
#include "config.h"
#include "packet_ring.h"

#include <memory>
#include <vector>

namespace sc {

// Captures audio and encodes it into one or more AAC tracks.
//
// Separate-tracks mode (default):  [0] Game  [1] Voice chat  [2] Desktop  [3] Microphone (if enabled)
// Mixed mode:                      [0] Mix (everything + mic)
//
// Every app with an audio session gets its own process-loopback stream (include mode, its process
// tree), so apps can be routed to tracks or dropped (blacklist). Our own process is never captured.
// Each stream's samples are placed on a shared 48 kHz timeline derived from WASAPI's QPC stamps
// and summed into the target track; a track is encoded once it is ~300 ms behind real time, so
// streams that start/stop/stall just leave silence and never drift.
//
// If process loopback is unavailable (older Windows), one endpoint loopback of the default output
// feeds the Desktop track (or the Mix).
//
// All methods run on the audio thread, which must have COM initialized (MTA).
class AudioEngine {
public:
    AudioEngine();
    ~AudioEngine();

    bool Init(const Config& cfg, std::string& err);
    void Poll(PacketRing& ring);  // call every ~10 ms

    std::vector<StreamDesc> Tracks() const;  // valid after Init

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

// Executable names (lowercase) of apps that currently have an audio session. Any thread with COM.
std::vector<std::wstring> ListAudioApps();

struct AudioDevice {
    std::wstring id;
    std::wstring name;
};
std::vector<AudioDevice> ListMicrophones();

}  // namespace sc
