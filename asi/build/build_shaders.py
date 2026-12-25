#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Compiles all OpenFG base compute shaders and all DL1Net/DL2Net convf variants (net + net-gfx11)
into a self-contained embedded binary blob (.bin + .S + .cpp) so openfg-amd.asi needs zero external
shader files, Python, or glslang at runtime.
"""
import argparse
import concurrent.futures
import glob
import os
import re
import subprocess
import sys
from pathlib import Path

SETS = {
    "net": [],
    "net-gfx11": ["-DOFG_GFX11=1"],
}
# base kernels built again with defines, as runtime/CMakeLists.txt
VARIANTS = [
    ("blend_lite_raw", "blend_lite", ["-DLOW_RAW"]),
    ("blend_lite_v", "blend_lite", ["-DVIEW_OUT"]),
    ("blend_lite_raw_v", "blend_lite", ["-DLOW_RAW", "-DVIEW_OUT"]),
    ("blend_lite_8", "blend_lite", ["-DLOW_RAW", "-DSTATE8"]),
    ("blend_lite_8_v", "blend_lite", ["-DLOW_RAW", "-DSTATE8", "-DVIEW_OUT"]),
    ("blend_lite_mix", "blend_lite", ["-DLOW_RAW", "-DSTATE8", "-DMIX8"]),
    ("blend_lite_mix_v", "blend_lite", ["-DLOW_RAW", "-DSTATE8", "-DMIX8", "-DVIEW_OUT"]),
    ("pack_a_v", "pack_a", ["-DVIEW_OUT"]),
    ("downsample_tex_v", "downsample_tex", ["-DVIEWS_IN"]),
    ("downsample4_tex_v", "downsample4_tex", ["-DVIEWS_IN"]),
    ("downsample_a_tex_v", "downsample_a_tex", ["-DVIEWS_IN"]),
    ("imp_lz_v", "imp_lz", ["-DVIEWS_IN"]),
]
CONVF_RE = re.compile(
    r"cf_r(\d+)_n(\d+)_s(\d+)_v(\d+)_u(\d+)_p(\d+)_t(\d+)_c(\d+)_l(\d+)_e(\d+)_k(\d+)_o(\d+)_q(\d+)"
)
CONVF_KEYS = ["R", "NB", "SG", "VEC", "UPIN", "POOL", "TR", "CHAIN", "LDS", "SEP", "KEEP32", "OR", "K1CB"]


def compile_one(task):
    key, cmd, out_path = task
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError(f"glslang failed for {key}:\n{r.stdout}\n{r.stderr}")
    data = Path(out_path).read_bytes()
    if len(data) < 4 or (len(data) % 4) != 0:
        raise RuntimeError(f"invalid SPIR-V output for {key}: {len(data)} bytes")
    return key, data


def fnv(data):   # runtime/src/fnv.hpp
    h = 1469598103934665603
    for b in data:
        h = (h ^ b) * 1099511628211 & 0xFFFFFFFFFFFFFFFF
    return h


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--glslang", required=True)
    ap.add_argument("--root", required=True, help="OpenFG repository root")
    ap.add_argument("--out", required=True, help="build output directory")
    ap.add_argument("--host-cxx", default="g++")
    ap.add_argument("--jobs", type=int, default=os.cpu_count() or 4)
    args = ap.parse_args()

    root = Path(args.root).resolve()
    out = Path(args.out).resolve()
    spv_dir = out / "embedded_spv"
    spv_dir.mkdir(parents=True, exist_ok=True)

    # 1. Build host enumerator directly against runtime/src/net.hpp
    lister = out / "list_net_variants"
    lister_src = root / "asi" / "build" / "list_net_variants.cpp"
    r = subprocess.run(
        [args.host_cxx, "-std=c++20", "-O2", f"-I{root / 'runtime' / 'src'}", str(lister_src), "-o", str(lister)],
        capture_output=True,
        text=True,
    )
    if r.returncode != 0:
        sys.exit(f"failed to build list_net_variants:\n{r.stdout}\n{r.stderr}")

    tasks = []
    fg_inc = str(root / "gpu_fg" / "shaders")
    rt_inc = str(root / "runtime" / "shaders")

    # 2. Base compute shaders
    base_srcs = sorted(glob.glob(str(root / "gpu_fg" / "shaders" / "*.comp"))) + sorted(
        glob.glob(str(root / "runtime" / "shaders" / "*.comp"))
    )
    for src in base_srcs:
        stem = Path(src).stem
        dst = spv_dir / f"{stem}.spv"
        cmd = [args.glslang, "-V", "--target-env", "vulkan1.3", f"-I{fg_inc}", f"-I{rt_inc}", "-o", str(dst), src]
        tasks.append((stem, cmd, dst))
        for name, of, defs in VARIANTS:
            if of == stem:
                var = spv_dir / f"{name}.spv"
                tasks.append((name, cmd[:4] + defs + cmd[4:-2] + [str(var), src], var))

    # 3. Convf variants for net (RDNA4) and net-gfx11 (RDNA3.5)
    net_src_dir = root / "gpu_fg" / "shaders" / "net"
    convf_src = str(net_src_dir / "convf.comp")
    for net_name, extra in SETS.items():
        r = subprocess.run([str(lister), net_name], capture_output=True, text=True)
        if r.returncode != 0:
            sys.exit(f"list_net_variants {net_name} failed:\n{r.stderr}")
        names = sorted(set(r.stdout.split()))
        sub_dir = spv_dir / net_name
        sub_dir.mkdir(parents=True, exist_ok=True)
        for n in names:
            m = CONVF_RE.match(n)
            if not m:
                sys.exit(f"unexpected convf variant name: {n}")
            ks = re.search(r"_x(\d+)", n)
            defs = [f"-D{k}={v}" for k, v in zip(CONVF_KEYS, m.groups())]
            defs += [f"-DKS={ks.group(1) if ks else 1}", f"-DACC16={int(n.endswith('_a'))}"]
            dst = sub_dir / f"{n}.spv"
            cmd = (
                [args.glslang, "-V", "--target-env", "vulkan1.3"]
                + defs
                + extra
                + [f"-I{net_src_dir / 'include'}", "-o", str(dst), convf_src]
            )
            tasks.append((f"{net_name}/{n}", cmd, dst))

    results = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=max(1, args.jobs)) as ex:
        futs = [ex.submit(compile_one, t) for t in tasks]
        for fut in concurrent.futures.as_completed(futs):
            results.append(fut.result())

    results.sort(key=lambda kv: kv[0])

    (out / "kernel_ids.inc").write_text("".join(f'{{"{k}", {fnv(d)}ull}},\n' for k, d in results if "/" not in k), encoding="utf-8")

    # 4. Pack into 4-byte aligned binary blob + GAS wrapper + C++ lookup table
    blob = bytearray()
    entries = []
    for key, data in results:
        while len(blob) % 4 != 0:
            blob.append(0)
        off = len(blob)
        blob.extend(data)
        entries.append((key, off, len(data)))

    blob_path = out / "ofg_shaders_blob.bin"
    blob_path.write_bytes(blob)

    asm_path = out / "ofg_shaders_blob.S"
    asm_path.write_text(
        "// Generated by asi/build/build_shaders.py\n"
        "    .section .rdata,\"dr\"\n"
        "    .align 16\n"
        "    .globl ofg_embedded_shaders_blob\n"
        "ofg_embedded_shaders_blob:\n"
        f'    .incbin "{blob_path.as_posix()}"\n',
        encoding="utf-8",
    )

    cpp_lines = [
        "// Generated by asi/build/build_shaders.py",
        '#include "embedded_shaders.hpp"',
        "#include <algorithm>",
        "#include <cstring>",
        "",
        'extern "C" const uint8_t ofg_embedded_shaders_blob[];',
        "",
        "namespace ofg {",
        "namespace {",
        "struct Entry { const char* key; uint32_t off; uint32_t size; };",
        "static const Entry kEntries[] = {",
    ]
    for key, off, sz in entries:
        cpp_lines.append(f'    {{"{key}", {off}u, {sz}u}},')
    cpp_lines += [
        "};",
        "}  // namespace",
        "",
        "bool has_embedded_shaders() { return true; }",
        "",
        "EmbeddedShader find_embedded_shader(const std::string& key) {",
        "    constexpr size_t N = sizeof(kEntries) / sizeof(kEntries[0]);",
        "    const Entry* beg = kEntries;",
        "    const Entry* end = kEntries + N;",
        "    auto it = std::lower_bound(beg, end, key.c_str(), [](const Entry& e, const char* k) {",
        "        return std::strcmp(e.key, k) < 0;",
        "    });",
        "    if (it != end && std::strcmp(it->key, key.c_str()) == 0) {",
        "        return {ofg_embedded_shaders_blob + it->off, it->size};",
        "    }",
        "    return {nullptr, 0};",
        "}",
        "}  // namespace ofg",
        "",
    ]
    (out / "ofg_embedded_shaders.cpp").write_text("\n".join(cpp_lines), encoding="utf-8")
    print(f"Embedded {len(entries)} SPIR-V shaders ({len(blob)} bytes) -> {blob_path}")


if __name__ == "__main__":
    main()
