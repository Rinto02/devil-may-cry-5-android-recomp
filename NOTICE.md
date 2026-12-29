# Third-party notices

## PocketKiln (MIT) — reference / pattern cross-check

- Project: https://github.com/Hcode91/PocketKiln
- Licence: MIT License, Copyright (c) 2026 Hcode91
- Used as: a reference cross-check for the 64-bit WASAPI endpoint
  behaviour (IMMEndpoint/GetDataFlow, capture-flow handling,
  shared-mode `IsFormatSupported` closest-format contract) and for
  the DXVK COM-dispatch float-by-value method set
  (`ClearDepthStencilView`, `SetResourceMinLOD`,
  `GetResourceMinLOD`, Present counting), which this runtime
  already handled. The implementations in this repository are our
  own; no PocketKiln source files are copied in.
- Explicitly NOT used: PocketKiln's GPL-3.0 parts (`relic/`,
  `kiln/src/upx.cpp`, Vita3K/xBRZ, bundled mkxp-z). Nothing GPL is
  included in this repository.

MIT License text (PocketKiln):

> Permission is hereby granted, free of charge, to any person
> obtaining a copy of this software and associated documentation
> files (the "Software"), to deal in the Software without
> restriction, including without limitation the rights to use,
> copy, modify, merge, publish, distribute, sublicense, and/or sell
> copies of the Software, and to permit persons to whom the
> Software is furnished to do so, subject to the following
> conditions: The above copyright notice and this permission
> notice shall be included in all copies or substantial portions
> of the Software. THE SOFTWARE IS PROVIDED "AS IS", WITHOUT
> WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT NOT
> LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A
> PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
> AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES
> OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
> OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
> SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

## DXVK / dxvk-native (zlib)

- Project: https://github.com/doitsujin/dxvk
- Licence: zlib/libpng. The DXVK libraries bundled by CI are built
  from upstream dxvk-native; credit to Philip Rebohle and
  contributors. See the upstream repository for the full licence
  text.

## libadrenotools + linkernsbypass (BSD-2-Clause)

- Project: https://github.com/bylaws/libadrenotools
- Licence: BSD 2-Clause, Copyright (c) 2021, Billy Laws.
  Vendored under `third_party/libadrenotools/` (with its
  `lib/linkernsbypass`, same licence) to load a user-picked
  custom Turnip Vulkan driver rootless; stock driver is the
  fallback. Full licence text in
  `third_party/libadrenotools/LICENSE`.
- The Turnip driver itself is NOT bundled: the user picks their
  own driver zip in the app (Mesa, MIT, credit to Mesa/The412Banner
  A8xx builds).
