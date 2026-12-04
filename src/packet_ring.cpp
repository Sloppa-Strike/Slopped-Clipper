#include "packet_ring.h"

#include <algorithm>
#include <climits>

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

void PacketRing::SetAudioTracks(size_t n) {
    std::lock_guard<std::mutex> lk(m_);
    for (auto& a : audio_)
        for (auto& e : a) bytes_ -= e.pkt->size;
    audio_.assign(n, {});
}

void PacketRing::Clear() {
    std::lock_guard<std::mutex> lk(m_);
    video_.clear();
    for (auto& a : audio_) a.clear();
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

void PacketRing::PushAudio(size_t track, PacketPtr pkt, int64_t tsUs) {
    std::lock_guard<std::mutex> lk(m_);
    if (track >= audio_.size()) return;
    bytes_ += pkt->size;
    audio_[track].push_back({std::move(pkt), tsUs, true});
    TrimLocked();
}

void PacketRing::TrimLocked() {
    int64_t newest = INT64_MIN;
    if (!video_.empty()) newest = video_.back().tsUs;
    for (const auto& a : audio_)
        if (!a.empty()) newest = std::max(newest, a.back().tsUs);
    if (newest == INT64_MIN) return;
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
    for (auto& a : audio_) {
        while (!a.empty() && a.front().tsUs < audioCutoff) {
            bytes_ -= a.front().pkt->size;
            a.pop_front();
        }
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
    out.audio.assign(audio_.size(), {});
    for (size_t t = 0; t < audio_.size(); ++t)
        for (const auto& a : audio_[t])
            if (a.tsUs >= startTs) out.audio[t].push_back(a);
    return true;
}

size_t PacketRing::BytesApprox() const {
    std::lock_guard<std::mutex> lk(m_);
    return bytes_;
}

}  // namespace sc
