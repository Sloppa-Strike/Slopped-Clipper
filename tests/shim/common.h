#pragma once
// Linux test shim replacing src/common.h
#include <cstdint>
#include <cstdio>
#include <string>
#include <memory>
extern "C" {
#include <libavutil/error.h>
}
namespace sc {
inline std::string ToUtf8(const std::wstring& w) { std::string s; for (wchar_t c : w) s += (char)c; return s; }
inline std::string AvErr(int e) { char b[128]; av_strerror(e, b, sizeof b); return b; }
template <class... A> inline void Log(const char* f, A... a) { fprintf(stderr, f, a...); fputc('\n', stderr); }
}
inline int DeleteFileW(const wchar_t* p) { std::string s; for (; *p; ++p) s += (char)*p; return remove(s.c_str()) == 0; }
