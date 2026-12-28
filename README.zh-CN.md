# OpenFG

[English](README.md) | [Português (Brasil)](README.pt-BR.md) | 简体中文

> **本项目已结束。** 最后一个版本是 0.1.5，于 2026 年 12 月发布。它仍可使用和下载，但已无人维护：不会再有修复，也不会支持新的驱动或游戏，
> issue 和 pull request 可能得不到回复。
>
> 代码是以 GPL-3.0-or-later 发布的自由软件。欢迎 fork：请保留许可证和署名，并使用你自己的名称。请从 [BUILDING.md](BUILDING.md) 开始，
> 另见[已知问题](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/KNOWN-ISSUES.md)和[未来的驱动](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/FUTURE-DRIVERS.md)（英文）。

> 本中文说明由非母语者撰写，尚未经过母语者审校。如有不准确或不自然之处，欢迎指正。

OpenFG 在 AMD Radeon RX 9000 系列显卡（RDNA4）上运行 NVIDIA DLSS Frame Generation（帧生成，DLSS-G），所有 kernel 均
为从零编写。它是 OpenNR 项目的帧生成运行时：游戏开启 DLSS Frame Generation 时，由 OptiScaler 把画面交给 OpenFG。
RX 7000 系列显卡和 RDNA3 / RDNA 3.5 核显为实验性支持。

**状态：** 0.1.5，最后一个版本，2026 年 12 月。通过 Proton 运行的 Linux 为实验性支持。

