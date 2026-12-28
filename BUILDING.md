# Building OpenFG

Windows. Run the commands from the root of the repository.

## What you need

| Tool | Version |
|---|---|
| Visual Studio with "Desktop development with C++" | 2026 (18) |
| CMake | 3.24 or newer |
| Vulkan SDK | 1.4.357 was used. It has `glslangValidator` and `dxc` |
| Python | 3, with NumPy (`python -m pip install numpy`) |
| Card | an RX 9000 was used to make the network kernels, for both card families. On an RX 7000 it was not tried |
| `nvngx_dlssg.dll` | from a game you own. It is not in this repository |

## Build

```
cmake -S runtime -B runtime/build -G "Visual Studio 18 2026" -A x64
cmake --build runtime/build --config Release
python tools/fg_rt.py init --dll <path to nvngx_dlssg.dll>
python tools/fg_rt.py stage <package folder>
```

1. CMake makes `runtime\build\stage\`: `OpenFgRuntime.dll`, the fixed kernels in `openfg\`, `OpenFG.asi` and `openfg-amd.asi`.
2. `init` starts the DLL once for each common screen size and builds the network kernels for it. This step uses the GPU:
   close every game first.
3. `stage` writes `<package folder>\openfg\` with the kernels for RX 9000 (`net`) and RX 7000 (`net-gfx11`).

**The DLL and the `openfg\` folder must come from the same build.** The DLL checks and refuses other kernels.

Set `VULKAN_SDK` if the Vulkan SDK is not in its default folder. Options: `-DOPENFG_ASI=OFF`, `-DOPENFG_ASI_LEGACY=OFF`.
On Linux the same CMake file builds only the Vulkan part (`libOpenFgRuntime.so`). It is experimental.

Check a finished package:

```
python tools/fg_rt.py check <package folder>/openfg
```

It fails when a kernel for a supported screen size is missing.

## Kernels

They are GLSL files in `gpu_fg\shaders`. AMD's driver compiles them on the player's PC. OpenFG has no offline records (the
machine code OpenRR and OpenSR carry).

## Tests

- `ofg_net_names`: the names of the kernels each size needs. No GPU.
- `ofg_asi_test`: the older plugin without a game (`asi-legacy\test\run_tests.ps1`).
- `ofg_rt_validate` (D3D12) and `ofg_rt_validate_vk` (Vulkan): feed saved frames to the DLL. The options are at the top of
  `runtime\validate\main.cpp`. The saved frames are not in the repository; you need your own.

Don't use `asi\build\build_asi.sh` (MinGW): it no longer compiles. It needs `embedded_shaders.hpp`, `nop_cs.inc` and a `NOTICE`
file that are not in the repository, and MinGW does not have `d3dkmthk.h`. CMake makes the same plugin.
