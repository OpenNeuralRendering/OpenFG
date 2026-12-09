# Third-party code

- `asi/common/minhook/`: MinHook 1.3.4 (Tsuda Kageyu) with the Hacker Disassembler Engine (Vyacheslav Patkov),
  BSD 2-Clause. Full text in `asi/common/minhook/LICENSE.txt`; see `asi/common/THIRD_PARTY.md`.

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

These components keep their own licenses (BSD 2-Clause, MIT), which are compatible with the GPLv3. Everything else in this
repository is GPL-3.0-or-later (`LICENSE`).
