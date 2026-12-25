#!/usr/bin/env bash
# Builds standalone self-contained openfg-amd.asi (OptiScaler v3 plugin with statically compiled
# OpenFG core engine and embedded SPIR-V shaders) via MinGW-w64.
# Usage: bash asi/build/build_asi.sh [build_dir]
set -euo pipefail
cd -- "$(dirname -- "$0")/../.."

out=$(realpath -m -- "${1:-build/asi}")
stage="$out/stage"
mkdir -p -- "$out" "$stage/OptiScaler/plugins" "$stage/openfg-amd"

jobs=${OPENFG_BUILD_JOBS:-$(nproc 2>/dev/null || echo 4)}
cxx=${OPENFG_MINGW:-x86_64-w64-mingw32-g++}
cc=${OPENFG_MINGW_CC:-x86_64-w64-mingw32-gcc}
objdump=${OPENFG_OBJDUMP:-x86_64-w64-mingw32-objdump}
objcopy=${OPENFG_OBJCOPY:-x86_64-w64-mingw32-objcopy}
strip=${OPENFG_STRIP:-x86_64-w64-mingw32-strip}
windres=${OPENFG_WINDRES:-x86_64-w64-mingw32-windres}
glslang=${OPENFG_GLSLANG:-$(command -v glslangValidator || command -v glslang)}

command -v "$cxx" >/dev/null || { echo "missing mingw cross compiler ($cxx)" >&2; exit 1; }
[[ -n "$glslang" ]] || { echo "missing glslangValidator / glslang" >&2; exit 1; }

stamp=${OPENFG_STAMP:-$(git rev-parse --short HEAD 2>/dev/null || echo dev)}

echo "[1/4] Compiling & embedding all OpenFG SPIR-V shaders (base + net + net-gfx11)..."
python3 asi/build/build_shaders.py --glslang "$glslang" --root "$PWD" --out "$out" --jobs "$jobs"

vk_inc="asi/third_party/vulkan/include"
common_cxx=(
    -std=c++20 -O2 -fno-strict-aliasing -DNDEBUG
    -DOPENFG_STATIC -DOPENFG_LAZY_VK
    -DOPENFG_BUILD_STAMP="\"$stamp\""
    -I"$vk_inc" -Iruntime/include -Iruntime/src -Iruntime/shaders -Iasi/src -I"$out"
)

echo "[2/4] Compiling OpenFG core runtime & OptiScaler v3 plugin sources (jobs=$jobs)..."
pids=()
"$cxx" "${common_cxx[@]}" -c runtime/src/runtime.cpp -o "$out/rt_runtime.o" & pids+=($!)
"$cxx" "${common_cxx[@]}" -c runtime/src/d3d12.cpp -o "$out/rt_d3d12.o" & pids+=($!)
"$cxx" "${common_cxx[@]}" -c runtime/src/vkc.cpp -o "$out/rt_vkc.o" & pids+=($!)
"$cxx" "${common_cxx[@]}" -c runtime/src/vkhost.cpp -o "$out/rt_vkhost.o" & pids+=($!)
"$cxx" "${common_cxx[@]}" -c runtime/src/weights.cpp -o "$out/rt_weights.o" & pids+=($!)
"$cxx" "${common_cxx[@]}" -c asi/src/openfg_asi.cpp -o "$out/openfg_asi.o" & pids+=($!)
"$cxx" "${common_cxx[@]}" -c asi/src/ofg_opti_plugin.cpp -o "$out/ofg_opti_plugin.o" & pids+=($!)
"$cxx" "${common_cxx[@]}" -c "$out/ofg_embedded_shaders.cpp" -o "$out/ofg_embedded_shaders.o" & pids+=($!)
"$cc" -c "$out/ofg_shaders_blob.S" -o "$out/ofg_shaders_blob.o" & pids+=($!)
"$windres" -O coff asi/src/version.rc -o "$out/version_rc.o" & pids+=($!)
for pid in "${pids[@]}"; do wait "$pid"; done

