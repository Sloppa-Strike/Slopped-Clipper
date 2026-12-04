#pragma once

#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

struct AVPacket;
struct AVCodecParameters;

namespace sc {

using PacketPtr = std::shared_ptr<AVPacket>;
using CodecParPtr = std::shared_ptr<AVCodecParameters>;

// Takes ownership of `pkt` (freed with av_packet_free when the last reference drops).
PacketPtr WrapPacket(AVPacket* pkt);

struct PacketEntry {
    PacketPtr pkt;
    int64_t tsUs = 0;  // presentation time on the NowUs() timeline
    bool key = false;
};

// In-memory rolling buffer of *encoded* packets. Video is trimmed on keyframe
// boundaries so the oldest retained packet is always decodable.
class PacketRing {
public:
    void SetRetentionUs(int64_t us);
    void SetAudioTracks(size_t n);  // clears audio
    void Clear();

    void PushVideo(PacketPtr pkt, int64_t tsUs, bool key);
    void PushAudio(size_t track, PacketPtr pkt, int64_t tsUs);

    struct Snapshot {
        std::vector<PacketEntry> video;  // starts on a keyframe
        std::vector<std::vector<PacketEntry>> audio;  // per track; tsUs >= video.front().tsUs
    };
    // Copies references to the newest `clipUs` of footage (rounded back to the previous keyframe).
    bool Take(int64_t clipUs, Snapshot& out) const;

    size_t BytesApprox() const;

private:
    void TrimLocked();

    mutable std::mutex m_;
    std::deque<PacketEntry> video_;
    std::vector<std::deque<PacketEntry>> audio_;
    int64_t retentionUs_ = 32'000'000;
    size_t bytes_ = 0;
};

}  // namespace sc