Copyright (c) 2026 OpenNR。许可证：GPL-3.0-or-later（见[许可证](#许可证)）。

Discord：<https://discord.gg/2Tvt9KNWTt> · Ko-fi：<https://ko-fi.com/T6T213OVFE>

## 运行要求

- **显卡**：RX 9000 系列（RDNA4）。RX 7000 系列和 RDNA3 / RDNA 3.5 核显为实验性支持，使用单独的一套 kernel
  （`openfg\net-gfx11\`）；已在四台机器上生成正确的帧（两块 RX 7900 XTX、一块 RX 7800 XT、一台 Radeon 8060S）。
  RX 6000 及更早的显卡不支持。
- **驱动**：较新的 AMD Adrenalin 驱动（使用 26.11.2 和 26.12.1 开发和测试）。比本版本更新的驱动请见
  [FUTURE-DRIVERS.md](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/FUTURE-DRIVERS.md)（英文）。在 Linux 上使用 Mesa 的 RADV：见
  [OpenNR on Linux](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler/blob/dlss-neural-rendering/docs/LINUX.md)（英文）。
- **游戏**：支持 DLSS Frame Generation（Streamline）的 D3D12 游戏；在 OpenNR 版 OptiScaler 中也支持 D3D11（通过其
  D3D12 桥接）和 Vulkan（实验性）。
- **NVIDIA 文件**：游戏自带的 `nvngx_dlssg.dll`。OpenFG 在玩家自己的电脑上从这个文件读取网络权重。目前检查过的 310.x
  文件（310.1.0、310.6.0、310.7.128、310.9.1、310.9.16）权重完全相同；3.5.0 是另一个网络，不支持。本项目不分发任何
  NVIDIA 文件。

## 安装与使用

### 在 OpenNR 版 OptiScaler 中

OpenFG 已内置于 [OpenNR 的 OptiScaler 分支](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler)。把
`OpenFgRuntime.dll` 和 `openfg\` 文件夹放到 OptiScaler 旁边，然后在 `OptiScaler.ini` 中设置：

```
[FrameGen]
FGInput=dlssg
FGOutput=openfg
```

这样 OpenFG 就会接管游戏的 DLSS Frame Generation：由游戏自带的帧生成开关和倍数控制开启，2X 和 3X 由游戏的 Streamline 控制帧
节奏。选项在 Insert 菜单和 `[FrameGen]` 中：

| 选项 | 默认值 | 作用 |
|---|---|---|
| `OpenFGPreset` | `C` | `C` = FG Lite（较轻的网络）；`A` = FG Lite 加第二个网络，每个生成帧的开销约为 4 倍 |
| `OpenFGMaxGenerated` | `2`（3X） | 每个真实帧向游戏提供的生成帧数，1 到 5。3 到 5（4X 到 6X）仅供测试：由 OptiScaler 自己呈现并控制帧节奏 |
| `OpenFGPacerWithReShade` | `true` | 由 OptiScaler 加载 ReShade 时，2X 和 3X 也由 OptiScaler 呈现并控制帧节奏，使生成帧能够显示到屏幕上 |
| `OpenFGEvenSpacing` | `true` | 4X 及以上：生成帧与真实帧等间隔（帧时间曲线更平滑，真实帧会晚几毫秒显示） |
| `OpenFGEarlyStart` | `true` | 4X 及以上：每个生成帧单独标记完成，第一个生成帧一完成就显示。游戏外测试（RX 9070 XT 上的帧节奏测试）中，预设 C 在 4X 和 6X 下真实帧提前 0.6 到 1.2 ms 显示，预设 A 在 6X 下提前 5.3 ms，帧节奏不变 |
| `OpenFGUiRecompose` | 游戏提供无 HUD 画面和 UI 纹理时开启 | 生成帧由无 HUD 画面生成，再把最近真实帧的 UI 叠加上去，HUD 不会随镜头移动 |
| `OpenFGSharpWarp` | `false` | 实验性：基础帧率高时生成帧更清晰；真实帧率在 30-40 fps 的快速运动中可能留下拖影 |
| `OpenFGReflectionGuard` | `true` | 仅在开启 `OpenFGSharpWarp` 时有效：游戏运动矢量不会移动的反射只显示一次，而不是两次 |
| `OpenFGVulkan` | `false` | 实验性：在 Vulkan 游戏中使用 OpenFG，基于 FSR FG 的交换链 |
| `OpenFGFinalImage` | `false` | 实验性：在没有超分的游戏中使用 OpenFG，运动信息来自最终画面 NR |

### 作为官方 OptiScaler 的插件

共有两个插件。`openfg-amd.asi` 由 TheAutomatic 编写，用于 OptiScaler 0.10（带插件 API 的 nightly 版本）：把
`OptiScaler\plugins\openfg-amd.asi` 和 `openfg-amd\` 文件夹复制到 OptiScaler 旁边，并设置 `[Plugins]
LoadAsiPlugins=true`。`OpenFG.asi` 是之前版本的插件，用于 OptiScaler 0.9.5 及更早版本；本节其余内容均针对它。

`OpenFG.asi` 可用于官方原版 OptiScaler（已在 0.9.5 上测试），最高 3X。在我们的分支里插件会自动关闭，因为 OpenFG
已经内置。

1. 放在 OptiScaler 旁边：`openfg\` 文件夹和 `OpenFG.ini`（可选；插件会写入一个默认配置）。
2. 放进 OptiScaler 的 `plugins\` 文件夹：`OpenFG.asi`。
3. 在 `OptiScaler.ini` 中设置 `[Plugins] LoadAsiPlugins=true`，以及 `[FrameGen] FGInput=nukems`、
   `FGOutput=nukems`（按 OptiScaler 对该模式的说明配置）。OpenFG 无法运行时，由 OptiScaler 自己的帧生成接管。
4. 在游戏中开启 DLSS Frame Generation。

游戏内，OpenFG 侧边栏随 OptiScaler 的菜单键（**Insert**）打开和关闭，显示在 OptiScaler 菜单旁边；也可以用 **Ctrl+F10**
单独打开；**Esc** 关闭。侧边栏里有开 / 关、预设、最高 2X 或 3X、sharp warp、反射保护和状态表，语言为英文、葡萄牙文或中文。
按键可以在 `OpenFG.ini` 中修改（`[Overlay] MenuKey`、`[Overlay] PanelKey`）。

## 性能与画质

1080p、预设 C、游戏外测试的 GPU 耗时（真实帧 / 每个生成帧）：

| 显卡 | 真实帧 | 生成帧 |
|---|---|---|
| RX 9070 XT | 0.77 ms | 0.18 ms |
| RX 7900 XTX（两台机器） | 0.69 ms | 0.16 ms |
| RX 7800 XT | 1.15 ms | 0.27 ms |
| Radeon 8060S | 2.30 ms | 0.58 ms |

作为对比，NVIDIA 的 DLSS-G 在 RTX 5060 Ti 上每个生成帧耗时：预设 C 为 0.23 ms，预设 A 为 0.94 ms。

上表是 0.1.0 的数据。0.1.2 更快，输出画面逐字节相同。在 RX 9070 XT 上，开启逐 pass 计时（约增加 5%）测得：预设 C 的真实帧
在 1080p 从 0.81 降到 0.68 ms，1440p 从 1.31 降到 1.20 ms，4K 从 1.95 降到 1.84 ms；每个生成帧分别从 0.18 降到 0.17、
0.32 降到 0.30、0.78 降到 0.70 ms。预设 A 的真实帧在 1080p 从 1.13 降到 0.64 ms，1440p 从 1.86 降到 1.09 ms。其他显卡
没有重新测量。

与 NVIDIA 自身生成帧的画质对比（RTX 5060 Ti，相同输入），序列第 10 帧中每个生成帧的 PSNR，游戏外测试：

| 场景 | 生成帧 |
|---|---|
| 1080p，4X，预设 C | 64.87 / 64.76 / 65.05 dB |
| 1440p，4X，预设 C | 66.87 / 66.78 / 66.72 dB |
| 1080p，4X，预设 A | 64.02 / 63.25 / 64.40 dB |
| 1080p，6X，预设 C | 64.49 到 65.12 dB |

已在《赛博朋克 2077》（我们的分支和插件）以及《异环》（Neverness to Everness，1440p、3X、预设 C，配合 OpenRR）中
实际游玩。

## 工作原理

- 预设 C 运行 NVIDIA 的小型帧生成网络（DL1Net）；预设 A 再加上第二个网络（DL2Net）。网络之外，约 25 个手写 kernel
  负责运动矢量、push-pull 处理和混合，与 NVIDIA 运行时的做法一致。
- 运行时通过找到上传权重的代码，从玩家的 `nvngx_dlssg.dll` 读取权重，而不是依赖固定偏移。
- kernel 是我们自己编写的 GLSL 计算着色器，编译为 SPIR-V。它们运行在游戏自己的设备上，并录制进游戏的命令列表。

### 净室实现（Clean room）

- kernel、权重加载器和运行时都是我们自己的成果。没有打开或使用任何 GPL 移植或第三方帧生成 mod，也没有复制
  OptiScaler 的代码。
- 网络和 kernel 的行为是根据 NVIDIA 的 DLL、其公开的 SDK 头文件以及 RTX 显卡的真实输出分析得出的，输出会与之对比
  验证。
- 本仓库及其发布包中不含任何 NVIDIA 二进制文件、权重或提取出的 kernel。

## 编译

[BUILDING.md](BUILDING.md) 列出所有选项、其他 kernel 集和测试方法。[DEVELOPMENT.md](DEVELOPMENT.md) 讲解代码结构，供想继续开发的人参考（均为英文）。

需要 Visual Studio 2026（MSVC）、CMake 3.24 或更新版本、Vulkan SDK（用于 `glslangValidator` 和 `dxc`）以及带 NumPy 的
Python 3。

```
cmake -S runtime -B runtime/build -G "Visual Studio 18 2026" -A x64
cmake --build runtime/build --config Release
python tools/fg_rt.py init --dll <nvngx_dlssg.dll 的路径>
python tools/fg_rt.py stage <发布包文件夹>
```

`runtime\build\stage\` 中包含 `OpenFgRuntime.dll`、`openfg\` 中的 kernel 和 `asi\OpenFG.asi`。`fg_rt.py init` 为常见
输出分辨率编译网络 kernel（需要在受支持的显卡上运行），`stage` 生成发布包的 `openfg\` 文件夹，包含两套 kernel。C 接口在
`runtime\include\openfg_api.h`。

## 已知限制

- 在部分游戏中，HUD 仍是最大的问题，尤其是游戏不提供无 HUD 画面时。
- 4X 到 6X 由 OptiScaler 控制帧节奏，仅供测试。等间隔会增加延迟（在《赛博朋克 2077》的一次测试中从 41.6 ms 增加到
  50.4 ms）。
- 预设 A 每个生成帧的开销约为 4 倍，最高支持 1440p，不支持 FP16（scRGB）交换链。
- 插件：仅支持 D3D12，最高 3X，帧节奏由游戏的 Streamline 控制。
- Linux：只测试过 RX 9070 XT，帧节奏不如 Windows 均匀。
- 未测试：更多游戏中的 Vulkan 和 D3D11、插件下的 HDR10、插件在 RX 7000 上运行、OptiScaler 10 的游戏内运行。

## 相关项目

- [OpenRR](https://github.com/OpenNeuralRendering/OpenRR)：在 AMD 上运行 DLSS Ray Reconstruction（光线重建）。
- [OpenSR](https://github.com/OpenNeuralRendering/OpenSR)：在 AMD 上运行 DLSS Super Resolution（超分辨率）。
- [OpenNR 的 OptiScaler 分支](https://github.com/MatheusFerreiraS/OpenNR-OptiScaler) 和
  [OpenNR 安装器](https://github.com/zmodelerlover/OpenNR-Installer/releases)。

## 致谢

- TheAutomatic：插件的侧边栏改编自他的菜单；他也参与了运行时的工作（识别真实显卡、加载时的安全检查、R9G9B9E5）。
- 在自己的游戏中测试 OpenFG、运行 RX 7000 测试包的玩家们。

## 许可证

Copyright (c) 2026 OpenNR。

OpenFG 是自由软件，采用 GNU 通用公共许可证第 3 版或（由你选择）任何更新的版本（GPL-3.0-or-later）。完整文本见
[`LICENSE`](LICENSE)。第三方部分保留各自的许可证，列于 [`THIRD_PARTY.md`](THIRD_PARTY.md)。

mochizuki0323、TheAutomatic 与 PotterSkxawng 也可以按 MIT 许可证使用本代码：见 [`MIT-PERMISSION.md`](MIT-PERMISSION.md)。

此前分发的测试版本以 MIT 许可证发布，并继续适用 MIT 许可证。

NVIDIA、DLSS 及 DLSS 模型归 NVIDIA 所有。本项目与 NVIDIA 和 AMD 均无关联。
