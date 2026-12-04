#include "clip_writer.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace sc {

namespace {
struct OutTrack {
    AVStream* st = nullptr;
    const std::vector<PacketEntry>* pkts = nullptr;
    AVRational srcTb{};
    int64_t base = 0;  // source pts that maps to t=0
    size_t next = 0;
};
}  // namespace

bool WriteClip(const std::wstring& path, const PacketRing::Snapshot& snap, const StreamDesc& video,
               const std::vector<StreamDesc>& audio, std::string& err) {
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

    auto addStream = [&](const StreamDesc& d) {
        AVStream* st = avformat_new_stream(oc, nullptr);
        avcodec_parameters_copy(st->codecpar, d.params.get());
        st->codecpar->codec_tag = 0;
        st->time_base = d.timeBase;
        if (!d.title.empty()) {
            av_dict_set(&st->metadata, "title", d.title.c_str(), 0);
            av_dict_set(&st->metadata, "handler_name", d.title.c_str(), 0);  // MP4 hdlr name, shown by most editors
        }
        return st;
    };

    // Rebase every stream so the first video keyframe is t=0. Offsets are taken in each
    // stream's own time base so packet spacing stays exact.
    const int64_t startUs = snap.video.front().tsUs;
    std::vector<OutTrack> tracks;
    tracks.push_back({addStream(video), &snap.video, video.timeBase, snap.video.front().pkt->pts, 0});

    bool firstAudio = true;
    for (size_t i = 0; i < audio.size() && i < snap.audio.size(); ++i) {
        if (!audio[i].params) continue;
        OutTrack t;
        t.st = addStream(audio[i]);
        t.st->disposition = firstAudio ? AV_DISPOSITION_DEFAULT : 0;
        firstAudio = false;
        t.pkts = &snap.audio[i];
        t.srcTb = audio[i].timeBase;
        if (!t.pkts->empty()) {
            const PacketEntry& a0 = t.pkts->front();
            t.base = a0.pkt->pts - av_rescale_q(a0.tsUs - startUs, {1, 1000000}, t.srcTb);
        }
        tracks.push_back(t);
    }

    if ((ret = avio_open(&oc->pb, upath.c_str(), AVIO_FLAG_WRITE)) < 0) return fail("open file", ret);
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "movflags", "+faststart", 0);
    ret = avformat_write_header(oc, &opts);
    av_dict_free(&opts);
    if (ret < 0) return fail("write header", ret);

    // Merge all streams by timestamp so the interleaver doesn't have to buffer much.
    for (;;) {
        OutTrack* pick = nullptr;
        for (auto& t : tracks)
            if (t.next < t.pkts->size() && (!pick || (*t.pkts)[t.next].tsUs < (*pick->pkts)[pick->next].tsUs)) pick = &t;
        if (!pick) break;
        const PacketEntry& e = (*pick->pkts)[pick->next++];
        if (e.pkt->pts - pick->base < 0) continue;

        AVPacket* p = av_packet_clone(e.pkt.get());
        if (!p) return fail("clone packet", AVERROR(ENOMEM));
        p->stream_index = pick->st->index;
        p->pts = av_rescale_q(p->pts - pick->base, pick->srcTb, pick->st->time_base);
        p->dts = (p->dts == AV_NOPTS_VALUE) ? p->pts : av_rescale_q(p->dts - pick->base, pick->srcTb, pick->st->time_base);
        p->duration = av_rescale_q(p->duration, pick->srcTb, pick->st->time_base);
        p->pos = -1;
        ret = av_interleaved_write_frame(oc, p);
        av_packet_free(&p);
        if (ret < 0) return fail("write packet", ret);
    }

    if ((ret = av_write_trailer(oc)) < 0) return fail("write trailer", ret);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
    return true;
}

}  // namespace sc
