# Third-party code

- `asi-legacy/common/minhook/`: MinHook 1.3.4 (Tsuda Kageyu) with the Hacker Disassembler Engine (Vyacheslav Patkov),
  BSD 2-Clause. Full text in `asi-legacy/common/minhook/LICENSE.txt`; see `asi-legacy/common/THIRD_PARTY.md`.

- `asi/`: TheAutomatic's openfg-amd.asi plugin (https://github.com/TheAutomatic/OpenFG, branch asi-plugin, commits
  b4e71fd, 7a85db8 and 3f49f79) as he has it, under the grant and notice below, except `asi/src/ofg_ngx_abi.hpp`, which is
  ours (his was in part transcribed from NVIDIA's NGX SDK headers), the MSVC portability lines (`OFG_RETURN_ADDRESS`)
  and the DLSSG provider's Init / Init_Ext, which no longer read feature info OptiScaler does not pass. Its MSVC build is
  in `runtime/CMakeLists.txt` (OPENFG_ASI).
- `asi/src/optiscaler_plugin.h`: OptiScaler's plugin API header (https://github.com/optiscaler/OptiScaler `plugin_sdk/`),
  MIT, Copyright (c) 2026 OptiScaler contributors; the notice is in the file.
- `asi/third_party/vulkan/`: the Khronos Vulkan headers, Apache-2.0 (notices in the files).
- `asi/lang/fonts/Noto-CJK-LICENSE.txt`: the licence of Noto Sans CJK (SIL Open Font License 1.1), which the menu can
  use for Chinese, Japanese and Korean; the font itself is not in git.

- Contribution by TheAutomatic (https://github.com/TheAutomatic/OpenFG, branch asi-plugin): parts of his commits
  b4e71fd and 7a85db8 in `runtime/` (the GPU identity through D3DKMT, the root signature on the device a heap reports,
  bounds checks in the ELF and PE parsers, the locked OfgGetLastError, the ExitProcess guard, the R9G9B9E5 format in
  `runtime/shaders/ingest.comp` and `pack_out.comp`, the Vulkan compiler device made on a cache miss). His commits there
  are published under PolyForm Noncommercial 1.0.0; on 2026-12-04 TheAutomatic granted OpenNR in writing the use of
  them under the MIT License, also in projects under GPL-3.0-or-later, with his name and the repository URL kept
  (`THEAUTOMATIC-PERMISSION.md`). They are used here under that grant and the notice below. Each commit with his work
  carries his name as author or co-author and the commit of his it comes from.

```
MIT License

Copyright (c) 2026 TheAutomatic

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

- vkd3d-proton (https://github.com/HansKristian-Work/vkd3d-proton, LGPL-2.1-or-later, the vkd3d-proton authors): the COM
  interface declarations in `runtime/src/vkhost.cpp` are transcribed from its `vkd3d_device_vkd3d_ext.idl`. LGPL-2.1 code may
  be used under the GPL (LGPL-2.1 section 3); the full text is at
  https://www.gnu.org/licenses/old-licenses/lgpl-2.1.html. They stay under
  the LGPL: an MIT permission we give for this repository does not cover them.

These components keep their own licenses (BSD 2-Clause, MIT, Apache-2.0, OFL-1.1, LGPL-2.1-or-later), which are compatible with the GPLv3. Everything else in this
repository is GPL-3.0-or-later (`LICENSE`).
