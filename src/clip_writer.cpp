#include "clip_writer.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace sc {

bool WriteClip(const std::wstring& path, const PacketRing::Snapshot& snap, const StreamDesc& video,
               const StreamDesc& audio, std::string& err) {
    if (snap.video.empty()) {
        err = "nothing buffered yet";
        return false;
    }
    const std::string upath = ToUtf8(path);  // FFmpeg takes UTF-8 paths on Windows

    AVFormatContext* oc = nullptr;
    int ret = avformat_alloc_output_context2(&oc, nullptr, "mp4", upath.c_str());
    if (ret < 0 || !oc) {
        err = "alloc output: " + AvErr(ret);
        return false;
    }
    auto fail = [&](const char* what, int r) {
        err = std::string(what) + ": " + AvErr(r);
        if (oc->pb) avio_closep(&oc->pb);
        avformat_free_context(oc);
        DeleteFileW(path.c_str());
        return false;
    };

    AVStream* vs = avformat_new_stream(oc, nullptr);
    avcodec_parameters_copy(vs->codecpar, video.params.get());
    vs->codecpar->codec_tag = 0;
    vs->time_base = video.timeBase;

    AVStream* as = nullptr;
    const bool withAudio = audio.params && !snap.audio.empty();
    if (withAudio) {
        as = avformat_new_stream(oc, nullptr);
        avcodec_parameters_copy(as->codecpar, audio.params.get());
        as->codecpar->codec_tag = 0;
        as->time_base = audio.timeBase;
    }

    if ((ret = avio_open(&oc->pb, upath.c_str(), AVIO_FLAG_WRITE)) < 0) return fail("open file", ret);
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "movflags", "+faststart", 0);
    ret = avformat_write_header(oc, &opts);
    av_dict_free(&opts);
    if (ret < 0) return fail("write header", ret);

    // Rebase both streams so the first video keyframe is t=0. Offsets are taken in each
    // stream's own time base so packet spacing stays exact.
    const int64_t startUs = snap.video.front().tsUs;
    const int64_t vBase = snap.video.front().pkt->pts;
    int64_t aBase = 0;
    if (withAudio) {
        const PacketEntry& a0 = snap.audio.front();
        aBase = a0.pkt->pts - av_rescale_q(a0.tsUs - startUs, {1, 1000000}, audio.timeBase);
    }

    auto write = [&](const PacketEntry& e, AVStream* st, AVRational srcTb, int64_t base) -> int {
        AVPacket* p = av_packet_clone(e.pkt.get());
        if (!p) return AVERROR(ENOMEM);
        p->stream_index = st->index;
        p->pts = av_rescale_q(p->pts - base, srcTb, st->time_base);
        p->dts = (p->dts == AV_NOPTS_VALUE) ? p->pts : av_rescale_q(p->dts - base, srcTb, st->time_base);
        p->duration = av_rescale_q(p->duration, srcTb, st->time_base);
        p->pos = -1;
        int r = av_interleaved_write_frame(oc, p);
        av_packet_free(&p);
        return r;
    };

    // Merge by timestamp so the interleaver doesn't have to buffer much.
    size_t vi = 0, ai = 0;
    while (vi < snap.video.size() || (withAudio && ai < snap.audio.size())) {
        const bool takeVideo =
            !withAudio || ai >= snap.audio.size() || (vi < snap.video.size() && snap.video[vi].tsUs <= snap.audio[ai].tsUs);
        if (takeVideo) {
            ret = write(snap.video[vi++], vs, video.timeBase, vBase);
        } else {
            const PacketEntry& e = snap.audio[ai++];
            if (e.pkt->pts - aBase < 0) continue;
            ret = write(e, as, audio.timeBase, aBase);
        }
        if (ret < 0) return fail("write packet", ret);
    }

    if ((ret = av_write_trailer(oc)) < 0) return fail("write trailer", ret);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
    return true;
}

}  // namespace sc
