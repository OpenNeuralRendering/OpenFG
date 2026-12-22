// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from OpenRR (asi/src/rr_lang.hpp).
// OpenFG menu language files: <host_dir>\openfg-amd\lang\<name>.txt, configured via
// [Plugin.openfg-amd] Language in OptiScaler.ini ("auto" follows Windows UI language;
// empty or "English" uses built-in English texts).
//
// Format:
//   msgid "Frame Generation Settings"   English text, matching English.txt
//   msgstr "帧生成设置"                 Translation; empty or missing falls back to English
//
// Metadata entries:
//   msgid "@language"                   Display name shown in the Language dropdown
//   msgid "@font"                       Optional font path (relative to lang\ or absolute)
//
// Any translation whose printf conversions (%d, %.2f, %s, ...) do not match the English msgid
// in the exact same order is ignored so malformed catalogs can never crash snprintf.
#pragma once

#include "ofg_path_u8.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <deque>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ofg::lang {

struct Table {
    std::string name;                  // stem without .txt ("" for built-in English)
    std::string display;               // @language
    std::string font;                  // @font
    std::deque<std::string> store;     // backing storage for map/derived views
    std::unordered_map<std::string_view, std::string_view> map;
    std::unordered_map<std::string_view, std::string_view> derived;
    std::string letters;               // concatenated translations for codepoint inspection
    std::vector<unsigned> code_points; // unique non-ASCII BMP codepoints in this catalog
    int entries = 0;
    int rejected = 0;
};

inline Table& table() {
    static Table t;
    return t;
}

// True while OptiScaler's loaded font lacks glyphs for the active non-Latin language:
// UI stays readable in English instead of rendering tofu boxes.
inline bool& suspended() {
    static bool s = false;
    return s;
}

inline std::string lower_ascii(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

inline std::string trim_ascii(std::string s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

// True if UTF-8 string contains any Unicode codepoint above Latin-1 Supplement (U+00FF).
inline bool has_non_latin(std::string_view s) {
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        if (i + n > s.size()) break;
        unsigned cp = n == 1 ? c : n == 2 ? (c & 0x1Fu) : n == 3 ? (c & 0x0Fu) : (c & 0x07u);
        for (size_t k = 1; k < n; ++k) {
            cp = (cp << 6) | (static_cast<unsigned char>(s[i + k]) & 0x3Fu);
        }
        i += n;
        if (cp > 0x00FFu) return true;
    }
    return false;
}

inline bool needs_non_latin_font() {
    const auto& cps = table().code_points;
    return std::any_of(cps.begin(), cps.end(), [](unsigned cp) { return cp > 0x00FFu; });
}

// Extracts printf format conversions in order ("%u%u%s") to enforce exact format-string parity.
inline std::string conversions(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '%') continue;
        const size_t start = i++;
        while (i < s.size() && std::strchr("-+#0123456789.*hljztL", s[i])) ++i;
        if (i < s.size() && std::strchr("diouxXeEfgGaAcspn%", s[i])) {
            out.append(s.substr(start, i - start + 1));
        } else {
            i = start;
        }
    }
    return out;
}

inline bool unquote(const std::string& line, size_t from, std::string* out) {
    const size_t q = line.find('"', from);
    if (q == std::string::npos) return false;
    const size_t end = line.rfind('"');
    if (end <= q) return false;
    for (size_t i = q + 1; i < end; ++i) {
        char c = line[i];
        if (c == '\\' && i + 1 < end) {
            const char e = line[++i];
            c = e == 'n' ? '\n' : e == 't' ? '\t' : e == '0' ? '\0' : e;
        }
        *out += c;
    }
    return true;
}

