#include "recorder.h"

#include "audio_engine.h"
#include "video_pipeline.h"

#include <mmsystem.h>

#include <filesystem>
#include <iterator>

namespace sc {

namespace {
std::atomic<int> g_activeSaves{0};

std::wstring MakeClipPath(const std::wstring& folder) {
    SYSTEMTIME st;
    GetLocalTime(&st);
    wchar_t name[96];
    swprintf(name, std::size(name), L"Clip_%04d-%02d-%02d_%02d-%02d-%02d", st.wYear, st.wMonth, st.wDay, st.wHour,
             st.wMinute, st.wSecond);
    std::wstring base = folder + L"\\" + name;
    std::wstring path = base + L".mp4";
    for (int i = 2; GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; ++i)
        path = base + L"_" + std::to_wstring(i) + L".mp4";
    return path;
}
}  // namespace

bool Recorder::Start(const Config& cfg, std::wstring& err) {
    Stop();
    err.clear();
    cfg_ = cfg;
    ring_.Clear();
    // Keep one extra GOP (1 s) plus slack so a full-length clip can always start on a keyframe.
    ring_.SetRetentionUs((static_cast<int64_t>(cfg.clipSeconds) + 2) * 1'000'000);
    videoDesc_ = {};
    audioDescs_.clear();
    ring_.SetAudioTracks(0);
    stop_ = false;

    std::string verr;
    HANDLE vdone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    video_ = std::thread(&Recorder::VideoThread, this, &verr, vdone);
    WaitForSingleObject(vdone, INFINITE);
    CloseHandle(vdone);
    if (!verr.empty()) {
        stop_ = true;
        video_.join();
        Log("Video init failed: %s", verr.c_str());
        err = L"Video capture failed: " + ToWide(verr);
        return false;
    }

    if (cfg.audio) {
        std::string aerr;
        HANDLE adone = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        audio_ = std::thread(&Recorder::AudioThread, this, &aerr, adone);
        WaitForSingleObject(adone, INFINITE);
        CloseHandle(adone);
        if (!aerr.empty()) {
            audio_.join();
            audioDescs_.clear();
            ring_.SetAudioTracks(0);
            Log("Audio init failed, recording video only: %s", aerr.c_str());
            err = L"Audio disabled: " + ToWide(aerr);  // non-fatal
        }
    }

    running_ = true;
    Log("Recording: %d s buffer", cfg.clipSeconds);
    return true;
}

void Recorder::Stop() {
    stop_ = true;
    if (video_.joinable()) video_.join();
    if (audio_.joinable()) audio_.join();
    if (running_) Log("Recording stopped");
    running_ = false;
    ring_.Clear();
}

void Recorder::VideoThread(std::string* initErr, HANDLE initDone) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    timeBeginPeriod(1);
    {
        VideoPipeline vp;
        std::string err;
        if (!vp.Init(cfg_, err)) {
            *initErr = err.empty() ? "unknown error" : err;
            SetEvent(initDone);
            timeEndPeriod(1);
            return;
        }
        videoDesc_ = {vp.Params(), {1, cfg_.fps}};
        const int fps = cfg_.fps;
        const int64_t start = NowUs();
        vp.SetStartUs(start);
        SetEvent(initDone);  // initErr/initDone must not be touched after this

        int64_t n = 0, dropped = 0, lastStats = start;
        while (!stop_) {
            const int64_t target = start + n * 1'000'000 / fps;
            const int64_t now = NowUs();
            if (now < target) {
                const int64_t wait = target - now;
                if (wait > 1500) Sleep(static_cast<DWORD>((wait - 1000) / 1000));
                else SwitchToThread();
                continue;
            }
            // Fell behind (game hogging the GPU, system hitch): skip ahead instead of bursting.
            if (now - target > 2 * 1'000'000 / fps) {
                const int64_t catchUp = (now - start) * fps / 1'000'000;
                if (catchUp > n) {
                    dropped += catchUp - n;
                    n = catchUp;
                }
            }
            vp.Tick(n, ring_);
            ++n;

            if (now - lastStats > 60'000'000) {
                lastStats = now;
                Log("Stats: buffer %.1f MB, %lld frames encoded, %lld skipped", ring_.BytesApprox() / 1048576.0,
                    static_cast<long long>(n), static_cast<long long>(dropped));
            }
        }
    }
    timeEndPeriod(1);
}

void Recorder::AudioThread(std::string* initErr, HANDLE initDone) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
    HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    {
        AudioEngine ae;
        std::string err;
        if (!ae.Init(cfg_, err)) {
            *initErr = err.empty() ? "unknown error" : err;
            SetEvent(initDone);
            if (SUCCEEDED(co)) CoUninitialize();
            return;
        }
        audioDescs_ = ae.Tracks();
        ring_.SetAudioTracks(audioDescs_.size());
        SetEvent(initDone);

        while (!stop_) {
            ae.Poll(ring_);
            Sleep(10);
        }
    }
    if (SUCCEEDED(co)) CoUninitialize();
}

void Recorder::SaveClip(HWND notifyWnd, const std::wstring& folder) {
    if (!running_) return;

    auto snap = std::make_shared<PacketRing::Snapshot>();
    if (!ring_.Take(static_cast<int64_t>(cfg_.clipSeconds) * 1'000'000, *snap)) {
        PostMessageW(notifyWnd, WM_APP_CLIP_DONE, 0, reinterpret_cast<LPARAM>(new std::wstring(L"Nothing buffered yet")));
        return;
    }

    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    const std::wstring path = MakeClipPath(folder);
    const StreamDesc v = videoDesc_;
    const std::vector<StreamDesc> a = audioDescs_;
    const double secs = (snap->video.back().tsUs - snap->video.front().tsUs) / 1e6;
    Log("Saving %.1f s clip (%zu video packets, %zu audio tracks) -> %s", secs, snap->video.size(), a.size(),
        ToUtf8(path).c_str());

    ++g_activeSaves;
    std::thread([snap, v, a, path, notifyWnd] {
        std::string err;
        const bool ok = WriteClip(path, *snap, v, a, err);
        if (ok) Log("Saved %s", ToUtf8(path).c_str());
        else Log("Save failed: %s", err.c_str());
        PostMessageW(notifyWnd, WM_APP_CLIP_DONE, ok ? 1 : 0,
                     reinterpret_cast<LPARAM>(new std::wstring(ok ? path : ToWide(err))));
        --g_activeSaves;
    }).detach();
}

void WaitForPendingSaves(DWORD timeoutMs) {
    const DWORD start = GetTickCount();
    while (g_activeSaves > 0 && GetTickCount() - start < timeoutMs) Sleep(20);
}

}  // namespace sc
