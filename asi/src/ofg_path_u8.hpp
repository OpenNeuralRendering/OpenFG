// SPDX-License-Identifier: MIT
// Ported from OpenRR (asi/src/rr_path_u8.hpp & rr_path_win.hpp), originally adapted from DLSSNR-AMD (MIT, Copyright (c) 2026 mochizuki0323).
#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>

namespace ofg::u8 {

inline std::wstring wide(const char* s) {
    std::wstring w;
    if (!s) return w;
    const auto* p = reinterpret_cast<const unsigned char*>(s);
    while (*p) {
        unsigned c = *p, n = 0;
        if (c < 0x80) n = 0;
        else if ((c & 0xE0) == 0xC0) { c &= 0x1F; n = 1; }
        else if ((c & 0xF0) == 0xE0) { c &= 0x0F; n = 2; }
        else if ((c & 0xF8) == 0xF0) { c &= 0x07; n = 3; }
        else { w.push_back(wchar_t(0xFFFD)); ++p; continue; }
        unsigned k = 1;
        for (; k <= n; ++k) {
            if ((p[k] & 0xC0) != 0x80) break;
            c = (c << 6) | (p[k] & 0x3F);
        }
        if (k <= n) { w.push_back(wchar_t(0xFFFD)); p += k; continue; }
        p += n + 1;
        if (sizeof(wchar_t) == 2 && c >= 0x10000) {
            c -= 0x10000;
            w.push_back(wchar_t(0xD800 + (c >> 10)));
            w.push_back(wchar_t(0xDC00 + (c & 0x3FF)));
        } else {
            w.push_back(wchar_t(c));
        }
    }
    return w;
}

inline std::wstring wide(const std::string& s) { return wide(s.c_str()); }

inline std::string narrow(const wchar_t* w) {
    std::string s;
    if (!w) return s;
    for (; *w; ++w) {
        unsigned c = unsigned(*w);
        if (sizeof(wchar_t) == 2 && c >= 0xD800 && c < 0xDC00 && unsigned(w[1]) >= 0xDC00 && unsigned(w[1]) < 0xE000) {
            c = 0x10000 + ((c - 0xD800) << 10) + (unsigned(w[1]) - 0xDC00);
            ++w;
        }
        if (c < 0x80) s.push_back(char(c));
        else if (c < 0x800) { s.push_back(char(0xC0 | (c >> 6))); s.push_back(char(0x80 | (c & 0x3F))); }
        else if (c < 0x10000) {
            s.push_back(char(0xE0 | (c >> 12))); s.push_back(char(0x80 | ((c >> 6) & 0x3F)));
            s.push_back(char(0x80 | (c & 0x3F)));
        } else {
            s.push_back(char(0xF0 | (c >> 18))); s.push_back(char(0x80 | ((c >> 12) & 0x3F)));
            s.push_back(char(0x80 | ((c >> 6) & 0x3F))); s.push_back(char(0x80 | (c & 0x3F)));
        }
    }
    return s;
}

inline std::string narrow(const std::wstring& w) { return narrow(w.c_str()); }

inline std::filesystem::path path(const char* s) {
#ifdef _WIN32
    return std::filesystem::path(wide(s));
#else
    return std::filesystem::path(s ? s : "");
#endif
}

inline std::filesystem::path path(const std::string& s) { return path(s.c_str()); }
inline const std::filesystem::path& path(const std::filesystem::path& p) { return p; }

inline std::string text(const std::filesystem::path& p) {
#ifdef _WIN32
    return narrow(p.wstring());
#else
    return p.string();
#endif
}

inline FILE* fopen(const char* p, const char* mode) {
#ifdef _WIN32
    return ::_wfopen(wide(p).c_str(), wide(mode).c_str());
#else
    return std::fopen(p, mode);
#endif
}

inline FILE* fopen(const std::string& p, const char* mode) { return fopen(p.c_str(), mode); }

// Normalizes INI file bytes read in binary mode: converts UTF-16 LE/BE BOM files to UTF-8 and strips UTF-8 BOM.
inline void decode_ini_text(std::string& text) {
    if (text.size() >= 2 && static_cast<unsigned char>(text[0]) == 0xFF && static_cast<unsigned char>(text[1]) == 0xFE) {
        std::wstring w((text.size() - 2) / 2, L'\0');
        for (size_t i = 0; i < w.size(); ++i) {
            w[i] = wchar_t(static_cast<unsigned char>(text[2 + 2 * i]) |
                           (static_cast<unsigned char>(text[3 + 2 * i]) << 8));
        }
        text = narrow(w);
    } else if (text.size() >= 2 && static_cast<unsigned char>(text[0]) == 0xFE && static_cast<unsigned char>(text[1]) == 0xFF) {
        std::wstring w((text.size() - 2) / 2, L'\0');
        for (size_t i = 0; i < w.size(); ++i) {
            w[i] = wchar_t((static_cast<unsigned char>(text[2 + 2 * i]) << 8) |
                           static_cast<unsigned char>(text[3 + 2 * i]));
        }
        text = narrow(w);
    }
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) {
        text.erase(0, 3);
    }
}

