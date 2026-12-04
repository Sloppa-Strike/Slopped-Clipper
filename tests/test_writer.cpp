#include "clip_writer.h"
#include "packet_ring.h"
#include <cmath>
#include <cassert>
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/channel_layout.h>
}
using namespace sc;

// Simulated capture: video at 60 fps starting at t0, audio anchored 3.3 ms later.
// A white flash + 1 kHz beep both start at absolute time kEventUs.
static const int64_t t0 = 5'000'000'000LL;     // arbitrary QPC-ish origin
static const int64_t kTotalUs = 50'000'000;     // 50 s of "recording"
static const int64_t kEventUs = t0 + 41'250'000; // 41.25 s in
static const int fps = 60;

int main(int argc, char** argv) {
    const int64_t clipUs = 30'000'000;
    PacketRing ring;
    ring.SetRetentionUs(clipUs + 2'000'000);
    ring.SetAudioTracks(2);

    // --- video encoder
    const AVCodec* vc = avcodec_find_encoder_by_name("libx264");
    AVCodecContext* ve = avcodec_alloc_context3(vc);
    ve->width = 320; ve->height = 180; ve->time_base = {1, fps}; ve->framerate = {fps, 1};
    ve->pix_fmt = AV_PIX_FMT_YUV420P; ve->gop_size = fps; ve->max_b_frames = 0;
    ve->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    AVDictionary* o = nullptr; av_dict_set(&o, "preset", "ultrafast", 0); av_dict_set(&o, "sc_threshold", "0", 0);
    if (avcodec_open2(ve, vc, &o) < 0) return 1;
    CodecParPtr vpar(avcodec_parameters_alloc(), [](AVCodecParameters* p){ avcodec_parameters_free(&p); });
    avcodec_parameters_from_context(vpar.get(), ve);

    // --- audio encoder
    const AVCodec* ac = avcodec_find_encoder(AV_CODEC_ID_AAC);
    AVCodecContext* ae = avcodec_alloc_context3(ac);
    ae->sample_rate = 48000; ae->sample_fmt = AV_SAMPLE_FMT_FLTP; av_channel_layout_default(&ae->ch_layout, 2);
    ae->bit_rate = 192000; ae->time_base = {1, 48000}; ae->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(ae, ac, nullptr) < 0) return 1;
    CodecParPtr apar(avcodec_parameters_alloc(), [](AVCodecParameters* p){ avcodec_parameters_free(&p); });
    avcodec_parameters_from_context(apar.get(), ae);
    const int64_t anchorUs = t0 + 3300;
    // Track 2: independent encoder/anchor, beep 2 s after the flash.
    AVCodecContext* ae2 = avcodec_alloc_context3(ac);
    ae2->sample_rate = 48000; ae2->sample_fmt = AV_SAMPLE_FMT_FLTP; av_channel_layout_default(&ae2->ch_layout, 1);
    ae2->bit_rate = 96000; ae2->time_base = {1, 48000}; ae2->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    if (avcodec_open2(ae2, ac, nullptr) < 0) return 1;
    CodecParPtr apar2(avcodec_parameters_alloc(), [](AVCodecParameters* p){ avcodec_parameters_free(&p); });
    avcodec_parameters_from_context(apar2.get(), ae2);
    const int64_t anchor2Us = t0 - 777'000;  // started earlier than video
    const int64_t kEvent2Us = kEventUs + 2'000'000;
    int64_t a2Samples = 0;

    // Interleave production roughly in real time order.
    int64_t vIdx = 0, aSamples = 0;
    auto drainV = [&] { for (;;) { AVPacket* p = av_packet_alloc(); if (avcodec_receive_packet(ve, p) < 0) { av_packet_free(&p); break; }
        int64_t ts = t0 + av_rescale_q(p->pts, ve->time_base, {1,1000000}); bool k = p->flags & AV_PKT_FLAG_KEY;
        ring.PushVideo(WrapPacket(p), ts, k); } };
    auto drainA = [&] { for (;;) { AVPacket* p = av_packet_alloc(); if (avcodec_receive_packet(ae, p) < 0) { av_packet_free(&p); break; }
        int64_t ts = anchorUs + av_rescale_q(p->pts, ae->time_base, {1,1000000}); ring.PushAudio(0, WrapPacket(p), ts); } };
    auto drainA2 = [&] { for (;;) { AVPacket* p = av_packet_alloc(); if (avcodec_receive_packet(ae2, p) < 0) { av_packet_free(&p); break; }
        int64_t ts = anchor2Us + av_rescale_q(p->pts, ae2->time_base, {1,1000000}); ring.PushAudio(1, WrapPacket(p), ts); } };

    while (true) {
        int64_t vt = t0 + vIdx * 1000000 / fps;
        int64_t at = anchorUs + aSamples * 1000000 / 48000;
        int64_t at2 = anchor2Us + a2Samples * 1000000 / 48000;
        if (vt > t0 + kTotalUs && at > t0 + kTotalUs && at2 > t0 + kTotalUs) break;
        if (at2 < vt && at2 < at) {
            AVFrame* f = av_frame_alloc(); f->format = AV_SAMPLE_FMT_FLTP; f->nb_samples = 1024; f->sample_rate = 48000;
            av_channel_layout_copy(&f->ch_layout, &ae2->ch_layout); av_frame_get_buffer(f, 0);
            for (int i = 0; i < 1024; ++i) {
                int64_t ts = anchor2Us + (a2Samples + i) * 1000000 / 48000;
                ((float*)f->data[0])[i] = (ts >= kEvent2Us && ts < kEvent2Us + 300000) ? 0.5f * sinf(2 * M_PI * 440 * (a2Samples + i) / 48000.0) : 0.f;
            }
            f->pts = a2Samples; a2Samples += 1024;
            avcodec_send_frame(ae2, f); av_frame_free(&f); drainA2();
        } else if (vt <= at) {
            AVFrame* f = av_frame_alloc(); f->format = ve->pix_fmt; f->width = ve->width; f->height = ve->height;
            av_frame_get_buffer(f, 0);
            uint8_t y = (vt >= kEventUs && vt < kEventUs + 500000) ? 235 : 16;
            for (int r = 0; r < f->height; ++r) memset(f->data[0] + r * f->linesize[0], y, f->width);
            for (int r = 0; r < f->height / 2; ++r) { memset(f->data[1] + r * f->linesize[1], 128, f->width / 2); memset(f->data[2] + r * f->linesize[2], 128, f->width / 2); }
            // simulate a dropped/skipped frame index once (VFR gap)
            if (vIdx == 1234) vIdx += 2;
            f->pts = vIdx++;
            avcodec_send_frame(ve, f); av_frame_free(&f); drainV();
        } else {
            AVFrame* f = av_frame_alloc(); f->format = AV_SAMPLE_FMT_FLTP; f->nb_samples = 1024; f->sample_rate = 48000;
            av_channel_layout_copy(&f->ch_layout, &ae->ch_layout); av_frame_get_buffer(f, 0);
            for (int i = 0; i < 1024; ++i) {
                int64_t ts = anchorUs + (aSamples + i) * 1000000 / 48000;
                float v = (ts >= kEventUs && ts < kEventUs + 500000) ? 0.5f * sinf(2 * M_PI * 1000 * (aSamples + i) / 48000.0) : 0.f;
                ((float*)f->data[0])[i] = v; ((float*)f->data[1])[i] = v;
            }
            f->pts = aSamples; aSamples += 1024;
            avcodec_send_frame(ae, f); av_frame_free(&f); drainA();
        }
    }

    PacketRing::Snapshot snap;
    if (!ring.Take(clipUs, snap)) { puts("take failed"); return 1; }
    printf("snapshot: %zu video (%.3f..%.3f s), %zu+%zu audio, first key=%d\n", snap.video.size(),
           (snap.video.front().tsUs - t0) / 1e6, (snap.video.back().tsUs - t0) / 1e6, snap.audio[0].size(), snap.audio[1].size(),
           (int)snap.video.front().key);
    std::string err;
    StreamDesc v{vpar, {1, fps}, ""};
    std::vector<StreamDesc> a = {{apar, {1, 48000}, "Game"}, {apar2, {1, 48000}, "Microphone"}};
    if (!WriteClip(L"/tmp/clip_test.mp4", snap, v, a, err)) { printf("write failed: %s\n", err.c_str()); return 1; }
    // video-only path too
    if (!WriteClip(L"/tmp/clip_test_noaudio.mp4", snap, v, {}, err)) { printf("write2 failed: %s\n", err.c_str()); return 1; }

    // --- decode result, locate flash and beep
    AVFormatContext* ic = nullptr;
    avformat_open_input(&ic, "/tmp/clip_test.mp4", nullptr, nullptr); avformat_find_stream_info(ic, nullptr);
    AVCodecContext* dec[3] = {};
    for (unsigned i = 0; i < ic->nb_streams; ++i) { const AVCodec* d = avcodec_find_decoder(ic->streams[i]->codecpar->codec_id);
        dec[i] = avcodec_alloc_context3(d); avcodec_parameters_to_context(dec[i], ic->streams[i]->codecpar); avcodec_open2(dec[i], d, nullptr); }
    double flash = -1, beeps[3] = {-1, -1, -1}, firstV = -1, lastV = 0, firstA = -1; int nv = 0;
    AVPacket* p = av_packet_alloc(); AVFrame* f = av_frame_alloc();
    while (av_read_frame(ic, p) >= 0) {
        int si = p->stream_index; AVStream* st = ic->streams[si];
        avcodec_send_packet(dec[si], p); av_packet_unref(p);
        while (avcodec_receive_frame(dec[si], f) >= 0) {
            double t = f->best_effort_timestamp * av_q2d(st->time_base);
            if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) { ++nv; if (firstV < 0) firstV = t; lastV = t;
                if (flash < 0 && f->data[0][0] > 128) flash = t; }
            else { if (firstA < 0) firstA = t;
                if (beeps[si] < 0) for (int i = 0; i < f->nb_samples; ++i) if (fabsf(((float*)f->data[0])[i]) > 0.05f) { beeps[si] = t + i / 48000.0; break; } }
            av_frame_unref(f);
        }
    }
    printf("output: %d video frames, video %.3f..%.3f s, audio starts %.3f s\n", nv, firstV, lastV, firstA);
    const double expected = (kEventUs - snap.video.front().tsUs) / 1e6;
    const double beep = beeps[1], beep2 = beeps[2];
    printf("flash at %.4f s, track1 beep at %.4f s, expected %.4f s, A/V offset %.1f ms\n", flash, beep, expected, (beep - flash) * 1000);
    printf("track2 beep at %.4f s, expected %.4f s, offset %.1f ms; %u streams\n", beep2, expected + 2, (beep2 - flash - 2) * 1000, ic->nb_streams);
    bool ok = ic->nb_streams == 3 && firstV == 0 && lastV >= 30.0 && lastV < 31.1 && fabs(flash - expected) < 0.017 &&
              fabs(beep - flash) < 0.025 && fabs(beep2 - flash - 2) < 0.025;
    puts(ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
