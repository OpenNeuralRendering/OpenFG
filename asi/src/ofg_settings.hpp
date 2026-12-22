// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "openfg_api.h"
#include "optiscaler_plugin.h"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

namespace ofg::asi {

struct Settings {
    bool enabled = true;
    uint32_t preset = OFG_PRESET_C;
    int max_generated = 2;          // strictly capped to [1, 2] (2X / 3X)
    bool sharp_warp = false;
    uint32_t ui_recompose = 3;      // 3 = auto, 1 = on, 0 = off
    bool estimate_camera = true;
    bool cubic_warp = false;
    bool reflection_guard = true;   // only active when sharp_warp is true
    bool hdr_pq = false;
    float hdr_paper_white = 200.f;
    std::string dlssg_path;         // UTF-8 optional path to nvngx_dlssg.dll or its directory
    bool wait_for_build = false;    // synchronous first-frame build (useful for deterministic testing)
    std::string language = "auto";  // UI language: "auto" (Windows UI), "" (English), or lang/<stem>.txt
};

struct StatusSnapshot {
    int phase = 0;   // 0=idle, 1=building, 2=ready, 3=failed
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t preset = OFG_PRESET_C;
    uint32_t last_count = 0;
    bool hdr10 = false;
    bool sharp_warp = false;
    bool reflection_guard = false;
    float gpu_ms_real = 0.f;
    float gpu_ms_gen = 0.f;
    uint64_t evals = 0;
    std::string gpu_name;
    std::string weights_info;
    std::string message;
};

// Shared plugin state accessors (implemented in ofg_opti_plugin.cpp)
Settings current_settings();
unsigned settings_generation();
void update_status(const StatusSnapshot& st);
StatusSnapshot get_status();

// Logging (writes to openfg-amd.log beside the host/plugin and forwards to OptiScaler api->Log when available)
void log_init(void* host_module, void* self_module);
void log_msg(OptiLogLevel lvl, const char* fmt, ...);
void log_flush();
std::wstring host_dir_w();
std::wstring self_dir_w();

// OptiScaler plugin registration (called from OptiPluginInit)
bool opti_plugin_init(const OptiPluginApi* api, OptiPlugin* plugin, OptiGetProcFn provider_get_proc);
void flush_pending_font();

}  // namespace ofg::asi
