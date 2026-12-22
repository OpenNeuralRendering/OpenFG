// SPDX-License-Identifier: GPL-3.0-or-later
// OptiScaler Plugin API v3 integration: settings via host Get*/Set*/SaveSettings ([Plugin.openfg-amd]),
// RegisterProvider("OpenFG", OptiProvider_Dlssg, ...), RegisterTab UI, and OpenRR-style UTF-8 i18n
// with automatic CJK font detection and one-click OptiScaler.ini configuration.
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "ofg_lang.hpp"
#include "ofg_path_u8.hpp"
#include "ofg_settings.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#ifndef OPENFG_BUILD_STAMP
#define OPENFG_BUILD_STAMP "dev"
#endif

namespace fs = std::filesystem;

namespace ofg::asi {
namespace {

const OptiPluginApi* g_api = nullptr;
OptiPlugin* g_plugin = nullptr;
std::atomic<bool> g_active{false};
std::atomic<bool> g_provider_registered{false};
std::atomic<bool> g_disabled_at_launch{false};
std::atomic<bool> g_missing_provider_api{false};
std::atomic<unsigned> g_opts_gen{0};

std::mutex g_cfg_m;
Settings g_cfg;

std::mutex g_status_m;
StatusSnapshot g_status;

std::mutex g_log_m;
FILE* g_log_fp = nullptr;
std::wstring g_host_dir;
std::wstring g_self_dir;

std::string trim(std::string s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

bool is_existing_file(const std::string& p) {
    if (p.empty()) return false;
    const DWORD attrs = ofg::u8::attributes(p);
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool is_existing_dir(const std::string& p) {
    if (p.empty()) return false;
    const DWORD attrs = ofg::u8::attributes(p);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
}

bool is_abs_path(const std::string& p) {
    return (p.size() >= 2 && p[1] == ':') || (!p.empty() && (p[0] == '\\' || p[0] == '/'));
}

std::wstring dir_of_module(HMODULE m) {
    wchar_t buf[MAX_PATH * 4] = {};
    const DWORD n = GetModuleFileNameW(m, buf, DWORD(std::size(buf)));
    if (n == 0 || n >= std::size(buf)) return {};
    return fs::path(buf).parent_path().wstring();
}

std::string host_dir_u8() {
    std::wstring h = host_dir_w();
    if (h.empty()) h = self_dir_w();
    return ofg::u8::narrow(h);
}

std::string lang_folder() {
    const std::wstring h = host_dir_w();
    const std::wstring s = self_dir_w();
    std::vector<fs::path> candidates;
    if (!h.empty()) {
        candidates.push_back(fs::path(h) / L"openfg-amd" / L"lang");
    }
    if (!s.empty()) {
        const fs::path sp(s);
        candidates.push_back(sp / L"openfg-amd" / L"lang");
        if (sp.has_parent_path()) {
            candidates.push_back(sp.parent_path() / L"openfg-amd" / L"lang");
            if (sp.parent_path().has_parent_path()) {
                candidates.push_back(sp.parent_path().parent_path() / L"openfg-amd" / L"lang");
            }
        }
    }
    if (!h.empty()) {
        candidates.push_back(fs::path(h) / L"lang");
    }
    for (const fs::path& cand : candidates) {
        const std::string u8 = ofg::u8::text(cand);
        if (is_existing_dir(u8)) return u8;
    }
    const std::string base = host_dir_u8();
    return base.empty() ? std::string("openfg-amd\\lang") : (base + "\\openfg-amd\\lang");
}

std::string optiscaler_ini_path() {
    const std::string base = host_dir_u8();
    return (base.empty() ? std::string() : base + "\\") + "OptiScaler.ini";
}

bool optiscaler_has_custom_ttf() {
    const std::string ini_path = optiscaler_ini_path();
    char hq_buf[32] = {};
    ofg::u8::profile("Menu", "UseHQFont", "auto", hq_buf, sizeof(hq_buf), ini_path);
    const std::string hq = lower(trim(hq_buf));
    if (hq == "false" || hq == "0" || hq == "off" || hq == "no") return false;

    char font_buf[1024] = {};
    ofg::u8::profile("Menu", "TTFFontPath", "auto", font_buf, sizeof(font_buf), ini_path);
    const std::string raw = trim(font_buf);
    if (raw.empty() || lower(raw) == "auto") return false;
    if (is_existing_file(raw)) return true;
    const std::string base = host_dir_u8();
    if (!is_abs_path(raw) && !base.empty() && is_existing_file(base + "\\" + raw)) return true;
    return false;
}

std::string pick_cjk_font_path() {
    const std::string folder = lang_folder();
    std::vector<std::string> candidates;

    const std::string& named = ofg::lang::table().font;
    if (!named.empty()) {
        candidates.push_back(is_abs_path(named) ? named : folder + "\\" + named);
    }
    candidates.push_back(folder + "\\fonts\\NotoSansCJKsc-Regular.ttf");

    // Any user-supplied NotoSansCJK*.ttf placed in openfg-amd\lang\fonts
    ofg::u8::list(folder + "\\fonts\\NotoSansCJK*.ttf", [&](const std::string& file, DWORD attrs) {
        if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
            candidates.push_back(folder + "\\fonts\\" + file);
        }
    });

    const std::string active_lang = lower(ofg::lang::table().name);
    if (active_lang.rfind("ja", 0) == 0) {
        candidates.push_back("C:\\Windows\\Fonts\\YuGothM.ttc");
        candidates.push_back("C:\\Windows\\Fonts\\YuGothR.ttc");
        candidates.push_back("C:\\Windows\\Fonts\\meiryo.ttc");
        candidates.push_back("C:\\Windows\\Fonts\\msyh.ttc");
        candidates.push_back("C:\\Windows\\Fonts\\simhei.ttf");
        candidates.push_back("C:\\Windows\\Fonts\\malgun.ttf");
    } else if (active_lang.rfind("ko", 0) == 0) {
        candidates.push_back("C:\\Windows\\Fonts\\malgun.ttf");
        candidates.push_back("C:\\Windows\\Fonts\\msyh.ttc");
        candidates.push_back("C:\\Windows\\Fonts\\simhei.ttf");
        candidates.push_back("C:\\Windows\\Fonts\\YuGothM.ttc");
        candidates.push_back("C:\\Windows\\Fonts\\YuGothR.ttc");
        candidates.push_back("C:\\Windows\\Fonts\\meiryo.ttc");
    } else {
        candidates.push_back("C:\\Windows\\Fonts\\msyh.ttc");
        candidates.push_back("C:\\Windows\\Fonts\\simhei.ttf");
        candidates.push_back("C:\\Windows\\Fonts\\YuGothM.ttc");
        candidates.push_back("C:\\Windows\\Fonts\\YuGothR.ttc");
        candidates.push_back("C:\\Windows\\Fonts\\meiryo.ttc");
        candidates.push_back("C:\\Windows\\Fonts\\malgun.ttf");
    }

    for (std::string& c : candidates) {
        std::replace(c.begin(), c.end(), '/', '\\');
        if (is_existing_file(c)) return c;
    }
    return {};
}

// Lightweight in-place INI editor for OptiScaler.ini (preserves comments, section order, and line endings).
class IniFile {
public:
    explicit IniFile(std::string path_u8) : path_(std::move(path_u8)) {}

    bool load() {
        const HANDLE h = ofg::u8::create_file(path_, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                              FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        std::string raw;
        char buf[4096];
        DWORD got = 0;
        bool ok = true;
        while ((ok = (ReadFile(h, buf, sizeof buf, &got, nullptr) != 0)) && got > 0) {
            raw.append(buf, got);
        }
        CloseHandle(h);
        if (!ok) return false;
        ofg::u8::decode_ini_text(raw);
        text_ = std::move(raw);
        crlf_ = text_.empty() || text_.find("\r\n") != std::string::npos;
        return true;
    }

    std::string get(const std::string& sec, const std::string& key, const std::string& def = {}) const {
        const std::string want_s = lower(sec), want_k = lower(key);
        std::string cur_s;
        for (size_t at = 0; at < text_.size();) {
            const size_t eol = text_.find('\n', at);
            const std::string line = text_.substr(at, eol == std::string::npos ? std::string::npos : eol - at);
            at = eol == std::string::npos ? text_.size() : eol + 1;
            const std::string t = trim(line);
            if (t.empty() || t.front() == ';' || t.front() == '#') continue;
            if (t.front() == '[') {
                const size_t e = t.find(']');
                cur_s = lower(trim(t.substr(1, e == std::string::npos ? std::string::npos : e - 1)));
                continue;
            }
            const size_t eq = t.find('=');
            if (cur_s == want_s && eq != std::string::npos && lower(trim(t.substr(0, eq))) == want_k) {
                return trim(t.substr(eq + 1));
            }
        }
        return def;
    }

    void set(const std::string& sec, const std::string& key, const std::string& value) {
        const std::string want_s = lower(sec), want_k = lower(key);
        const std::string nl = crlf_ ? "\r\n" : "\n";
        std::string out, cur_s;
        bool done = false;
        for (size_t at = 0; at < text_.size();) {
            const size_t eol = text_.find('\n', at);
            const std::string line = text_.substr(at, eol == std::string::npos ? std::string::npos : eol - at + 1);
            at = eol == std::string::npos ? text_.size() : eol + 1;
            const std::string t = trim(line);
            const bool is_comment = t.empty() || t.front() == ';' || t.front() == '#';
            if (!is_comment && t.front() == '[') {
                if (!done && cur_s == want_s) {
                    if (!out.empty() && out.back() != '\n') out += nl;
                    out += key + "=" + value + nl;
                    done = true;
                }
                const size_t e = t.find(']');
                cur_s = lower(trim(t.substr(1, e == std::string::npos ? std::string::npos : e - 1)));
            } else if (!is_comment && cur_s == want_s) {
                const size_t eq = t.find('=');
                if (eq != std::string::npos && lower(trim(t.substr(0, eq))) == want_k) {
                    if (!done) {
                        out += key + "=" + value + (!line.empty() && line.back() == '\n' ? nl : "");
                        done = true;
                    }
                    continue;
                }
            }
            out += line;
        }
        if (!done) {
            if (!out.empty() && out.back() != '\n') out += nl;
            if (cur_s != want_s) {
                if (!out.empty()) out += nl;
                out += "[" + sec + "]" + nl;
            }
            out += key + "=" + value + nl;
        }
        if (out != text_) {
            text_ = std::move(out);
            dirty_ = true;
        }
    }

    bool save() {
        if (!dirty_) return true;
        const std::string tmp_u8 = path_ + ".openfg.tmp";
        FILE* f = ofg::u8::fopen(tmp_u8.c_str(), "wb");
        if (!f) return false;
        const bool wrote = text_.empty() || std::fwrite(text_.data(), 1, text_.size(), f) == text_.size();
        const bool closed = std::fclose(f) == 0;
        const std::wstring tmp_w = ofg::u8::wide(tmp_u8);
        const std::wstring dst_w = ofg::u8::wide(path_);
        bool moved = false;
        if (wrote && closed) {
            for (int attempt = 0; attempt < 3; ++attempt) {
                if (MoveFileExW(tmp_w.c_str(), dst_w.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    moved = true;
                    break;
                }
                const DWORD err = GetLastError();
                if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) break;
                Sleep(10);
            }
        }
        if (!moved) {
            DeleteFileW(tmp_w.c_str());
            return false;
        }
        dirty_ = false;
        return true;
    }

private:
    std::string path_;
    std::string text_;
    bool crlf_ = true;
    bool dirty_ = false;
};

struct IniStamp {
    uint64_t mtime = 0;
    uint64_t size = 0;
    bool valid() const { return mtime != 0; }
    bool operator==(const IniStamp& o) const { return mtime == o.mtime && size == o.size; }
    bool operator!=(const IniStamp& o) const { return !(*this == o); }
};

IniStamp ini_stamp(const std::string& p) {
    WIN32_FILE_ATTRIBUTE_DATA d{};
    if (!ofg::u8::attributes_ex(p, &d)) return {};
    return {
        (uint64_t(d.ftLastWriteTime.dwHighDateTime) << 32) | d.ftLastWriteTime.dwLowDateTime,
        (uint64_t(d.nFileSizeHigh) << 32) | d.nFileSizeLow,
    };
}

enum class FontRepairResult { Unreadable, CustomFont, Ok, Repaired };

FontRepairResult repair_cjk_font_ini(const std::string& ini_path, const std::string& font_path,
                                     bool allow_create, bool force_font_path, IniStamp* out_stamp) {
    IniFile ini(ini_path);
    if (!ini.load()) {
        const DWORD attrs = ofg::u8::attributes(ini_path);
        const DWORD err = GetLastError();
        if (!allow_create || attrs != INVALID_FILE_ATTRIBUTES || err != ERROR_FILE_NOT_FOUND) {
            return FontRepairResult::Unreadable;
        }
    }

    auto strip_ini_val = [](std::string v) {
        v = trim(v);
        if (!v.empty() && (v.front() == '"' || v.front() == '\'')) {
            const size_t end = v.find(v.front(), 1);
            return end != std::string::npos ? v.substr(1, end - 1) : v.substr(1);
        }
        const size_t c = v.find_first_of(";#");
        if (c != std::string::npos) v.resize(c);
        return trim(v);
    };

    const std::string hq = lower(strip_ini_val(ini.get("Menu", "UseHQFont", "auto")));
    const bool hq_enabled = (hq == "true" || hq == "1" || hq == "on" || hq == "yes");
    const std::string cur_font = strip_ini_val(ini.get("Menu", "TTFFontPath", "auto"));
    const bool font_auto = cur_font.empty() || lower(cur_font) == "auto";

    if (!force_font_path && !font_auto) {
        if (lower(cur_font) != lower(font_path)) return FontRepairResult::CustomFont;
        if (hq_enabled) return FontRepairResult::Ok;
    }

    ini.set("Menu", "UseHQFont", "true");
    if (force_font_path || font_auto) {
        ini.set("Menu", "TTFFontPath", font_path);
    }
    if (!ini.save()) return FontRepairResult::Unreadable;
    if (out_stamp) *out_stamp = ini_stamp(ini_path);
    return FontRepairResult::Repaired;
}

// Guards a pending [Menu] UseHQFont/TTFFontPath write against being overwritten by subsequent
// SaveSettings() or OptiScaler Save INI writes before the user restarts the game.
// Immortal singleton allocated lazily only when armed; never destroyed during DllMain/ExitProcess.
struct PendingFontGuard {
    std::mutex mutex;
    std::atomic<bool> active{false};
    std::string ini_path;
    std::string font_path;
    IniStamp last_known_stamp{};
    IniStamp pending_stamp{};
    ULONGLONG change_seen_ms = 0;
    ULONGLONG last_check_ms = 0;
    ULONGLONG last_write_ms = 0;
};

std::atomic<PendingFontGuard*> g_pending_font{nullptr};

void arm_pending_font(const std::string& ini_path, const std::string& font_path, IniStamp stamp) {
    PendingFontGuard* g = g_pending_font.load(std::memory_order_acquire);
    if (!g) {
        auto* fresh = new PendingFontGuard();
        if (g_pending_font.compare_exchange_strong(g, fresh, std::memory_order_acq_rel, std::memory_order_acquire)) {
            g = fresh;
        } else {
            delete fresh;
        }
    }
    std::lock_guard<std::mutex> lock(g->mutex);
    g->ini_path = ini_path;
    g->font_path = font_path;
    g->last_known_stamp = stamp;
    g->pending_stamp = {};
    g->change_seen_ms = 0;
    g->last_check_ms = GetTickCount64();
    g->last_write_ms = g->last_check_ms;
    g->active.store(true, std::memory_order_release);
}

void reapply_pending_font_now() {
    PendingFontGuard* g = g_pending_font.load(std::memory_order_acquire);
    if (!g || !g->active.load(std::memory_order_acquire)) return;
    std::unique_lock<std::mutex> lock(g->mutex, std::try_to_lock);
    if (!lock.owns_lock() || !g->active.load(std::memory_order_relaxed)) return;

    IniStamp new_stamp{};
    const FontRepairResult r = repair_cjk_font_ini(g->ini_path, g->font_path, /*allow_create=*/false,
                                                   /*force_font_path=*/false, &new_stamp);
    if (r == FontRepairResult::Repaired) {
        g->last_known_stamp = new_stamp;
        g->pending_stamp = {};
        g->change_seen_ms = 0;
        g->last_write_ms = GetTickCount64();
    } else if (r == FontRepairResult::CustomFont) {
        g->active.store(false, std::memory_order_release);
    } else if (r == FontRepairResult::Ok) {
        g->last_known_stamp = ini_stamp(g->ini_path);
        g->pending_stamp = {};
        g->change_seen_ms = 0;
    }
}

void poll_pending_font() {
    PendingFontGuard* g = g_pending_font.load(std::memory_order_acquire);
    if (!g || !g->active.load(std::memory_order_acquire)) return;
    std::unique_lock<std::mutex> lock(g->mutex, std::try_to_lock);
    if (!lock.owns_lock() || !g->active.load(std::memory_order_relaxed)) return;

    const ULONGLONG now = GetTickCount64();
    if (now >= g->last_check_ms && (now - g->last_check_ms) < 500) return;
    g->last_check_ms = now;

    const IniStamp cur_stamp = ini_stamp(g->ini_path);
    if (!cur_stamp.valid() || cur_stamp == g->last_known_stamp) {
        g->pending_stamp = {};
        g->change_seen_ms = 0;
        return;
    }
    if (cur_stamp != g->pending_stamp) {
        g->pending_stamp = cur_stamp;
        g->change_seen_ms = now;
        return;
    }
    if (now < g->change_seen_ms || (now - g->change_seen_ms) < 1500) return;
    if (now < g->last_write_ms || (now - g->last_write_ms) < 2000) return;

    IniStamp new_stamp{};
    const FontRepairResult r = repair_cjk_font_ini(g->ini_path, g->font_path, /*allow_create=*/false,
                                                   /*force_font_path=*/false, &new_stamp);
    if (r == FontRepairResult::Repaired) {
        g->last_known_stamp = new_stamp;
        g->pending_stamp = {};
        g->change_seen_ms = 0;
        g->last_write_ms = now;
        log_msg(OptiLog_Info, "restored OptiScaler.ini [Menu] UseHQFont/TTFFontPath after external save");
    } else if (r == FontRepairResult::CustomFont) {
        g->last_known_stamp = cur_stamp;
        g->pending_stamp = {};
        g->change_seen_ms = 0;
        g->active.store(false, std::memory_order_release);
    } else if (r == FontRepairResult::Ok) {
        g->last_known_stamp = cur_stamp;
        g->pending_stamp = {};
        g->change_seen_ms = 0;
    } else {
        g->last_write_ms = now;
    }
}

void load_settings_from_host(const OptiPluginApi* api, OptiPlugin* plugin) {
    Settings c;
    if (OPTI_API_HAS(api, GetBool)) {
        c.enabled = api->GetBool(plugin, "Enabled", true);
        c.sharp_warp = api->GetBool(plugin, "SharpWarp", false);
        c.estimate_camera = api->GetBool(plugin, "EstimateCamera", true);
        c.cubic_warp = api->GetBool(plugin, "CubicWarp", false);
        c.reflection_guard = api->GetBool(plugin, "ReflectionGuard", true);
        c.hdr_pq = api->GetBool(plugin, "HdrPQ", false);
        c.wait_for_build = api->GetBool(plugin, "WaitForBuild", false);
    }
    if (OPTI_API_HAS(api, GetInt)) {
        c.max_generated = std::clamp(int(api->GetInt(plugin, "MaxGenerated", 2)), 1, 2);
        c.hdr_paper_white = float(std::clamp(int(api->GetInt(plugin, "HdrPaperWhite", 200)), 40, 2000));
    }
    if (OPTI_API_HAS(api, GetString)) {
        char buf[1024] = {};
        if (api->GetString(plugin, "Preset", buf, sizeof buf, "C")) {
            const std::string p = lower(buf);
            c.preset = (p == "a" || p == "1") ? OFG_PRESET_A : OFG_PRESET_C;
        }
        buf[0] = '\0';
        if (api->GetString(plugin, "UiRecompose", buf, sizeof buf, "auto")) {
            const std::string u = lower(buf);
            c.ui_recompose = (u == "true" || u == "1" || u == "on") ? 1u
                           : (u == "false" || u == "0" || u == "off") ? 0u
                                                                      : 3u;
        }
        buf[0] = '\0';
        if (api->GetString(plugin, "DlssgPath", buf, sizeof buf, "")) {
            const std::string dp = buf;
            if (lower(dp) != "auto") c.dlssg_path = dp;
        }
        buf[0] = '\0';
        if (api->GetString(plugin, "Language", buf, sizeof buf, "auto")) {
            const std::string lang_val = trim(buf);
            c.language = lang_val.empty() ? "auto" : lang_val;
        }
    }
    std::lock_guard<std::mutex> l(g_cfg_m);
    g_cfg = std::move(c);
}

void write_settings_to_host(const Settings& c, bool save_disk) {
    if (!g_api || !g_plugin) return;
    if (OPTI_API_HAS(g_api, SetBool)) {
        g_api->SetBool(g_plugin, "Enabled", c.enabled);
        g_api->SetBool(g_plugin, "SharpWarp", c.sharp_warp);
        g_api->SetBool(g_plugin, "EstimateCamera", c.estimate_camera);
        g_api->SetBool(g_plugin, "CubicWarp", c.cubic_warp);
        g_api->SetBool(g_plugin, "ReflectionGuard", c.reflection_guard);
        g_api->SetBool(g_plugin, "HdrPQ", c.hdr_pq);
        g_api->SetBool(g_plugin, "WaitForBuild", c.wait_for_build);
    }
    if (OPTI_API_HAS(g_api, SetInt)) {
        g_api->SetInt(g_plugin, "MaxGenerated", std::clamp(c.max_generated, 1, 2));
        g_api->SetInt(g_plugin, "HdrPaperWhite", std::clamp(int(c.hdr_paper_white), 40, 2000));
    }
    if (OPTI_API_HAS(g_api, SetString)) {
        g_api->SetString(g_plugin, "Preset", c.preset == OFG_PRESET_A ? "A" : "C");
        g_api->SetString(g_plugin, "UiRecompose", c.ui_recompose == 1 ? "true" : c.ui_recompose == 0 ? "false" : "auto");
        if (!c.dlssg_path.empty()) g_api->SetString(g_plugin, "DlssgPath", c.dlssg_path.c_str());
        const std::string lang_out = c.language.empty() ? "English" : c.language;
        g_api->SetString(g_plugin, "Language", lang_out.c_str());
    }
    if (save_disk && OPTI_API_HAS(g_api, SaveSettings)) {
        g_api->SaveSettings(g_plugin);
        reapply_pending_font_now();
    }
}

const char* tr_id(const char* text, const char* id_suffix) {
    thread_local char buf[512];
    std::snprintf(buf, sizeof(buf), "%s%s", text ? text : "", id_suffix ? id_suffix : "");
    return buf;
}

std::string fmt_str(const char* pattern, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, pattern);
    vsnprintf(buf, sizeof buf, pattern, ap);
    va_end(ap);
    return buf;
}

struct TabUiState {
    bool opti_font_ready_at_launch = false;
    bool font_checked = false;
    bool font_configured_pending_restart = false;
    std::string font_error;
    ULONGLONG saved_notice_until = 0;
    std::vector<std::pair<std::string, std::string>> cached_langs;
    ULONGLONG langs_checked_ms = 0;

    void refresh_langs() {
        const ULONGLONG now = GetTickCount64();
        if (!cached_langs.empty() && langs_checked_ms != 0 && now >= langs_checked_ms && (now - langs_checked_ms) < 1500) {
            return;
        }
        langs_checked_ms = now;
        cached_langs = ofg::lang::list(lang_folder());
    }

    void sync_language(const std::string& lang_setting) {
        if (!font_checked) {
            opti_font_ready_at_launch = optiscaler_has_custom_ttf();
            font_checked = true;
        }
        (void)ofg::lang::sync(lang_folder(), lang_setting);
        if (ofg::lang::needs_non_latin_font() && !opti_font_ready_at_launch) {
            ofg::lang::suspended() = true;
        } else {
            ofg::lang::suspended() = false;
        }
    }
};

void draw_tab(void*) {
    if (!g_api || !g_plugin) return;
    try {
        using ofg::lang::tr;
        poll_pending_font();

        static TabUiState ui;
        const StatusSnapshot st = get_status();
        Settings c = current_settings();
        ui.sync_language(c.language);

        bool changed = false;
        bool rebuild_needed = false;
        bool save_now = false;

        // ---- Status section ----
        g_api->Section(tr("Status"));
        g_api->TextDisabled(fmt_str("OpenFG %s (%s)  |  OptiProvider_Dlssg (D3D12)", OFG_RUNTIME_VERSION, OPENFG_BUILD_STAMP).c_str());

        if (g_missing_provider_api.load(std::memory_order_acquire)) {
            g_api->TextColored(1.0f, 0.45f, 0.40f, 1.0f,
                               tr("OptiScaler Plugin API v3 (RegisterProvider) is unavailable. Please update to OptiScaler v0.10 nightly."));
        } else if (g_disabled_at_launch.load(std::memory_order_acquire)) {
            g_api->TextColored(0.95f, 0.78f, 0.25f, 1.0f,
                               tr("OpenFG provider registration was disabled at startup ([Plugin.openfg-amd] Enabled = false). Enable it below and restart the game."));
        } else if (!g_provider_registered.load(std::memory_order_acquire)) {
            g_api->TextColored(1.0f, 0.45f, 0.40f, 1.0f,
                               tr("OpenFG could not register as an OptiScaler DLSS-G provider. Check openfg-amd.log."));
        } else if (st.phase == 0) {
            g_api->TextDisabled(tr("Idle: waiting for the game to create a DLSS Frame Generation feature."));
            if (!st.message.empty()) g_api->TextDisabled(fmt_str(tr("Note: %s"), st.message.c_str()).c_str());
        } else if (st.phase == 1) {
            g_api->TextColored(0.95f, 0.78f, 0.25f, 1.0f,
                               fmt_str(tr("Building pipelines (%ux%u, Preset %s)..."),
                                       st.width, st.height, st.preset == OFG_PRESET_A ? "A" : "C")
                                   .c_str());
        } else if (st.phase == 2) {
            g_api->TextColored(0.45f, 0.85f, 0.45f, 1.0f,
                               fmt_str(tr("Active: %uX  |  %ux%u%s  |  Preset %s"),
                                       st.last_count + 1, st.width, st.height,
                                       st.hdr10 ? " (HDR10)" : "",
                                       st.preset == OFG_PRESET_A ? "A" : "C (FG Lite)")
                                   .c_str());
            if (!st.gpu_name.empty()) g_api->Text(fmt_str(tr("GPU: %s"), st.gpu_name.c_str()).c_str());
            if (st.gpu_ms_real > 0.f) {
                g_api->Text(fmt_str(tr("GPU time: real %.2f ms / generated %.2f ms  |  Evals: %llu"),
                                    double(st.gpu_ms_real), double(st.gpu_ms_gen), (unsigned long long)st.evals)
                                .c_str());
            }
        } else if (st.phase == 3) {
            g_api->TextColored(1.0f, 0.45f, 0.40f, 1.0f, fmt_str(tr("Failed: %s"), st.message.c_str()).c_str());
        }

        if (!st.weights_info.empty()) {
            g_api->TextDisabled(fmt_str(tr("Weights: %s"), st.weights_info.c_str()).c_str());
        }

        // ---- Frame Generation Settings section ----
        g_api->Section(tr("Frame Generation Settings"));
        if (g_api->Checkbox(tr_id(tr("Enable OpenFG (Frame Generation)"), "##ofg_en"), &c.enabled)) {
            changed = true;
        }
        g_api->ItemTooltip(tr("Registers OpenFG as an OptiScaler Frame Generation provider (restart required when toggling). Select FGNvngxReplacement=OpenFG in [FrameGen]."));

        int32_t preset_idx = (c.preset == OFG_PRESET_A) ? 1 : 0;
        const char* preset_items[] = {
            tr("C (FG Lite, fastest)"),
            tr("A (Quality, ~4x GPU cost)"),
        };
        if (g_api->Combo(tr_id(tr("Preset"), "##ofg_preset"), &preset_idx, preset_items, 2, nullptr)) {
            c.preset = preset_idx == 1 ? OFG_PRESET_A : OFG_PRESET_C;
            changed = true;
            rebuild_needed = true;
        }
        g_api->ItemTooltip(tr("Selects the frame generation network preset. Preset C (FG Lite) is recommended for most games; Preset A uses ~4x GPU time for higher quality."));

        int32_t max_idx = (c.max_generated == 1) ? 0 : 1;
        const char* max_items[] = {
            tr("Up to 2X (1 generated)"),
            tr("Up to 3X (2 generated)"),
        };
        if (g_api->Combo(tr_id(tr("Max Frame Generation"), "##ofg_max"), &max_idx, max_items, 2, nullptr)) {
            c.max_generated = (max_idx == 0) ? 1 : 2;
            changed = true;
        }
        g_api->ItemTooltip(tr("Caps reported DLSS-G multi-frame generation up to 3X (2 generated frames). Re-toggle Frame Generation in-game after changing."));

        if (g_api->Checkbox(tr_id(tr("Sharp Warp (experimental)"), "##ofg_sharp"), &c.sharp_warp)) {
            changed = true;
            rebuild_needed = true;
        }
        g_api->ItemTooltip(tr("Sharper at high base frame rates; may trail in fast motion at low base FPS."));

        if (OPTI_API_HAS(g_api, Disabled)) g_api->Disabled(!c.sharp_warp);
        if (g_api->Checkbox(tr_id(tr("Reflection Guard"), "##ofg_guard"), &c.reflection_guard)) {
            changed = true;
            rebuild_needed = true;
        }
        if (OPTI_API_HAS(g_api, Disabled)) g_api->Disabled(false);
        g_api->ItemTooltip(tr("Prevents double images on reflections without motion vectors (only active with Sharp Warp)."));

        int32_t ui_idx = c.ui_recompose == 0 ? 1 : c.ui_recompose == 1 ? 2 : 0;
        const char* ui_items[] = {
            tr("Auto"),
            tr("Off"),
            tr("On"),
        };
        if (g_api->Combo(tr_id(tr("UI Recompose"), "##ofg_uirc"), &ui_idx, ui_items, 3, nullptr)) {
            c.ui_recompose = ui_idx == 1 ? 0u : ui_idx == 2 ? 1u : 3u;
            changed = true;
            rebuild_needed = true;
        }
        g_api->ItemTooltip(tr("Controls HUDLess/UI recomposition to keep HUD elements crisp on generated frames."));

        if (g_api->Checkbox(tr_id(tr("Estimate Camera Matrices"), "##ofg_est"), &c.estimate_camera)) {
            changed = true;
            rebuild_needed = true;
        }
        g_api->ItemTooltip(tr("Estimates camera projection when the game does not supply clip matrices."));

        if (g_api->Checkbox(tr_id(tr("Cubic Warp"), "##ofg_cubic"), &c.cubic_warp)) {
            changed = true;
            rebuild_needed = true;
        }
        g_api->ItemTooltip(tr("Uses bicubic resampling during frame warping for slightly sharper detail."));

        if (g_api->Checkbox(tr_id(tr("HDR PQ Working Space"), "##ofg_hdrpq"), &c.hdr_pq)) {
            changed = true;
            rebuild_needed = true;
        }
        g_api->ItemTooltip(tr("Uses PQ perceptual working space on HDR10 (RGB10A2) swapchains."));

        int32_t pw_nits = std::clamp(int32_t(c.hdr_paper_white), 40, 2000);
        if (g_api->SliderInt(tr_id(tr("HDR Paper White (nits)"), "##ofg_pw"), &pw_nits, 40, 2000, "%d")) {
            c.hdr_paper_white = float(pw_nits);
            changed = true;
        }
        g_api->ItemTooltip(tr("Reference SDR white level in nits for HDR tone-space conversion (default: 200 nits)."));
        if (OPTI_API_HAS(g_api, ItemDeactivatedAfterEdit) && g_api->ItemDeactivatedAfterEdit()) {
            rebuild_needed = true;
        }

        if (g_api->Checkbox(tr_id(tr("Wait for Pipeline Build"), "##ofg_wait"), &c.wait_for_build)) {
            changed = true;
        }
        g_api->ItemTooltip(tr("Builds pipelines synchronously on the first frame instead of asynchronously in the background (avoids initial passthrough frames; may pause briefly on cold cache)."));

        g_api->Spacing();
        if (g_api->Button(tr_id(tr("Save Settings"), "##ofg_save"))) {
            save_now = true;
            ui.saved_notice_until = GetTickCount64() + 3000;
        }
        if (ui.saved_notice_until != 0 && GetTickCount64() < ui.saved_notice_until) {
            if (OPTI_API_HAS(g_api, SameLine)) g_api->SameLine();
            g_api->TextColored(0.45f, 0.85f, 0.45f, 1.0f, tr("Settings saved"));
        }

        // ---- Language section ----
        g_api->Section(tr("Language"));
        ui.refresh_langs();

        std::vector<std::string> lang_values;
        std::vector<const char*> lang_items;
        lang_values.reserve(ui.cached_langs.size() + 1);
        lang_items.reserve(ui.cached_langs.size() + 1);

        lang_values.push_back("auto");
        lang_items.push_back(tr("Auto (Windows language)"));

        int32_t lang_sel = 0;
        const std::string lang_cur = lower(trim(c.language));
        for (const auto& [stem, shown] : ui.cached_langs) {
            // While OptiScaler lacks a CJK font, display ASCII stem for non-Latin language names so the dropdown has no tofu boxes.
            const bool non_latin = ofg::lang::has_non_latin(shown);
            lang_values.push_back(stem.empty() ? "English" : stem);
            lang_items.push_back((!ui.opti_font_ready_at_launch && non_latin && !stem.empty())
                                     ? stem.c_str()
                                     : shown.c_str());
            const int32_t idx = int32_t(lang_items.size()) - 1;
            if (stem.empty() && (lang_cur.empty() || lang_cur == "en" || lang_cur == "english")) {
                lang_sel = idx;
            } else if (!stem.empty() && lower(stem) == lang_cur) {
                lang_sel = idx;
            }
        }
        if (lang_cur == "auto") lang_sel = 0;

        if (!lang_items.empty() &&
            g_api->Combo(tr_id(tr("Language"), "##ofg_lang"), &lang_sel, lang_items.data(), int32_t(lang_items.size()), nullptr)) {
            if (lang_sel >= 0 && size_t(lang_sel) < lang_values.size()) {
                c.language = lang_values[size_t(lang_sel)];
                changed = true;
                save_now = true;
                log_msg(OptiLog_Info, "Language -> %s", c.language.c_str());
            }
        }
        g_api->ItemTooltip(tr("openfg-amd\\lang\\<name>.txt; the file reloads when it changes."));

        if (ofg::lang::needs_non_latin_font() && !ui.opti_font_ready_at_launch) {
            if (ui.font_configured_pending_restart) {
                g_api->TextColored(0.45f, 0.85f, 0.45f, 1.0f,
                                   tr("Updated OptiScaler.ini ([Menu] TTFFontPath). Restart the game to display non-Latin text."));
            } else {
                g_api->TextColored(0.95f, 0.78f, 0.25f, 1.0f,
                                   tr("OptiScaler's built-in font has Latin glyphs only. Configure [Menu] TTFFontPath in OptiScaler.ini and restart to display this language."));
                if (g_api->Button(tr_id(tr("Configure CJK Font in OptiScaler.ini"), "##ofg_cfg_font"))) {
                    const std::string font_path = pick_cjk_font_path();
                    if (font_path.empty()) {
                        ui.font_error = tr("No CJK font file found in openfg-amd\\lang\\fonts or C:\\Windows\\Fonts.");
                    } else {
                        // Persist plugin settings first so SaveSettings does not immediately overwrite [Menu] TTFFontPath.
                        {
                            std::lock_guard<std::mutex> l(g_cfg_m);
                            g_cfg = c;
                        }
                        write_settings_to_host(c, /*save_disk=*/true);
                        changed = false;
                        save_now = false;

                        const std::string opti_path = optiscaler_ini_path();
                        IniStamp stamp{};
                        if (repair_cjk_font_ini(opti_path, font_path, /*allow_create=*/true,
                                                /*force_font_path=*/true, &stamp) == FontRepairResult::Repaired) {
                            arm_pending_font(opti_path, font_path, stamp);
                            ui.font_configured_pending_restart = true;
                            ui.font_error.clear();
                            log_msg(OptiLog_Info, "configured OptiScaler.ini [Menu] UseHQFont=true, TTFFontPath=%s", font_path.c_str());
                        } else {
                            ui.font_error = tr("Could not write OptiScaler.ini. Check file permissions.");
                            log_msg(OptiLog_Warn, "failed to write OptiScaler.ini for CJK font");
                        }
                    }
                }
                if (!ui.font_error.empty()) {
                    g_api->TextColored(1.0f, 0.45f, 0.40f, 1.0f, ui.font_error.c_str());
                }
            }
        }

        if (changed) {
            {
                std::lock_guard<std::mutex> l(g_cfg_m);
                g_cfg = c;
            }
            write_settings_to_host(c, save_now);
            if (rebuild_needed) g_opts_gen.fetch_add(1, std::memory_order_acq_rel);
        } else if (save_now) {
            write_settings_to_host(current_settings(), true);
        }
    } catch (...) {
    }
}

bool has_required_tab_api(const OptiPluginApi* api) {
    return api &&
           OPTI_API_HAS(api, RegisterTab) &&
           OPTI_API_HAS(api, Section) &&
           OPTI_API_HAS(api, Spacing) &&
           OPTI_API_HAS(api, ItemTooltip) &&
           OPTI_API_HAS(api, Text) &&
           OPTI_API_HAS(api, TextDisabled) &&
           OPTI_API_HAS(api, TextColored) &&
           OPTI_API_HAS(api, Button) &&
           OPTI_API_HAS(api, Checkbox) &&
           OPTI_API_HAS(api, SliderInt) &&
           OPTI_API_HAS(api, Combo);
}

}  // namespace

Settings current_settings() {
    std::lock_guard<std::mutex> l(g_cfg_m);
    return g_cfg;
}

unsigned settings_generation() { return g_opts_gen.load(std::memory_order_acquire); }

void update_status(const StatusSnapshot& st) {
    std::lock_guard<std::mutex> l(g_status_m);
    g_status = st;
}

StatusSnapshot get_status() {
    std::lock_guard<std::mutex> l(g_status_m);
    return g_status;
}

std::wstring host_dir_w() {
    std::lock_guard<std::mutex> l(g_log_m);
    return g_host_dir;
}

std::wstring self_dir_w() {
    std::lock_guard<std::mutex> l(g_log_m);
    return g_self_dir;
}

void log_init(void* host_module, void* self_module) {
    std::lock_guard<std::mutex> l(g_log_m);
    if (g_self_dir.empty() && self_module) g_self_dir = dir_of_module(static_cast<HMODULE>(self_module));
    if (g_host_dir.empty() && host_module) g_host_dir = dir_of_module(static_cast<HMODULE>(host_module));
    if (g_host_dir.empty()) g_host_dir = dir_of_module(nullptr);
    if (!g_log_fp) {
        const fs::path base = !g_host_dir.empty() ? fs::path(g_host_dir) : fs::path(g_self_dir);
        const fs::path log_path = base / L"openfg-amd.log";
        g_log_fp = ::_wfopen(log_path.c_str(), L"w");
        if (g_log_fp) {
            // the MSVC CRT takes size 0 as an invalid parameter (fast fail); log_msg flushes every line anyway
            setvbuf(g_log_fp, nullptr, _IOLBF, 4096);
        }
    }
}

void log_msg(OptiLogLevel lvl, const char* fmt, ...) {
    char buf[1536];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);