inline std::vector<std::pair<std::string, std::string>> read_file(const std::string& path) {
    std::vector<std::pair<std::string, std::string>> entries;
    FILE* f = ofg::u8::fopen(path.c_str(), "rb");
    if (!f) return entries;
    std::string text;
    char buf[65536];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
    std::fclose(f);
    if (text.compare(0, 3, "\xEF\xBB\xBF") == 0) text.erase(0, 3);
    std::string id, str;
    int in = 0;  // 1 = msgid, 2 = msgstr
    bool have = false;
    const auto flush = [&] {
        if (have) entries.emplace_back(id, str);
        id.clear();
        str.clear();
        have = false;
        in = 0;
    };
    size_t at = 0;
    while (at <= text.size()) {
        size_t nl = text.find('\n', at);
        if (nl == std::string::npos) nl = text.size();
        std::string line = text.substr(at, nl - at);
        at = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t b = line.find_first_not_of(" \t");
        if (b == std::string::npos || line[b] == '#') {
            if (b == std::string::npos && in == 2) flush();
            continue;
        }
        if (line.compare(b, 5, "msgid") == 0) {
            flush();
            in = 1;
            have = true;
            unquote(line, b + 5, &id);
        } else if (line.compare(b, 6, "msgstr") == 0) {
            in = 2;
            unquote(line, b + 6, &str);
        } else if (line[b] == '"') {
            if (in == 1) unquote(line, b, &id);
            else if (in == 2) unquote(line, b, &str);
        }
    }
    flush();
    return entries;
}

inline bool load(const std::string& folder, const std::string& name) {
    Table& t = table();
    t = Table{};
    if (name.empty() || folder.empty()) return true;
    const auto entries = read_file(folder + "\\" + name + ".txt");
    if (entries.empty()) return false;
    t.name = name;
    for (const auto& [id, str] : entries) {
        if (id == "@language") {
            t.display = str;
            continue;
        }
        if (id == "@font") {
            t.font = str;
            continue;
        }
        if (id.empty() || str.empty() || id == str) continue;
        if (conversions(id) != conversions(str)) {
            ++t.rejected;
            continue;
        }
        const std::string& k = t.store.emplace_back(id);
        const std::string& v = t.store.emplace_back(str);
        if (t.map.emplace(k, v).second) {
            ++t.entries;
            t.letters += str;
        }
    }
    std::vector<bool> seen(0x10000, false);
    for (size_t i = 0; i < t.letters.size();) {
        const unsigned char c = static_cast<unsigned char>(t.letters[i]);
        const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        if (i + n > t.letters.size()) break;
        unsigned cp = n == 1 ? c : n == 2 ? (c & 0x1Fu) : n == 3 ? (c & 0x0Fu) : (c & 0x07u);
        for (size_t k = 1; k < n; ++k) {
            cp = (cp << 6) | (static_cast<unsigned char>(t.letters[i + k]) & 0x3Fu);
        }
        i += n;
        if (cp >= 0x80 && cp < 0x10000 && !seen[cp]) {
            seen[cp] = true;
            t.code_points.push_back(cp);
        }
    }
    return true;
}

inline const char* tr(const char* en) {
    Table& t = table();
    if (t.map.empty() || suspended() || !en || !*en) return en;
    const std::string_view v(en);
    if (const auto it = t.map.find(v); it != t.map.end()) return it->second.data();
    const size_t hash = v.find("##");
    if (hash == std::string_view::npos || hash == 0) return en;
    if (const auto it = t.derived.find(v); it != t.derived.end()) return it->second.data();
    const auto head = t.map.find(v.substr(0, hash));
    if (head == t.map.end()) return en;
    const std::string& k = t.store.emplace_back(v);
    const std::string& d = t.store.emplace_back(std::string(head->second) + std::string(v.substr(hash)));
    t.derived.emplace(k, d);
    return d.c_str();
}

inline std::string tr(const std::string& en) { return tr(en.c_str()); }

inline const char* tr_items(const char* items) {
    Table& t = table();
    if (t.map.empty() || suspended() || !items) return items;
    size_t n = 0;
    while (items[n]) n += std::strlen(items + n) + 1;
    const std::string_view v(items, n + 1);
    if (const auto it = t.derived.find(v); it != t.derived.end()) return it->second.data();
    std::string out;
    for (const char* p = items; *p; p += std::strlen(p) + 1) {
        out += tr(p);
        out += '\0';
    }
    out += '\0';
    const std::string& k = t.store.emplace_back(v);
    const std::string& d = t.store.emplace_back(out);
    t.derived.emplace(k, d);
    return d.data();
}

inline bool catalog_exists(const std::string& folder, const std::string& stem) {
    if (folder.empty() || stem.empty()) return false;
#ifdef _WIN32
    const DWORD attrs = ofg::u8::attributes(folder + "\\" + stem + ".txt");
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
#else
    std::error_code ec;
    return std::filesystem::is_regular_file(ofg::u8::path(folder + "/" + stem + ".txt"), ec);
#endif
}