objs=(
    "$out/openfg_asi.o"
    "$out/ofg_opti_plugin.o"
    "$out/rt_runtime.o"
    "$out/rt_d3d12.o"
    "$out/rt_vkc.o"
    "$out/rt_vkhost.o"
    "$out/rt_weights.o"
    "$out/ofg_embedded_shaders.o"
    "$out/ofg_shaders_blob.o"
)

ldflags=(-ld3d12 -ldxgi -lole32 -lshell32 -luuid -lversion -static -static-libgcc -static-libstdc++)

cat > "$out/openfg.def" << 'EOF'
LIBRARY "openfg-amd.asi"
EXPORTS
    InitializeASI
    OptiPluginInit
EOF

echo "[3/4] Generating Vulkan lazy loader & linking openfg-amd.asi..."
count=$(bash asi/build/vulkan_lazy.sh "$out" "$cxx" -shared "${objs[@]}" "${ldflags[@]}" | grep -o '[0-9]*$')

"$cxx" -shared -o "$stage/OptiScaler/plugins/openfg-amd.asi" "$out/openfg.def" \
    "${objs[@]}" "$out/version_rc.o" "$out/vulkan_lazy_s.o" "$out/vulkan_lazy_c.o" "${ldflags[@]}"

rm -f "$out/openfg-amd.debug"
"$objcopy" --only-keep-debug "$stage/OptiScaler/plugins/openfg-amd.asi" "$out/openfg-amd.debug"
"$strip" --strip-unneeded "$stage/OptiScaler/plugins/openfg-amd.asi"
"$objcopy" --add-gnu-debuglink="$out/openfg-amd.debug" "$stage/OptiScaler/plugins/openfg-amd.asi"

echo "[4/4] Staging language packs, notices & verifying binary exports/imports..."
mkdir -p -- "$stage/openfg-amd/lang/fonts"
python3 asi/build/make_lang.py "$stage/openfg-amd/lang/English.txt" asi/src/ofg_opti_plugin.cpp
cp -- asi/lang/zh-CN.txt asi/lang/ja.txt asi/lang/ko.txt asi/lang/pt-BR.txt "$stage/openfg-amd/lang/"
cp -- asi/lang/fonts/README.txt asi/lang/fonts/Noto-CJK-LICENSE.txt "$stage/openfg-amd/lang/fonts/"
shopt -s nullglob
for ttf in asi/lang/fonts/*.ttf; do
    cp -- "$ttf" "$stage/openfg-amd/lang/fonts/"
done
shopt -u nullglob
cp -- LICENSE "$stage/openfg-amd/OpenFG_LICENSE.txt"
cp -- NOTICE "$stage/openfg-amd/OpenFG_NOTICE.txt"
cp -- MIT-PERMISSION.md "$stage/openfg-amd/OpenFG_MIT-PERMISSION.md"
cp -- THIRD_PARTY.md "$stage/openfg-amd/OpenFG_THIRD_PARTY.md"
for legal in OpenFG_LICENSE.txt OpenFG_NOTICE.txt OpenFG_MIT-PERMISSION.md OpenFG_THIRD_PARTY.md; do
    if [[ ! -s "$stage/openfg-amd/$legal" ]]; then
        echo "FATAL: missing staged legal file: $stage/openfg-amd/$legal" >&2
        exit 1
    fi
done

asi_bin="$stage/OptiScaler/plugins/openfg-amd.asi"
echo "Built $asi_bin ($(stat -c %s "$asi_bin") bytes, $count Vulkan entry points resolved lazily)"
export_count=$("$objdump" -p "$asi_bin" | grep -Ec '[[:space:]](InitializeASI|OptiPluginInit)$')
imports=$("$objdump" -p "$asi_bin" | grep 'DLL Name' | awk '{print $3}' | tr '\n' ' ')
echo "Exports: $export_count  Imports: $imports"
if [[ "$export_count" -ne 2 ]]; then
    echo "FATAL: expected exactly InitializeASI and OptiPluginInit exports (found $export_count)" >&2
    exit 1
fi
if echo "$imports" | grep -qiE 'vulkan-1|OpenFgRuntime|libgcc|libstdc\+\+|libwinpthread'; then
    echo "FATAL: forbidden dynamic import detected: $imports" >&2
    exit 1
fi
echo "OK: self-contained single-file openfg-amd.asi verified."
