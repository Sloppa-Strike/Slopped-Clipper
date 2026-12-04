#pragma once

#include "clip_writer.h"
#include "config.h"
#include "packet_ring.h"

#include <atomic>
#include <thread>

namespace sc {

// Messages posted to the notify window when a save finishes.
// wParam = 1 on success; lParam = heap std::wstring* (path or error), owned by the receiver.
constexpr UINT WM_APP_CLIP_DONE = WM_APP + 2;

class Recorder {
public:
    ~Recorder() { Stop(); }

    // Starts the background video (and optionally audio) threads. On failure `err` explains why.
    bool Start(const Config& cfg, std::wstring& err);
    void Stop();
    bool Running() const { return running_; }

    // Snapshots the buffer and writes the clip into `folder` on a worker thread.
    void SaveClip(HWND notifyWnd, const std::wstring& folder);

private:
    void VideoThread(std::string* initErr, HANDLE initDone);
    void AudioThread(std::string* initErr, HANDLE initDone);

    Config cfg_;
    PacketRing ring_;
    std::atomic<bool> stop_{false};
    bool running_ = false;
    std::thread video_;
    std::thread audio_;

    // Published by the threads before they signal init; read-only afterwards.
    StreamDesc videoDesc_;
    std::vector<StreamDesc> audioDescs_;
};

// Blocks until in-flight clip saves finish (or the timeout passes). Call before exiting.
void WaitForPendingSaves(DWORD timeoutMs);

}  // namespace sc
