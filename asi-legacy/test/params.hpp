// SPDX-License-Identifier: GPL-3.0-or-later
// A plain NGX parameter block for the tests (the fake OptiScaler hands it out as NGX would).
#pragma once
#include <onr_asi/ngx.h>

#include <map>
#include <string>

struct TestParams final : onr_asi::ngx::Parameter {
    enum Kind { U64, F32, F64, U32, I32, PTR };
    struct V {
        Kind k;
        union {
            unsigned long long u64;
            float f32;
            double f64;
            unsigned u32;
            int i32;
            void* p;
        };
    };
    std::map<std::string, V> m;

    void put(const char* n, V v) { m[n] = v; }
    void Set(const char* n, unsigned long long v) override { V x{U64}; x.u64 = v; put(n, x); }
    void Set(const char* n, float v) override { V x{F32}; x.f32 = v; put(n, x); }
    void Set(const char* n, double v) override { V x{F64}; x.f64 = v; put(n, x); }
    void Set(const char* n, unsigned int v) override { V x{U32}; x.u32 = v; put(n, x); }
    void Set(const char* n, int v) override { V x{I32}; x.i32 = v; put(n, x); }
    void Set(const char* n, ID3D11Resource* v) override { V x{PTR}; x.p = v; put(n, x); }
    void Set(const char* n, ID3D12Resource* v) override { V x{PTR}; x.p = v; put(n, x); }
    void Set(const char* n, void* v) override { V x{PTR}; x.p = v; put(n, x); }

    template <class T>
    onr_asi::ngx::Result num(const char* n, T* out) const {
        auto it = m.find(n);
        if (it == m.end() || !out) return onr_asi::ngx::kFail;
        const V& v = it->second;
        switch (v.k) {
            case U64: *out = T(v.u64); break;
            case F32: *out = T(v.f32); break;
            case F64: *out = T(v.f64); break;
            case U32: *out = T(v.u32); break;
            case I32: *out = T(v.i32); break;
            default: return onr_asi::ngx::kFail;
        }
        return onr_asi::ngx::kSuccess;
    }
    onr_asi::ngx::Result ptr(const char* n, void** out) const {
        auto it = m.find(n);
        if (it == m.end() || !out || it->second.k != PTR) return onr_asi::ngx::kFail;
        *out = it->second.p;
        return onr_asi::ngx::kSuccess;
    }
    onr_asi::ngx::Result Get(const char* n, unsigned long long* v) const override { return num(n, v); }
    onr_asi::ngx::Result Get(const char* n, float* v) const override { return num(n, v); }
    onr_asi::ngx::Result Get(const char* n, double* v) const override { return num(n, v); }
    onr_asi::ngx::Result Get(const char* n, unsigned int* v) const override { return num(n, v); }
    onr_asi::ngx::Result Get(const char* n, int* v) const override { return num(n, v); }
    onr_asi::ngx::Result Get(const char* n, ID3D11Resource** v) const override { return ptr(n, reinterpret_cast<void**>(v)); }
    onr_asi::ngx::Result Get(const char* n, ID3D12Resource** v) const override { return ptr(n, reinterpret_cast<void**>(v)); }
    onr_asi::ngx::Result Get(const char* n, void** v) const override { return ptr(n, v); }
    void Reset() override { m.clear(); }
};