    SYSTEMTIME st{};
    GetLocalTime(&st);
    const char* tag = lvl == OptiLog_Error ? "ERROR" : lvl == OptiLog_Warn ? "WARN" : lvl == OptiLog_Debug ? "DEBUG" : "INFO";
    {
        std::lock_guard<std::mutex> l(g_log_m);
        if (g_log_fp) {
            fprintf(g_log_fp, "[%02u:%02u:%02u.%03u][%s] %s\n",
                    st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, tag, buf);
            fflush(g_log_fp);
        }
    }
    if (g_api && g_plugin && OPTI_API_HAS(g_api, Log)) {
        g_api->Log(g_plugin, lvl, buf);
    }
}

void log_flush() {
    std::unique_lock<std::mutex> l(g_log_m, std::try_to_lock);
    if (l.owns_lock() && g_log_fp) {
        fflush(g_log_fp);
    }
}

void flush_pending_font() {
    try {
        PendingFontGuard* g = g_pending_font.load(std::memory_order_acquire);
        if (!g || !g->active.load(std::memory_order_acquire)) return;
        std::unique_lock<std::mutex> lock(g->mutex, std::try_to_lock);
        if (!lock.owns_lock() || !g->active.load(std::memory_order_relaxed)) return;

        IniStamp new_stamp{};
        if (repair_cjk_font_ini(g->ini_path, g->font_path, /*allow_create=*/false,
                                /*force_font_path=*/false, &new_stamp) == FontRepairResult::Repaired) {
            g->last_known_stamp = new_stamp;
        }
        g->active.store(false, std::memory_order_release);
    } catch (...) {
    }
}

bool opti_plugin_init(const OptiPluginApi* api, OptiPlugin* plugin, OptiGetProcFn provider_get_proc) {
    try {
        if (!plugin || !has_required_tab_api(api)) return false;
        if (g_active.exchange(true, std::memory_order_acq_rel)) return true;
        g_api = api;
        g_plugin = plugin;

        load_settings_from_host(api, plugin);
        const Settings cfg = current_settings();

        const bool tab_ok = api->RegisterTab(plugin, "OpenFG", "OpenFG DLSS Frame Generation for AMD GPUs", &draw_tab, nullptr);
        if (!tab_ok) {
            g_active.store(false, std::memory_order_release);
            log_msg(OptiLog_Error, "OptiScaler RegisterTab failed");
            return false;
        }

        if (!cfg.enabled) {
            g_disabled_at_launch.store(true, std::memory_order_release);
            log_msg(OptiLog_Info, "OptiPluginInit: [Plugin.openfg-amd] Enabled=false; skipping OptiProvider_Dlssg registration");
            return true;
        }

        if (!OPTI_API_HAS(api, RegisterProvider) || !provider_get_proc) {
            g_missing_provider_api.store(true, std::memory_order_release);
            log_msg(OptiLog_Warn, "OptiPluginInit: OptiScaler Plugin API v%u lacks RegisterProvider (v3 required)", unsigned(api->version));
            return true;
        }

        const bool reg_ok = api->RegisterProvider(plugin, "OpenFG", OptiProvider_Dlssg, provider_get_proc, nullptr);
        g_provider_registered.store(reg_ok, std::memory_order_release);
        log_msg(reg_ok ? OptiLog_Info : OptiLog_Error,
                "OptiPluginInit: API v%u, tab=ok, RegisterProvider(\"OpenFG\", OptiProvider_Dlssg)=%s (Preset=%s, MaxGenerated=%d, WaitForBuild=%s, Language=%s)",
                unsigned(api->version), reg_ok ? "true" : "false",
                cfg.preset == OFG_PRESET_A ? "A" : "C", cfg.max_generated, cfg.wait_for_build ? "true" : "false",
                cfg.language.c_str());
        return reg_ok;
    } catch (...) {
        return false;
    }
}

}  // namespace ofg::asi
