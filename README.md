# OpenFG

English | [Português (Brasil)](README.pt-BR.md) | [简体中文](README.zh-CN.md)

> **This project has ended.** The last version is 0.1.5, released in December 2026. It still works and can still be
> downloaded, but nobody maintains it: there will be no fixes and no support for new drivers or games, and issues and
> pull requests may get no answer.
>
> The code is free software under GPL-3.0-or-later. Forks are welcome: keep the license and the credits, and use a name of your
> own. Start with [BUILDING.md](BUILDING.md).
> See also [known issues](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/KNOWN-ISSUES.md)
> and [future drivers](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/FUTURE-DRIVERS.md).

OpenFG runs NVIDIA's DLSS Frame Generation (DLSS-G) on AMD Radeon RX 9000 cards (RDNA4), with kernels written from
scratch. It is the frame generation runtime of the OpenNR project: when a game turns on DLSS Frame Generation,
OptiScaler hands the frames to OpenFG. RX 7000 cards and RDNA3 / RDNA 3.5 graphics are experimental.

**Status:** 0.1.5, the last version, December 2026. Linux through Proton is experimental.

Copyright (c) 2026 OpenNR. License: GPL-3.0-or-later (see [License](#license)).

Discord: <https://discord.gg/2Tvt9KNWTt> · Ko-fi: <https://ko-fi.com/T6T213OVFE>

## Requirements

- **Card**: an RX 9000 card (RDNA4). RX 7000 cards and RDNA3 / RDNA 3.5 graphics are experimental, with a kernel set of
  their own (`openfg\net-gfx11\`); they gave correct frames on four machines (two RX 7900 XTX, an RX 7800 XT and a
  Radeon 8060S). RX 6000 and older cards are not supported.
- **Driver**: a current AMD Adrenalin driver (made and tested with 26.11.2 and 26.12.1). For drivers newer
  than this version, see [FUTURE-DRIVERS.md](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/FUTURE-DRIVERS.md). On Linux, Mesa's RADV: see
  [OpenNR on Linux](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/docs/LINUX.md).
- **Game**: a game with DLSS Frame Generation (Streamline). D3D12; in the OpenNR OptiScaler also D3D11 (through its D3D12
  bridge) and Vulkan (experimental).
- **NVIDIA's file**: the game's own `nvngx_dlssg.dll`. OpenFG reads the network weights from it on the player's PC. The
  310.x files checked so far (310.1.0, 310.6.0, 310.7.128, 310.9.1, 310.9.16) have the same weights; 3.5.0 has another
  network and is not supported. This project does not ship any NVIDIA file.

## Install and use

### In the OpenNR OptiScaler

OpenFG is built into the [OpenNR OptiScaler fork](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler). Put
`OpenFgRuntime.dll` and the `openfg\` folder next to OptiScaler, then in `OptiScaler.ini`:

```
[FrameGen]
FGInput=dlssg
FGOutput=openfg
```

OpenFG then answers the game's DLSS Frame Generation: the game's own switch and multiplier turn it on, and the game's
Streamline paces 2X and 3X. The options are in the Insert menu and in `[FrameGen]`:

| Option | Default | What it does |
|---|---|---|
| `OpenFGPreset` | `C` | `C` = FG Lite (the lighter network); `A` = FG Lite plus a second network, about 4 times the cost per generated frame |
| `OpenFGMaxGenerated` | `2` (3X) | generated frames per real frame offered to the game, 1 to 5. 3 to 5 (4X to 6X) are for testing: OptiScaler presents and paces them itself |
| `OpenFGPacerWithReShade` | `true` | with ReShade loaded by OptiScaler, OptiScaler presents and paces 2X and 3X too, so the generated frames reach the screen |
| `OpenFGEvenSpacing` | `true` | 4X and up: the generated frames and the real one evenly spaced (a smoother frame time graph, the real frame shows a few ms later) |
| `OpenFGEarlyStart` | `true` | 4X and up: each generated frame is marked done on its own and the first one is presented as soon as it is ready. Outside a game (pacing test on an RX 9070 XT), the real frame was presented 0.6 to 1.2 ms sooner with preset C at 4X and 6X and 5.3 ms sooner with preset A at 6X, with the same pacing |
| `OpenFGUiRecompose` | on when the game gives a HUD-less image and a UI texture | generated frames are made from the HUD-less image, with the UI of the nearer real frame on top, so the HUD does not move with the camera |
| `OpenFGSharpWarp` | `false` | experimental: sharper generated frames with a high base frame rate; can leave trails in fast motion at 30-40 real fps |
| `OpenFGReflectionGuard` | `true` | with `OpenFGSharpWarp` only: reflections the game's motion vectors do not move show once instead of twice |
| `OpenFGVulkan` | `false` | experimental: OpenFG in Vulkan games, on the FSR FG swapchain |
| `OpenFGFinalImage` | `false` | experimental: OpenFG in games without an upscaler, using the motion of the final-image NR |

### As a plugin for the official OptiScaler

There are two plugins. `openfg-amd.asi`, written by TheAutomatic, is for OptiScaler 0.10 (the nightly builds with the
plugin API): copy `OptiScaler\plugins\openfg-amd.asi` and the `openfg-amd\` folder next to OptiScaler and set `[Plugins]
LoadAsiPlugins=true`. `OpenFG.asi`, the plugin of the earlier versions, is for OptiScaler 0.9.5 and older; the rest of this
section is about it.

`OpenFG.asi` works with the official OptiScaler (tested with 0.9.5), up to 3X. In our fork the plugin turns itself off,
because OpenFG is already built in.

1. Next to OptiScaler: the `openfg\` folder and `OpenFG.ini` (optional; the plugin writes one with the defaults).
2. In OptiScaler's `plugins\` folder: `OpenFG.asi`.
3. In `OptiScaler.ini`: `[Plugins] LoadAsiPlugins=true`, and `[FrameGen] FGInput=nukems`, `FGOutput=nukems` (follow
   OptiScaler's guide for that mode). If OpenFG cannot run, OptiScaler's own frame generation takes over.
4. Turn on DLSS Frame Generation in the game.

In game, the OpenFG sidebar opens and closes with OptiScaler's menu key (**Insert**), beside OptiScaler's menu, or alone
with **Ctrl+F10**; **Esc** closes it. It holds on / off, preset, up to 2X or 3X, sharp warp, reflection guard and a
status table, in English, Portuguese or Chinese. The keys can be changed in `OpenFG.ini` (`[Overlay] MenuKey`,
`[Overlay] PanelKey`).

## Performance and quality

GPU time at 1080p, preset C, outside a game (real frame / each generated frame):

| Card | Real frame | Generated frame |
|---|---|---|
| RX 9070 XT | 0.77 ms | 0.18 ms |
| RX 7900 XTX (two machines) | 0.69 ms | 0.16 ms |
| RX 7800 XT | 1.15 ms | 0.27 ms |
| Radeon 8060S | 2.30 ms | 0.58 ms |

For comparison, NVIDIA's DLSS-G on an RTX 5060 Ti took 0.23 ms per generated frame with preset C and 0.94 ms with
preset A.

The table is from 0.1.0. 0.1.2 is faster, with the same picture byte for byte. On the RX 9070 XT, measured with the
per-pass timer on (it adds about 5%), preset C's real frame went from 0.81 to 0.68 ms at 1080p, 1.31 to 1.20 ms at
1440p and 1.95 to 1.84 ms at 4K, and each generated frame from 0.18 to 0.17, 0.32 to 0.30 and 0.78 to 0.70 ms. Preset
A's real frame went from 1.13 to 0.64 ms at 1080p and 1.86 to 1.09 ms at 1440p. The other cards were not measured
again.

Quality against NVIDIA's own generated frames (RTX 5060 Ti, same inputs), PSNR of each generated frame at frame 10 of
a sequence, outside a game:

| Case | Generated frames |
|---|---|
| 1080p, 4X, preset C | 64.87 / 64.76 / 65.05 dB |
| 1440p, 4X, preset C | 66.87 / 66.78 / 66.72 dB |
| 1080p, 4X, preset A | 64.02 / 63.25 / 64.40 dB |
| 1080p, 6X, preset C | 64.49 to 65.12 dB |

Played in Cyberpunk 2077 (our fork and the plugin) and in Neverness to Everness (1440p, 3X, preset C, with OpenRR).

## How it works

- Preset C runs NVIDIA's small frame generation network (DL1Net); preset A adds the second one (DL2Net). Around them,
  about 25 kernels written by hand do the motion vectors, the push-pull passes and the blending, as NVIDIA's runtime
  does.
- The runtime reads the weights from the player's `nvngx_dlssg.dll` by finding the code that uploads them, not by fixed
  offsets.
- The kernels are our own GLSL compute shaders, compiled to SPIR-V. They run on the game's own device and are recorded
  into the game's command list.

### Clean room

- The kernels, the weight loader and the runtime are our own work. No GPL port and no third-party frame generation mod
  was opened or used, and no OptiScaler code is copied here.
- What the networks and kernels do was worked out from NVIDIA's DLL, its public SDK headers and real output of an RTX
  card, and the output is checked against that.
- No NVIDIA binaries, weights or extracted kernels are in this repository or its packages.

## Building

[BUILDING.md](BUILDING.md) has every option, the other kernel sets and the tests. [DEVELOPMENT.md](DEVELOPMENT.md) explains the code, for
anyone who wants to continue it.

Needs Visual Studio 2026 (MSVC), CMake 3.24 or newer, the Vulkan SDK (for `glslangValidator` and `dxc`) and Python 3 with NumPy.

```
cmake -S runtime -B runtime/build -G "Visual Studio 18 2026" -A x64
cmake --build runtime/build --config Release
python tools/fg_rt.py init --dll <path to nvngx_dlssg.dll>
python tools/fg_rt.py stage <package folder>
```

`runtime\build\stage\` holds `OpenFgRuntime.dll`, the kernels in `openfg\` and `asi\OpenFG.asi`. `fg_rt.py init` builds
the network kernels for the common output sizes (it runs on a supported card), and `stage` writes the `openfg\` folder
of a package with both kernel sets. The C interface is in `runtime\include\openfg_api.h`.

## Known limits

- The HUD is the largest problem left in some games, mostly when the game does not give a HUD-less image.
- 4X to 6X are paced by OptiScaler and are for testing. Even spacing adds latency (in a Cyberpunk 2077 test, 41.6 ms
  to 50.4 ms).
- Preset A costs about 4 times more per generated frame, works up to 1440p and does not take an FP16 (scRGB)
  swapchain.
- The plugin: D3D12 only, up to 3X, the game's Streamline paces the frames.
- The first start in a Vulkan game compiles the kernels for up to about 20 seconds. It happens once per driver.
- Linux: only the RX 9070 XT has been tested, and frame pacing is less even than on Windows.
- Not tested: Vulkan and D3D11 in more games, HDR10 with the plugin, the plugin on RX 7000, OptiScaler 10 in a game.

## Related projects

- [OpenRR](https://github.com/OpenNeuralRendering/OpenRR): DLSS Ray Reconstruction on AMD.
- [OpenSR](https://github.com/OpenNeuralRendering/OpenSR): DLSS Super Resolution on AMD.
- [OpenNR OptiScaler fork](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler) and the
  [OpenNR Installer](https://github.com/zmodelerlover/OpenNR-Installer/releases).

## Credits

- TheAutomatic: the plugin's sidebar is adapted from his menu, and work on the runtime (finding the real GPU, safety
  checks when loading, R9G9B9E5).
- The players who tested OpenFG in their games and ran the RX 7000 test kits.

## License

Copyright (c) 2026 OpenNR.

OpenFG is free software under the GNU General Public License, version 3 or (at your option) any later version
(GPL-3.0-or-later). The full text is in [`LICENSE`](LICENSE). Third-party parts keep their own licenses, listed in
[`THIRD_PARTY.md`](THIRD_PARTY.md).

mochizuki0323, TheAutomatic and PotterSkxawng may also use this code under the MIT License: see [`MIT-PERMISSION.md`](MIT-PERMISSION.md).

Test builds handed out before this change were released under the MIT License and stay under it.

NVIDIA, DLSS and the DLSS models are NVIDIA's. This project is not affiliated with NVIDIA or AMD.