// Auto-detects Windows UI language and maps it to an available catalog stem in `folder` ("" for English).
inline std::string detect_system_language(const std::string& folder) {
#ifdef _WIN32
    const LANGID lid = GetUserDefaultUILanguage();
    const WORD primary = PRIMARYLANGID(lid);
    const WORD sub = SUBLANGID(lid);
    std::vector<std::string> candidates;
    if (primary == LANG_CHINESE) {
        if (sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG || sub == SUBLANG_CHINESE_MACAU) {
            candidates = {"zh-TW", "zh-CN"};
        } else {
            candidates = {"zh-CN"};
        }
    } else if (primary == LANG_JAPANESE) {
        candidates = {"ja"};
    } else if (primary == LANG_KOREAN) {
        candidates = {"ko"};
    } else if (primary == LANG_PORTUGUESE) {
        if (sub == SUBLANG_PORTUGUESE_BRAZILIAN) {
            candidates = {"pt-BR"};
        } else {
            candidates = {"pt-PT", "pt-BR"};
        }
    }
    for (const std::string& cand : candidates) {
        if (catalog_exists(folder, cand)) return cand;
    }
#else
    (void)folder;
#endif
    return {};
}

// Resolves configured Language setting ("auto", "", "English", or catalog stem) to a concrete catalog stem ("" = English).
inline std::string resolve_language(const std::string& folder, const std::string& setting) {
    const std::string trimmed = trim_ascii(setting);
    const std::string low = lower_ascii(trimmed);
    if (low == "auto") return detect_system_language(folder);
    if (low.empty() || low == "en" || low == "english") return {};
    return trimmed;
}

// Lists available language files in `folder`: (stem without .txt, display name). English ("") is first.
inline std::vector<std::pair<std::string, std::string>> list(const std::string& folder) {
    std::vector<std::pair<std::string, std::string>> out{{"", "English"}};
#ifdef _WIN32
    if (folder.empty()) return out;
    ofg::u8::list(folder + "\\*.txt", [&](const std::string& file, DWORD attributes) {
        if (attributes & FILE_ATTRIBUTE_DIRECTORY) return;
        if (file.size() <= 4) return;
        const std::string stem = file.substr(0, file.size() - 4);
        const std::string low = lower_ascii(stem);
        if (low == "readme" || low == "english") return;
        std::string shown = stem;
        for (const auto& [id, str] : read_file(folder + "\\" + file)) {
            if (id == "@language") {
                if (!str.empty()) shown = str;
                break;
            }
        }
        out.emplace_back(stem, shown);
    });
    if (out.size() > 2) {
        std::sort(out.begin() + 1, out.end(),
                  [](const auto& a, const auto& b) { return lower_ascii(a.first) < lower_ascii(b.first); });
    }
#else
    (void)folder;
#endif
    return out;
}

// Called each UI frame: reloads catalog when the resolved language changes or its .txt file timestamp changes (<= 1 Hz).
inline bool sync(const std::string& folder, const std::string& setting) {
#ifdef _WIN32
    static std::string loaded_folder;
    static std::string loaded = "\x01";
    static FILETIME stamp{};
    static ULONGLONG checked = 0;

    const std::string name = resolve_language(folder, setting);
    const ULONGLONG now = GetTickCount64();
    FILETIME ft{};
    if (name == loaded && folder == loaded_folder) {
        if (name.empty() || (now >= checked && now - checked < 1000)) return false;
        checked = now;
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!ofg::u8::attributes_ex(folder + "\\" + name + ".txt", &a)) return false;
        if (CompareFileTime(&a.ftLastWriteTime, &stamp) == 0) return false;
        ft = a.ftLastWriteTime;
    } else {
        WIN32_FILE_ATTRIBUTE_DATA a{};
        if (!name.empty() && !folder.empty() && ofg::u8::attributes_ex(folder + "\\" + name + ".txt", &a)) {
            ft = a.ftLastWriteTime;
        }
    }
    loaded_folder = folder;
    loaded = name;
    stamp = ft;
    checked = now;
    load(folder, name);
    suspended() = false;
    return true;
#else
    (void)folder;
    (void)setting;
    return false;
#endif
}

}  // namespace ofg::lang
