# Developing OpenFG

For someone who wants to continue this code. [BUILDING.md](BUILDING.md) says how to compile it.

## What it is

OpenFG makes frames between two real ones, as DLSS Frame Generation does, on AMD cards. The code is ours. The weights are read from the player's own
`nvngx_dlssg.dll` and never saved in this repository.

- **Preset C** (the default): one small network (DL1Net) with about 25 kernels around it, for the motion vectors, the holes and the
  blending.
- **Preset A**: a second network (DL2Net) as well. About four times the cost for each generated frame.

OpenFG only makes the pictures. **It does not present them.** Pacing belongs to the host: Streamline, FSR's swapchain, or the pacer in the
OpenNR OptiScaler (`framegen\openfg\OpenFG_Pacer.*` there). When frames are uneven, look there first.

## One real frame

1. `OfgRecordFrameInputs`: depth, motion vectors, the image without HUD and the HUD, in one of 4 slots.
2. `OfgRecordGenerate`: takes the finished image, does the work that is common to all generated frames, and writes 1 to 5 of them.
   `OfgRecordGenerateIndexed` does the same with one call per generated frame, as Streamline asks.

Both record into the host's command list. `runtime\include\openfg_api.h` documents every field, the Vulkan calls included.

## Where things are

| Path | What |
|---|---|
| `runtime\src\runtime.cpp` | the interface and the whole chain, for both presets |
| `runtime\src\net.hpp` | the networks: packs the weights and picks a kernel for each layer |
| `runtime\src\weights.cpp` | finds the weights by the code in NVIDIA's DLL that uploads them |
| `runtime\src\d3d12.cpp`, `vkc.cpp` | run the kernels on the game's D3D12 device |
| `runtime\src\vkhost.cpp`, `vkinst.hpp` | the same on a Vulkan game's device |
| `runtime\shaders\` | copies and conversions of the inputs, camera estimate |
| `gpu_fg\shaders\` | the kernels of the chain, in GLSL. `net\convf.comp` is the one kernel of the networks |
| `tools\fg_rt.py` | makes the network kernels, puts a package together and checks it |
| `asi\` | `openfg-amd.asi`, the plugin for the official OptiScaler |
| `asi-legacy\` | `OpenFG.asi`, the older plugin |

## The network kernels

`convf.comp` is compiled once for each combination of layer shape and screen size. The name of the file holds the options, for example
`cf_r3_n8_...`. The runtime computes the names it needs and stops if a file is missing.

- `ofg_net_names` lists the names for every supported size. It needs no GPU.
- `fg_rt.py init` builds the files, and `fg_rt.py check` fails if one is missing.
- After any change in `net.hpp`, `convf.comp` or the supported sizes, do both again, for `net` (RX 9000) and `net-gfx11` (RX 7000).

In D3D12, AMD's Vulkan driver compiles the SPIR-V on the player's PC and the runtime gives the machine code to the D3D12 driver as an ELF
file (`CreateComputePipelineFromElf`). A self-test checks it on each new driver. OpenFG has no reserve path: if this fails, it stays
off and the game goes on without it.

## Common changes

**A new `nvngx_dlssg.dll`.** The runtime follows the code of the DLL, so a new version often works without changes. "structure changed?" in the log
means that it does not.

**An option for the picture.** Add it at the end of `OfgCreateInfo`, with 0 as "as before". Hosts send the size of the struct and older ones
must keep working.

**A new game format.** The formats are listed in `openfg_api.h`, at `OfgCreateInfo` and `OfgFrameInputs`.

## Testing without a game

`ofg_rt_validate` (D3D12) and `ofg_rt_validate_vk` (Vulkan) feed saved frames to the DLL. The frames are not published, so you need your
own: colour, depth and motion of a few frames in a row. `runtime\validate\seq.hpp` shows how they are read.

Compare the generated frames with those of the last release, byte by byte.

**Never test a change of inputs for the first time in a game with the frames read in place** (`keep` and `late`). A wrong state or lifetime
there can hang the GPU. Test with copies first.

## Switches for finding problems

Environment variables, for tests:

| Variable | Effect |
|---|---|
| `OFG_DIRECT=0` | copy the textures instead of reading them in place |
| `OFG_UI_RECOMP`, `OFG_CAND_BLEND`, `OFG_CUBIC` | replace the option of the same meaning in `OfgCreateInfo` |
| `OFG_PROF=<file>` | the time of each kernel |
| `OPENNR_DRIVER_PATH=trust` | use a newer driver format as if it were the known one |

## Rules that came from real bugs

- **The HUD.** Without an image without HUD, the HUD moves with the scene. `ui_recompose` puts it back from the real frame. It needs the image
  without HUD to be in the same colour space as the final one.
- **HDR.** RGB10A2 can be SDR or HDR10. The host says which with `color_space`; a wrong value makes the generated frames darker or
  brighter than the real ones, which looks like flicker.
- **Motion vectors.** `mv_scale` turns them into 0..1 of the screen. Most "wobbling" pictures were a wrong scale or a wrong depth
  direction.
- **Camera cuts.** Without `reset` the first frame after a cut is a mix of two scenes.
- **Buffers are released late** on purpose. The runtime does not wait for the host's queues.
- Measure at a fixed GPU clock, or alternate old and new many times.
- Keep the code free of other people's ports. The README says what "clean room" means here.

Comments cite `docs/FASE*.md` and tools such as `fg_gpu.py`. They were internal and are not published.
