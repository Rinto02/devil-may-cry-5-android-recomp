# DMC5 metadata — phone only, no PC, no full 35 GB download

## Status update (2026-12-27)

Device-proven so far (owner phone, REDMI Turbo 4 Pro / Adreno 825):

- ✅ Whole-image lift **179/179 chunks, 178,664 functions, TODO 956,
  unresolved 0**; ARM64 compile **179/179**; **Gate B PASS** (lifter
  qualified — not a boot claim). Pre-closure lift of all .pdata starts:
  defined **364,214**, missing **0**.
- ✅ Entry/init: global constructors (`_initterm called=2183
  unresolved=0`), window, pak + patches through `patch_008` read,
  `dmc5config.ini` DX11 config, D3D11 device/swapchain/backbuffer RTV
  (`rtv_bb=1`). GetDisplayModeList 28-byte-stride heap corruption
  root-fixed. Message pump flows (`get=1248 dispatch=1248 paint=1`).
- ✅ Steam gate passed (2026-12-27): honest local/offline shim from the
  player's own copy (real `steam_api64.dll` exports read only, never
  executed/bundled), app id 601150, `steam_init ret=1 local_offline=1`,
  no online features, no network error.
- ✅ Android shell D1/D3 (Vulkan clear/present, shell only — **not** a
  game frame); DXVK triangle test PASS on device (standalone, not game
  rendering).

Host/CI-proven, device proof ⬜:

- ✅ Step 4 COM bridge to DXVK (opt-in `DMC5RT_DXVK=1`): guest COM
  wrappers forward to real DXVK D3D11/DXGI — factory/adapter/output/
  swapchain/device/child + context slots 3–147, WCHAR desc override,
  mock-backend host test. Game shader/Present through it ⬜.
- ✅ APK Prepare scaffolding: SAF game-folder pick, exe size/SHA-256
  pinned-build validation, cache-key/stale detection for
  `libdmc5gen.so`, save export/import bundle (CRC, backup-before-
  overwrite), AAudio output stream, touch buttons + remap, Raw Input
  device-arrival frontend. In-APK lift/compile stage and audible
  audio ⬜; folder validation is not a boot claim.

Current gate — ⏳ **Wwise audio init/Term**: Term destructors run with
the audio-device object never created (`fault_addr=0x0
rip=0x1427feb6b`, `term_field68=0`, no WASAPI/XAudio2 attempt yet;
XAudio2_9 LoadLibrary already succeeds). `shader=0 presents=0`.

Still remaining — ⬜ (device-only unless named):

- ⬜ Wwise init completion / WASAPI-XAudio2 device creation, audible
  audio output.
- ⬜ Shader creation, first Present, real game frame through DXVK,
  title screen (D5), save/load in game, gameplay (D6), stability
  (D7), FPS/heat. No boot/title/frame/FPS claim until device proof.
- ⬜ In-APK Prepare lift/compile producing `libdmc5gen.so` (Termux
  pipeline is the proven path today), final touch/HUD design.

Sections below are the dated record at the time of writing; where a
status claim below conflicts with the block above, the block above
is current. Nothing below was deleted.

Goal: pin the exact Steam build of your own Devil May Cry 5 copy for the
static-recompilation census, using only your phone. You will download
**only the exe depot (~37 MB compressed)**, not the full game, run the
census tool on the phone, and send back a small JSON. Never send
the exe, your password, or Steam Guard codes to anyone — including chat.

Key facts (SteamDB):

- App ID `601150` (Devil May Cry 5)
- Depot `601151` = SAG Content (the ~35 GB game data — **do not download**)
- Depot `601152` = SAG Execution — contains exactly one file,
  `DevilMayCry5.exe`, ~130 MiB on disk, ~37 MiB compressed

## Route A (recommended): Termux + DepotDownloader, exe depot only

### 1. Install Termux

Install Termux from F-Droid or GitHub releases. The Play Store build is
abandoned and broken; do not use it.

### 2. Install tools in Termux

```
pkg update -y
pkg install -y depotdownloader python git
termux-setup-storage
```

Termux ships a native ARM64 `depotdownloader` package (with its .NET
runtime), so no proot/Ubuntu and no steamcmd (steamcmd is 32-bit x86
and cannot run on the phone). If `pkg install depotdownloader` is not
found on your mirror, fallback:

```
pkg install -y dotnet-runtime-9.0 unzip curl
curl -Lo dd.zip https://github.com/SteamRE/DepotDownloader/releases/download/DepotDownloader_3.4.0/DepotDownloader-framework.zip
mkdir -p ~/dd && unzip -q dd.zip -d ~/dd
```

Then replace `depotdownloader` in the commands below with
`dotnet ~/dd/DepotDownloader.dll`. Use the **framework** zip, not
`linux-arm64` (that one links glibc; Termux is bionic). If .NET fails
with a GC heap error, run `export DOTNET_GCHeapHardLimit=0x40000000`
first and retry.

