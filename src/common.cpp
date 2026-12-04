#include "common.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <mutex>

extern "C" {
#include <libavutil/error.h>
#include <libavutil/log.h>
}

namespace sc {

namespace {
std::mutex g_logMutex;
FILE* g_logFile = nullptr;

void FfmpegLogCallback(void* avcl, int level, const char* fmt, va_list vl) {
    if (level > AV_LOG_WARNING) return;
    char line[1024];
    int prefix = 1;
    av_log_format_line(avcl, level, fmt, vl, line, sizeof(line), &prefix);
    size_t n = strlen(line);
    while (n && (line[n - 1] == '\n' || line[n - 1] == '\r')) line[--n] = 0;
    if (n) Log("[ffmpeg] %s", line);
}
}  // namespace

int64_t NowUs() {
    static const int64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return static_cast<int64_t>(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    const int64_t q = c.QuadPart;
    return (q / freq) * 1000000 + (q % freq) * 1000000 / freq;
}

std::wstring ExeDir() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(std::size(buf)));
    std::wstring p(buf, n);
    size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? L"." : p.substr(0, slash);
}

std::string ToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring ToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

std::string HrStr(HRESULT hr) {
    char buf[32];
    snprintf(buf, sizeof(buf), "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

std::string AvErr(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(err, buf, sizeof(buf));
    return buf;
}

void LogInit(const std::wstring& path) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (!g_logFile) g_logFile = _wfopen(path.c_str(), L"w");
    av_log_set_callback(FfmpegLogCallback);
}

void LogShutdown() {
    av_log_set_callback(av_log_default_callback);
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_logFile) fclose(g_logFile);
    g_logFile = nullptr;
}

void Log(const char* fmt, ...) {
    char msg[2048];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    SYSTEMTIME st;
    GetLocalTime(&st);
    char line[2200];
    snprintf(line, sizeof(line), "%02d:%02d:%02d.%03d [%5lu] %s\n", st.wHour, st.wMinute, st.wSecond,
             st.wMilliseconds, static_cast<unsigned long>(GetCurrentThreadId()), msg);

    OutputDebugStringA(line);
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_logFile) {
        fputs(line, g_logFile);
        fflush(g_logFile);
    }
}

}  // namespace sc
