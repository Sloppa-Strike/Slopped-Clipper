#include "packet_ring.h"

#include <algorithm>

extern "C" {
#include <libavcodec/packet.h>
}

namespace sc {

PacketPtr WrapPacket(AVPacket* pkt) {
    return PacketPtr(pkt, [](AVPacket* p) { av_packet_free(&p); });
}

void PacketRing::SetRetentionUs(int64_t us) {
    std::lock_guard<std::mutex> lk(m_);
    retentionUs_ = us;
    TrimLocked();
}

void PacketRing::Clear() {
    std::lock_guard<std::mutex> lk(m_);
    video_.clear();
    audio_.clear();
    bytes_ = 0;
}

void PacketRing::PushVideo(PacketPtr pkt, int64_t tsUs, bool key) {
    std::lock_guard<std::mutex> lk(m_);
    // Never start the buffer on a non-keyframe.
    if (video_.empty() && !key) return;
    bytes_ += pkt->size;
    video_.push_back({std::move(pkt), tsUs, key});
    TrimLocked();
}

void PacketRing::PushAudio(PacketPtr pkt, int64_t tsUs) {
    std::lock_guard<std::mutex> lk(m_);
    bytes_ += pkt->size;
    audio_.push_back({std::move(pkt), tsUs, true});
    TrimLocked();
}

void PacketRing::TrimLocked() {
    if (video_.empty() && audio_.empty()) return;

    int64_t newest = 0;
    if (!video_.empty()) newest = video_.back().tsUs;
    if (!audio_.empty()) newest = std::max(newest, audio_.back().tsUs);
    const int64_t cutoff = newest - retentionUs_;

    // Drop whole GOPs while the *next* GOP still starts at or before the cutoff.
    for (;;) {
        size_t next = 1;
        while (next < video_.size() && !video_[next].key) ++next;
        if (next >= video_.size() || video_[next].tsUs > cutoff) break;
        for (size_t i = 0; i < next; ++i) {
            bytes_ -= video_.front().pkt->size;
            video_.pop_front();
        }
    }

    const int64_t audioCutoff = video_.empty() ? cutoff : std::min(cutoff, video_.front().tsUs);
    while (!audio_.empty() && audio_.front().tsUs < audioCutoff) {
        bytes_ -= audio_.front().pkt->size;
        audio_.pop_front();
    }
}

bool PacketRing::Take(int64_t clipUs, Snapshot& out) const {
    std::lock_guard<std::mutex> lk(m_);
    out.video.clear();
    out.audio.clear();
    if (video_.empty()) return false;

    const int64_t want = video_.back().tsUs - clipUs;
    size_t start = 0;  // front is always a keyframe
    for (size_t i = 0; i < video_.size(); ++i) {
        if (video_[i].tsUs > want) break;
        if (video_[i].key) start = i;
    }

    out.video.assign(video_.begin() + static_cast<std::ptrdiff_t>(start), video_.end());
    const int64_t startTs = out.video.front().tsUs;
    for (const auto& a : audio_) {
        if (a.tsUs >= startTs) out.audio.push_back(a);
    }
    return true;
}

size_t PacketRing::BytesApprox() const {
    std::lock_guard<std::mutex> lk(m_);
    return bytes_;
}

}  // namespace sc