### 3. Download only the exe depot

Keep Termux in the foreground, phone charging. Run:

```
mkdir -p ~/dmc5-meta && cd ~/dmc5-meta
depotdownloader -app 601150 -depot 601152 -os windows -osarch 64 \
  -dir ~/dmc5-meta/exe -username YOUR_STEAM_USERNAME -remember-password
```

- Replace `YOUR_STEAM_USERNAME` with your Steam account name. It will
  ask for your password interactively in Termux — type it there only.
  Never put `-password ...` in the command (it lands in shell history)
  and never paste credentials into chat.
- Steam Guard: approve in the Steam mobile app, or enter the code in
  Termux. `-remember-password` stores a login token on the phone so
  later runs skip the prompt.
- Alternative login: replace `-username ... -remember-password` with
  `-qr -remember-password` and scan the QR code with the Steam app —
  no password typing at all. (You need a second screen or screenshot
  trick for QR; username login is simpler on one phone.)
- Expected download: ~37 MB. If it starts downloading gigabytes, stop
  it (Ctrl+C) — you picked the content depot by mistake.

Optional but useful first: add `-manifest-only` to the same command to
fetch only the human-readable manifest (file list + manifest ID)
before downloading the exe. The manifest ID pins the exact depot
version; note it from the output/filename.

### 4. Get the census tool and run it

```
cd ~/dmc5-meta
git clone https://github.com/Rinto02/devil-may-cry-5-android-recomp
find ~/dmc5-meta/exe -name 'DevilMayCry5.exe'
pip install capstone   # optional; enables the real instruction census
python3 devil-may-cry-5-android-recomp/tools/census.py \
  "$(find ~/dmc5-meta/exe -name 'DevilMayCry5.exe' | head -1)" \
  --md dmc5-census.md > dmc5-census.json
cat dmc5-census.md
```

The census prints hashes, section names/sizes, imported DLL/function
**names**, function-boundary and instruction **counts** only — no code
bytes, no assets. That JSON is safe to send. See `docs/CENSUS.md`.

Also record the exe size and hash (hash is metadata, safe to send):

```
ls -l $(find ~/dmc5-meta/exe -name 'DevilMayCry5.exe' | head -1)
sha256sum $(find ~/dmc5-meta/exe -name 'DevilMayCry5.exe' | head -1)
```

### 5. Steam build ID and DLC list

DepotDownloader does not write an `appmanifest_601150.acf`, so get the
build ID one of these ways:

- Steam mobile app / store page shows your library; the build ID is
  not shown there. Instead note the **manifest ID** DepotDownloader
  printed for depot 601152 (and the date) — that pins the exe exactly,
  which is what the census needs. SteamDB's depot page cross-checks it:
  https://steamdb.info/depot/601152/
- DLC owned: Steam app → Library → Devil May Cry 5 → DLC section.
  Send names only (e.g. Vergil, Deluxe Upgrade, Red Orbs), no keys.

### 6. Send back (metadata only)

- `dmc5-census.json` (attach the file or paste its contents)
- exe size + SHA-256 from step 4
- manifest ID for depot 601152 from the DepotDownloader output
- DLC names owned
- phone free storage (Settings → Storage; target ~40 GB later for
  game + generated code)

Do **not** send: `DevilMayCry5.exe`, any game file, password, Steam
Guard code, or the `account.config`/login token DepotDownloader saved.

## Route B (fallback): GameNative / Winlator full install

Only if Route A fails on your phone. This downloads the **full ~35 GB**
game, so it is the expensive path.

1. GameNative: sign in to Steam inside the app, install Devil May Cry 5.
   Game files land in external storage at
   `Android/data/app.gamenative/files/Steam/steamapps/common/Devil May Cry 5/`
   (actual path may vary by version/storage choice), with
   `appmanifest_601150.acf` in the sibling `steamapps/` folder —
   `buildid` inside it is the Steam build ID.
2. Winlator: install Windows Steam inside a container, install DMC5
   there; files live inside the container's `C:` drive under
   `Program Files (x86)/Steam/steamapps/`, not directly visible to
   Android file managers. Copy `DevilMayCry5.exe` and
   `appmanifest_601150.acf` to `D:` (Download folder) from the
   container file manager.
3. Then run the census in Termux exactly as in Route A step 4,
   pointing it at the copied exe.

Route B also proves whether the PC build runs under translation on
your Adreno 825 at all — useful evidence, but it is emulation, not
the static-recompilation path.

## What this unlocks

With the JSON + manifest ID + hash, the exact exe build is pinned
(milestone M1). Next census steps (instruction/AVX census, lifter dry
run) also run on the exe already on your phone in Termux — still no
PC and no game-file upload.

### Where this stands (2026-12-26)

✅ Done: the owner's full game files (exe + paks) are on the phone and
tracked by the runtime; census/pin verified. This document is now a
historical how-to. Remaining work is the Wwise gate and everything
after it in the status block above — no more metadata is needed.