#ifdef _WIN32

inline DWORD attributes(const std::string& p) {
    DWORD r, e;
    { const std::wstring w = wide(p); r = GetFileAttributesW(w.c_str()); e = GetLastError(); }
    SetLastError(e);
    return r;
}

inline BOOL attributes_ex(const std::string& p, WIN32_FILE_ATTRIBUTE_DATA* d) {
    BOOL r;
    DWORD e;
    { const std::wstring w = wide(p); r = GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, d); e = GetLastError(); }
    SetLastError(e);
    return r;
}

inline HANDLE create_file(const std::string& p, DWORD access, DWORD share, SECURITY_ATTRIBUTES* sa, DWORD disposition,
                          DWORD flags, HANDLE templ) {
    HANDLE r;
    DWORD e;
    { const std::wstring w = wide(p); r = CreateFileW(w.c_str(), access, share, sa, disposition, flags, templ); e = GetLastError(); }
    SetLastError(e);
    return r;
}

template <class F>
inline void list(const std::string& pattern, F f) {
    WIN32_FIND_DATAW fd{};
    const HANDLE h = FindFirstFileW(wide(pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        f(narrow(fd.cFileName), fd.dwFileAttributes);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

inline DWORD profile(const char* section, const char* key, const char* def, char* out, DWORD size, const char* file) {
    const auto lower_s = [](std::string s) {
        for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    const auto trim_s = [](std::string s) {
        const size_t a = s.find_first_not_of(" \t\r\n");
        if (a == std::string::npos) return std::string();
        return s.substr(a, s.find_last_not_of(" \t\r\n") - a + 1);
    };
    std::string value = def ? def : "";
    std::string text;
    if (FILE* f = fopen(file, "rb")) {
        char buf[4096];
        for (size_t got; (got = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, got);
        std::fclose(f);
    }
    decode_ini_text(text);
    const std::string want_sec = lower_s(section ? section : "");
    const std::string want_key = lower_s(key ? key : "");
    bool in = false;
    for (size_t at = 0; at < text.size();) {
        const size_t eol = text.find('\n', at);
        std::string line = trim_s(text.substr(at, eol == std::string::npos ? std::string::npos : eol - at));
        at = eol == std::string::npos ? text.size() : eol + 1;
        if (line.empty() || line.front() == ';' || line.front() == '#') continue;
        if (line.front() == '[') {
            const size_t close = line.find(']');
            const bool was = in;
            in = lower_s(trim_s(line.substr(1, close == std::string::npos ? std::string::npos : close - 1))) == want_sec;
            if (was && !in) break;
            continue;
        }
        const size_t eq = line.find('=');
        if (!in || eq == std::string::npos || lower_s(trim_s(line.substr(0, eq))) != want_key) continue;
        value = trim_s(line.substr(eq + 1));
        if (value.size() >= 2 && (value.front() == '"' || value.front() == '\'') && value.back() == value.front()) {
            value = value.substr(1, value.size() - 2);
        } else {
            const size_t c = value.find_first_of(";#");
            if (c != std::string::npos) value = trim_s(value.substr(0, c));
        }
        break;
    }
    if (!size) return 0;
    const size_t n = std::min<size_t>(value.size(), size - 1);
    std::memcpy(out, value.data(), n);
    out[n] = 0;
    return DWORD(n);
}

inline DWORD profile(const char* section, const char* key, const char* def, char* out, DWORD size, const std::string& file) {
    return profile(section, key, def, out, size, file.c_str());
}

#endif  // _WIN32

}  // namespace ofg::u8
