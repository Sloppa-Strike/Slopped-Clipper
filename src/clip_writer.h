#pragma once

#include "common.h"
#include "packet_ring.h"

extern "C" {
#include <libavutil/rational.h>
}

namespace sc {

struct StreamDesc {
    CodecParPtr params;
    AVRational timeBase{};
};

// Remuxes already-encoded packets into an MP4 (no re-encode). `audio.params` may be null.
bool WriteClip(const std::wstring& path, const PacketRing::Snapshot& snap, const StreamDesc& video,
               const StreamDesc& audio, std::string& err);

}  // namespace sc
