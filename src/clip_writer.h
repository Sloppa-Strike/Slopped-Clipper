#pragma once

#include "common.h"
#include "packet_ring.h"

#include <vector>

extern "C" {
#include <libavutil/rational.h>
}

namespace sc {

struct StreamDesc {
    CodecParPtr params;
    AVRational timeBase{};
    std::string title;  // shown as the track name in players/editors
};

// Remuxes already-encoded packets into an MP4 (no re-encode). `audio[i]` pairs with
// `snap.audio[i]`; empty tracks are still written so the layout is always the same.
bool WriteClip(const std::wstring& path, const PacketRing::Snapshot& snap, const StreamDesc& video,
               const std::vector<StreamDesc>& audio, std::string& err);

}  // namespace sc
