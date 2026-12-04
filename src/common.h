#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wrl/client.h>

#include <cstdint>
#include <string>

using Microsoft::WRL::ComPtr;

namespace sc {

// Monotonic clock in microseconds, derived from QueryPerformanceCounter.
// WASAPI's QPC positions (100 ns units) convert to the same timeline via /10.
int64_t NowUs();

std::wstring ExeDir();
std::string ToUtf8(const std::wstring& w);
std::wstring ToWide(const std::string& s);

std::string HrStr(HRESULT hr);
std::string AvErr(int err);

void LogInit(const std::wstring& path);
void LogShutdown();
void Log(const char* fmt, ...);

}  // namespace sc
