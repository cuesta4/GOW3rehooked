<p align="center"><img src="assets/logo.png" alt="GOW3rehooked" width="600"></p>

<p align="center"><i>“Your pawn has failed you, Gaia. Perhaps you should have chosen the other one!”</i></p>

---

![God of War III Rehooked title menu](assets/screenshots/title-menu.png)

GOW3rehooked runs God of War III Remastered on Windows and Linux PCs. Made by the developer of the original GOW3 build for shadPS4, with a focus on performance.

No game code or assets are included. You need your own copy of the game.

<p align="center">
  <br>
  <a href="https://github.com/cuesta4/GOW3rehooked/releases/latest">
    <img src="assets/download-button.svg" alt="Download latest release" width="286" height="58">
  </a>
  <br><br>
</p>

> [!IMPORTANT]
> GOW3rehooked is independent from shadPS4. Send questions and bug reports to [Issues](../../issues) here, not to the shadPS4 developers.

[Requirements](#requirements) | [Installation](#installation) | [Performance](#performance) | [Features](#features) | [Settings](#settings) | [Troubleshooting](#troubleshooting) | [Opening issues](#opening-issues) | [Credits](#credits) | [License](#license)

## Requirements

<p align="center"><img src="assets/minimum-requirements.png" alt="Minimum requirements: Intel Core 4th-gen (Haswell) or AMD Ryzen 1000 CPU, NVIDIA GeForce GTX 950 or AMD Radeon 5300 GPU, 16 GB RAM, 48 GB storage" width="80%"></p>

| Component | Requirement |
| --- | --- |
| OS | Windows 10/11 or Linux x86-64 |
| Intel CPU | 4th-gen Core (Haswell)+ (standard build) |
| AMD CPU | Ryzen 1000+ (standard build) |
| AMD GPU | Radeon RX 5300 (RDNA 1)+; Vega/Polaris experimental |
| AMD driver (Linux) | **Mesa RADV 26.2+** with `VK_KHR_maintenance5` |
| NVIDIA GPU | GeForce GTX 950+ |
| Intel GPU | UHD Graphics experimental; Arc/Xe untested |
| Memory | 16 GB RAM recommended |
| Game | God of War III Remastered, EU (`CUSA01715`) or US (`CUSA01623`), v1.02 |

Standard builds require x86-64-v3 (AVX2, BMI1/2, FMA, F16C, LZCNT, MOVBE); 6+ cores are recommended. The experimental AVX1 build targets older CPUs with the same GPU requirements. If you hit problems with it, [report an issue](#reporting-bugs).

The renderer requires Vulkan 1.3 (depth clip control, push descriptors, conditional rendering, sparse buffer residency, min/max sampler filtering) and uses shader objects when available. Experimental fallbacks cover older GPUs without these features (Vega/Polaris, Intel UHD; Arc/Xe untested, should work). Keep your drivers up to date.

## Installation

Use the AVX1 build only if your CPU doesn't meet the standard requirements.

### Windows

1. Download `GOW3rehooked-Windows-x86_64.zip` (standard) or `GOW3rehooked-Windows-x86_64-AVX1.zip` (AVX1) from [Releases](../../releases/latest).
2. Extract next to `eboot.bin`:

   ```text
   God of War III\
   ├── eboot.bin
   ├── sce_module\
   ├── sce_sys\
   ├── EXEC\ ...
   ├── gow3.exe
   ├── gow3_debug.cmd
   ├── licenses\
   └── _rehooked_\      shader recipes, upscaler libraries, controller diagrams
   ```

3. Run `gow3.exe`. The first few launches may show the [shader preparation screen](#shaders-prepared-in-advance).
4. Configure options under **Rehooked** in the title menu.

On startup, the game checks for updates. **Yes** installs the same CPU variant and restarts (the old exe is saved as `gow3.update.old`). **No** skips that release; delete `_rehooked_/settings/skipped-release.txt` to be prompted again.

### Linux

> [!IMPORTANT]
> AMD Radeon users must use **Mesa RADV 26.2 or newer**.

1. Download `GOW3rehooked-Linux-x86_64.zip` (standard) or `GOW3rehooked-Linux-x86_64-AVX1.zip` (AVX1) from [Releases](../../releases/latest).
2. Extract next to `eboot.bin` and run `./gow3.AppImage`.

On startup, the game offers updates for your CPU variant. **Yes** updates both AppImages and restarts (`gow3.AppImage.old` keeps the previous one). **No** skips that release; delete `_rehooked_/settings/skipped-release.txt` to be prompted again.

- Missing executable permissions: `chmod +x gow3*.AppImage`.
- No FUSE: `APPIMAGE_EXTRACT_AND_RUN=1 ./gow3.AppImage`.
- Diagnostics: `./gow3_debug.AppImage` (with the same prefix if needed).

**Building from source:** requires Clang, LLD, a C++23 stdlib (e.g. libstdc++ 14), CMake, Ninja, NASM, Vulkan headers 1.4.328+, `glslc`, shaderc, glslang, SPIRV-Tools, and libunwind (Ubuntu 24.04 packages are listed in [`.github/workflows/windows.yml`](.github/workflows/windows.yml)). Run `bash build-fast.sh --release`, then `build-fast/Linux/Release/bin/gow3 --game-dir /path/to/game` (add `--ivy-bridge` for AVX1).

### Important files

All user data and logs live in `_rehooked_/`:

| Path | Contents |
| --- | --- |
| `settings/config.cfg` | Rehooked settings (reset via [Tools](#tools)) |
| `saves/` | Saves and trophies |
| `shader_cache/` | Translated shaders and bundled recipes (grows as you play) |
| `textures/R_UI.PROMPTS.WAD` | Cache for [3D interaction prompts](#3d-interaction-prompts) |
| `textures/*.png` | Custom controller diagram images |
| `dlls/` | DLSS and FSR libraries |
| `screenshots/` | **F12** screenshots |
| `gow3.log` | Log (appends on every launch) |
| `GOW3-F9-<date>_<time>.zip` | F9 debug capture ([Reporting bugs](#reporting-bugs)) |
| `GOW3-glitch-<date>_<time>.zip` | Auto-captured glitch from a debug run |
| `GOW3-session-<date>_<time>.zip` | Debug session archive (written on normal exit) |
| `GOW3-crash-<date>_<time>.dmp` | Windows crash dump |

ZIPs over 24 MB are split into `.part1.zip`, `.part2.zip`, and so on.

**Manual update:** extract the new ZIP over the old files and overwrite. Settings, saves, and translated shaders are kept. **Uninstall:** delete `gow3.exe` and `gow3_debug.cmd` (or both AppImages) and `licenses`, plus `_rehooked_` if you don't want to keep your saves.

## Performance

Same scene on a Ryzen 5 5600 and RTX 3060. At 4K the GPU sets the limit; at 480p the CPU does.

<table>
  <tr>
    <td width="50%"><img src="assets/screenshots/performance-4k.png" alt="4K gameplay running at 150 FPS"></td>
    <td width="50%"><img src="assets/screenshots/performance-480p.png" alt="480p gameplay running at 403 FPS"></td>
  </tr>
  <tr>
    <td align="center">4K: 150 FPS, 6.5 ms</td>
    <td align="center">480p: 403 FPS, 2.6 ms</td>
  </tr>
</table>

## Features

### Resolution and frame rate

- Resolutions from 480p up to 5120x2880 (16:9) and 7680x2160 (32:9); PS4 original is 1080p.
- Frame rates: 30, 40, 60, 120, 144, 180, 240, or 480 FPS with deltatime.
- Aspect ratios: 16:9, 16:10, 21:9, 32:9, 4:3, and 5:4. Wider ratios show more of the scene while keeping menus and HUD (such as combo rating and Photo Mode) near the edges.

### Image quality

Besides the standard MSAA, anisotropic filtering, anti-aliasing, sharpening, scaling, and post-processing toggles in [Settings](#settings), the game supports two temporal upscalers:

- **DLSS** (NVIDIA RTX): renders the 3D scene below target resolution and reconstructs it; **DLAA** stays at target resolution.
- **FSR** (AMD Vulkan): on Windows, **Auto** selects FSR 4 on supported GPUs and FSR 3.1 elsewhere. Because AMD ships no Linux binary, the Linux build compiles in FSR 3.1.4 from [FidelityFX SDK v1.1.4](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v1.1.4). The active version is logged in `_rehooked_/gow3.log`.

Upscaler libraries ship in `_rehooked_/dlls`: `nvngx_dlss.dll` / `libnvidia-ngx-dlss.so` from the [DLSS SDK](https://github.com/NVIDIA/DLSS) (swap the file to try another version) and, on Windows, signed `amd_fidelityfx_upscaler_vk.dll` from [FSR SDK 2.4](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v2.4.0). If a library is missing, the upscaler turns off and falls back to your selected resolution and MSAA.

### Shaders prepared in advance

PS4 GPU shaders must be translated for your PC's GPU. Doing that during gameplay causes stutter.

**AOT** (default) translates them ahead of time behind a startup progress screen, split across up to four launches and cached on disk. The ZIP includes recipes for a full playthrough, prepared on the first launch ahead of the rest. On experimental fallbacks for older GPUs, this step also builds graphics pipelines (slower on weak GPUs). Some updates trigger a rebuild.

**JIT** translates shaders on first use. Under AOT it stays on as a fallback for anything missed, or it can run alone. Hold Esc, Circle (PlayStation), or B (other gamepads) on the preparation screen to skip it and restart once in JIT-only mode.

On GPUs with fast pipeline linking, new pipelines are built quickly during play and saved for the next AOT pass to optimize. See [Settings](#settings) for the toggles.

<p align="center"><img src="assets/screenshots/shader-preparation.png" alt="Shader preparation screen with a progress bar and a hold-to-skip prompt" width="80%"></p>

### Controls and Extras

Play with a gamepad or keyboard and mouse. Open **Options → Controls → Remap Controls** to rebind inputs. [**Tools**](#tools), **Cheats and Patches**, and **Help** open directly from **Options**.

- **Controls:** remap gamepad buttons (including Xbox Guide and PlayStation PS) and keyboard/mouse. **Single Button Dodge** dodges in your move direction (or backward at rest) instead of flicking the right stick, and can share a button such as R3. **Photo Mode** is bindable. **Keep Mouse Cursor Hidden** hides the cursor even while moving.
- **Cheats and Patches:** off by default; changes apply immediately and save automatically.
- **Help:** describes each Rehooked setting, control, and tool.
- **Menu navigation:** W/↑, S/↓, Page Up/Down (switch tabs), Enter/Space (confirm), Esc (back). The D-pad also navigates Controls and save lists. Button prompts match DualShock 3/4 and DualSense, or Xbox for other controllers.
- **Vibration and background:** **Options → Game Settings → Vibration** (0%-100%, default 100%) and **Controller in Background**; **Options → Audio → Silence on Background**.

| Cheat | Effect |
| --- | --- |
| Infinite Health | Full health |
| Infinite Magic | Full magic meter |
| Infinite Item Meter | Bow of Apollo, Head of Helios, and Boots of Hermes never deplete |
| Infinite Rage of Sparta | Full Rage of Sparta meter |
| Max Red Orbs | Max red orbs for all upgrades |
| Infinite Double Jumps | Unlimited air jumps |
| Unlock Chaos Difficulty | Unlocks Chaos in New Game without beating the game |
| Automatic QTE | Auto-completes presses, mash, holds, and stick rotations |
| Balanced Rage of Sparta | Blade of Olympus damage goes from 1.0x-1.8x to 2.4x-3.2x, by your highest weapon level |
| Damage Dealt | Damage enemies take: 1/4x to 10x |
| Damage Taken | Damage Kratos takes: 1/4x to 10x |
| Cut Blade Combos | Cut Content: unused Blade of Olympus strings on Square and Triangle, and flurries when held |
| Cut Blade Specials | Cut Content: L1 guard with four unused specials, and a bolt of energy on R2 |
| Combo Blast | Cut Content: R1 spends 10 or more hits in a blast around Kratos |

Cheats and patches credits: **SpartanPort**, **Celogamez**, and **MayankS-Code**.

<table>
  <tr>
    <td width="33%"><img src="assets/screenshots/controls.png" alt="Controls tab with Xbox-style gamepad prompts and keyboard and mouse bindings"></td>
    <td width="33%"><img src="assets/screenshots/cheats-patches.png" alt="Cheats & Patches tab with the cheats and their descriptions"></td>
    <td width="33%"><img src="assets/screenshots/help.png" alt="Help tab explaining the Resolution setting"></td>
  </tr>
  <tr>
    <td align="center">Controls</td>
    <td align="center">Cheats and Patches</td>
    <td align="center">Help</td>
  </tr>
</table>

#### 3D interaction prompts

Under **Options → Controls → Remap Controls**, **Controller Prompts** lets you pick **AUTO** (default, switches to the device you're using), **PLAYSTATION**, **XBOX**, or **PC** (shows your bound keys and mouse buttons). It also controls the hints in Rehooked's menus and generates prompts from your game files on first launch.

You can replace the controller diagram images in `_rehooked_/textures/` with your own transparent PNGs (loaded at launch, resized to fit):

| File | Used for |
| --- | --- |
| `keyboard.png` | Keyboard/mouse, or forced PC |
| `xbox_one.png` | Xbox One |
| `xbox_series.png` | Xbox 360, Xbox Series, generic gamepads, or forced Xbox |
| `dualsense.png` | DualSense, or forced PlayStation |
| `switch_pro.png` | Switch Pro in AUTO (keeps Xbox button icons) |

In **AUTO**, DualShock controllers keep the game's original diagram. Either Xbox PNG covers both models, and missing images fall back to the original.

#### Tools

| Option | What it does |
| --- | --- |
| Compile shaders | **Schedule compilation** runs an AOT pass on next launch, even if your mode is JIT. |
| Import saves | **Choose source** imports saves from shadPS4 or SpartanPort (open **Options** from the title menu). |
| Reset settings | **Reset to defaults** restarts with default Rehooked settings, including vibration, cheats, and patches. Saves are kept. |
| Compress game files | Windows NTFS only. **Compress or restore** shrinks the game folder (~10 GB saved) with Windows file compression, leaving `_rehooked_` untouched, or restores it. Replaced files (such as updates) stay uncompressed until run again. |

### Trophies

All 35 trophies unlock with notifications. View them under **Treasures → Trophies**.

### Screenshots

**F12** saves a PNG screenshot (menus included) to `_rehooked_/screenshots`. With HDR10 on, screenshots are saved in SDR.

### Menus and saves

- **Continue** appears above New Game once a save exists and loads the latest.
- Manual save slots are increased from 32 to **64**, with duplicate, delete, and **Open Save Folder**.
- First launch offers to import saves from **shadPS4** or **SpartanPort** (US `CUSA01623` / EU `CUSA01715`); later use **Options → Tools → Import saves**. If auto-search misses them, extract any ZIP, select the `CUSA…` folder, its parent, or a slot inside, and pick the matching source. SpartanPort pairs each slot with a `<slot>.sce_sys` folder.
- Importing a different autosave backs up the old one as `AUTOSAVE - OLD` (with a numbered suffix if needed). Other conflicting slot names are skipped; check `Save import:` in `_rehooked_/gow3.log`.
- Rehooked menus, save/load dialogs, and startup screens follow the game's text language (set in game **Options**).
- Opening logos, videos, and cutscenes can be skipped with Cross.

<table>
  <tr>
    <td width="50%"><img src="assets/screenshots/load-game.png" alt="Load Game screen with thumbnails, details of the selected save and the Open Save Folder prompt"></td>
    <td width="50%"><img src="assets/screenshots/save-game.png" alt="Save Game screen with Create a New Save selected"></td>
  </tr>
  <tr>
    <td align="center">Load Game</td>
    <td align="center">Save Game</td>
  </tr>
</table>

## Settings

Defaults are in **bold**. Display, Rendering, Effects, and Other live under **Rehooked** in the title menu; changes that aren't immediate prompt a restart when you leave the menu.

### Display

| Option | Choices | Notes |
| --- | --- | --- |
| Display Mode | Windowed, **Borderless**, Exclusive | Windowed opens maximized and resizable. Borderless uses desktop resolution and refresh rate. Exclusive picks the closest mode holding the game resolution (up to desktop) and closest refresh to your FPS (highest with VRR). |
| HDR10 | **Off**, On | Maps SDR to HDR10 using Windows' reported brightness; requires HDR enabled for the display. |
| Paper White | **Auto** (Windows), 80-500 nits | Game white level in HDR10. Auto follows Windows' SDR content brightness. Higher brightens the image without exceeding peak. |
| Frame Rate | 30, 40, **60**, 120, 144, 180, 240, 480 FPS | Uses deltatime. Higher targets need more CPU and GPU power. |
| VRR | **Off**, On | G-SYNC/FreeSync in full screen; the display runs at max refresh and tracks game FPS. |
| VSync | **FIFO**, Mailbox, Off | FIFO waits (no tearing, most lag). Mailbox waits (less lag, more GPU work; runs Exclusive as borderless on Windows). Off doesn't wait (least lag, may tear). Unsupported modes fall back to FIFO. |
| NVIDIA Reflex | **Off**, On | Lowers input lag when GPU-limited, at a small FPS/pacing cost. Requires a Reflex-capable NVIDIA GPU and driver. |

On Windows, HDR10 reads peak brightness from the Windows HDR Calibration profile if present, else the display's reported peak. On Linux (or with `hdr_auto=false` in `config.cfg`), it uses `hdr_paper_white` (80-500 nits, default 200) and `hdr_peak` (400-10,000 nits, default 1000). A non-Auto Paper White keeps the reported peak and sets `hdr_auto_paper_white=false`.

### Rendering

| Option | Choices | Notes |
| --- | --- | --- |
| Aspect Ratio | **16:9**, 16:10, 21:9, 32:9, 4:3, 5:4 | Picture shape. |
| Resolution | 16:9: 1280x720, 1600x900, **1920x1080**, 2560x1440, 3840x2160 [...]<br>16:10: 1440x900, 1680x1050, 1920x1200, 2560x1600 [...]<br>21:9: 2560x1080, 3440x1440, 3840x1600 [...]<br>32:9: 3840x1080, 5120x1440 [...]<br>4:3: 1024x768, 1600x1200 [...]<br>5:4: 1280x1024 [...] | Output resolution (1080p original). With an upscaler, the 3D scene renders below this and scales up. |
| Upscaler | **Off**, DLSS, FSR | Replaces MSAA and Anti-Aliasing with DLSS or FSR (see [Image quality](#image-quality)). |
| MSAA | Off, **2x**, 4x | Without upscaler. 2x is original; 4x is smoother but heavier on GPU and VRAM. |
| Anti-Aliasing | **Off**, CMAA2, Fast Adaptive AA, SMAA, SMAA + FAAA | Without upscaler. SMAA runs on the 3D scene before transparencies and HUD; CMAA2 and FAAA run on the finished image before scaling. |
| Quality Mode | DLSS: DLAA, **Quality**, Balanced, Performance, Ultra Performance<br>FSR: Native AA, **Quality**, Balanced, Performance, Ultra Performance | With upscaler (replaces MSAA). DLAA/Native AA keep target resolution; the rest render each axis at ~67%, 58%, 50%, or 33%. |
| Preset | DLSS: Default, E (CNN), J, K, L, **M** | Immediate (replaces Anti-Aliasing). M and L are newest and most stable, but heavy on RTX 20/30. K is lighter (may show a faint grid in dark areas). E is oldest and lightest. |
| Version | FSR: **Auto**, then SDK-offered versions | Immediate (replaces Anti-Aliasing). Auto picks the best for your GPU. |
| Sharpening | **Off**, 25%, 40%, 55%, 70%, 85%, 100% | Immediate, with or without upscaler. Sharpens the 3D scene only (without an upscaler, skips transparent effects too). High values can add noise or halos. |
| Texture Filtering | **Trilinear**, 4x, 8x, 16x | Trilinear is original; anisotropic sharpens angled textures at low GPU cost. |
| Scaler | **Bilinear**, FSR 1 / Lanczos 2 | Used when game resolution differs from your display. Bilinear is fastest; FSR 1 (upscale) / Lanczos 2 (downscale) keeps more detail. |

### Effects

Immediate.

| Option | Choices | Notes |
| --- | --- | --- |
| Motion Blur | **On**, Off | Camera-turn blur. Off is sharper and slightly faster. |
| Depth of Field | **On**, Off | Cutscene/close-up blur. Off is sharper and slightly faster. |
| Bloom | **On**, Off | Glow on bright areas (stays on in menus for text legibility). Off is slightly faster. |
| Lighter Particles | **On**, Off | Half-res particles to save GPU; can look softer (especially with DLSS/FSR). Config key: `lighter_particles` (`true`/`false`). |

### Other

| Option | Choices | Notes |
| --- | --- | --- |
| Skip Opening Logos | **Off**, On | Skips opening logos. |
| Skip Videos with X | Off, **On** | Skips cutscenes with Cross, A, or the equivalent key. |
| Shader Mechanism | JIT, **AOT** | AOT prepares shaders beforehand (JIT covers misses; hold Esc/Circle to skip). JIT compiles on first use (can stutter). |
| Shader Recompilation | Sync, **Async** | Runtime compilation: Async avoids stutter (objects may pop in late); Sync avoids pop-in (possible hitch). |
| Lazy AOT | Off, **On** | On splits game shaders across 4 launches; Off prepares all at once. EBOOT shaders and packaged recipes always prepare in full. |

### Game Settings and Audio

Inside the game's **Options** menu; immediate.

| Option | Choices | Notes |
| --- | --- | --- |
| Game Settings → Vibration | 0%-**100%** | Controller rumble strength. |
| Game Settings → Controller in Background | **No**, Yes | Keep controller active when unfocused. |
| Audio → Silence on Background | **No**, Yes | Mute when unfocused. |

<table>
  <tr>
    <td width="33%"><img src="assets/screenshots/settings-display.png" alt="Display settings page"></td>
    <td width="33%"><img src="assets/screenshots/settings-graphics.png" alt="Graphics settings page"></td>
    <td width="33%"><img src="assets/screenshots/settings-other.png" alt="Other settings page"></td>
  </tr>
  <tr>
    <td align="center">Display</td>
    <td align="center">Graphics</td>
    <td align="center">Other</td>
  </tr>
</table>

## Troubleshooting

- **“EBOOT.BIN NOT FOUND”**: place `gow3.exe` or `gow3.AppImage` next to `eboot.bin`.
- **“YOUR GAME IS COMPRESSED”**: extract the packaged game first.
- **“YOUR GAME IS NOT VERSION 1.02”**: install update 1.02, or check that it's EU (`CUSA01715`) or US (`CUSA01623`).
- **Crash before title menu**: the next launch offers to reset your settings. Choose **Yes** if a recent change caused it.
- **Manual reset**: **Options → Tools → Reset settings**, or delete `_rehooked_/settings/config.cfg`.
- **Windows Security `Trojan:Win32/Wacatac.B!ml`**: false positive on v0.1.5-v0.2.1 small launchers. Update to the latest release.

## Opening issues

Search [open and closed issues](../../issues?q=is%3Aissue) first. If an older report predates current diagnostics, reproduce it on the [latest release](../../releases/latest) and add your files to that issue.

Use the **Bug or feature request** form and pick **Bug** or **Feature request**. For feature requests, explain what's missing and how it should work. Issues that skip these instructions (including bugs without required diagnostics) are closed without review.

### Reporting bugs

1. Reproduce on the [latest release](../../releases/latest) using `gow3_debug.cmd` (`gow3.exe --debug`) on Windows or `gow3_debug.AppImage` on Linux (runs slower).
2. For visual bugs, press **F9** while the bug is visible and wait for **DEBUG DUMP SAVED** in the bottom-left. Quit normally if still running so the session ZIP is written.
3. Attach `_rehooked_/gow3.log` and the matching files from that run:

   | What happened | Attach |
   | --- | --- |
   | Normal exit | `GOW3-session-<date>_<time>.zip` |
   | Pressed F9 | `GOW3-F9-<date>_<time>.zip` |
   | Auto-captured glitch | Any `GOW3-glitch-<date>_<time>.zip` |
   | Windows crash | Zip `GOW3-crash-<date>_<time>.dmp` before uploading (>25 MB: link in **Anything else**) |

   Include all `.part1.zip`, `.part2.zip`, etc. if split. If a file wasn't generated, explain in **Describe it** and attach what exists (a crash can prevent the session ZIP).

4. Fill in exact **GOW3rehooked version**, **Describe it** (what, where, steps, expected), and **System and settings** (CPU, GPU, driver, OS, changed settings). A save from `_rehooked_/saves` just before the bug helps.

In debug mode, **F2** freezes the game, **→** steps one frame, and **F2** resumes. If asked for a deeper capture (slower), pass `--debug=2`:

```powershell
& "C:\your\game\path\gow3_debug.cmd" --debug=2
```

```sh
./gow3_debug.AppImage --debug=2
```

## Credits

- [shadPS4](https://github.com/shadps4-emu/shadPS4) team: PS4 kernel, system library, and loader base.
- kvicken: original resolution patches (extended here).
- [StunnaStream](https://github.com/StunnaStream): logo, minimum requirements graphics, and [Controller Display illustrations](https://github.com/cuesta4/GOW3rehooked/issues/182).
- [LanternEngine](https://github.com/Awakenchan/LanternEngine): DLSS reference implementation.
- Third-party components: [SDL3](https://github.com/libsdl-org/SDL), [Dear ImGui](https://github.com/ocornut/imgui), [FFmpeg](https://ffmpeg.org), [NVIDIA DLSS](https://github.com/NVIDIA/DLSS), [AMD FSR SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v2.4.0), [AMD FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v1.1.4) (FSR 3.1 on Linux), [AMD FidelityFX Super Resolution 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR), [Intel CMAA2](https://github.com/GameTechDev/CMAA2), [Fast Adaptive AA](https://github.com/grebord/Fast-Adaptive-AA), [shaderc](https://github.com/google/shaderc) with [glslang](https://github.com/KhronosGroup/glslang) and [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools), [Zydis](https://github.com/zyantific/zydis), [Xbyak](https://github.com/herumi/xbyak), [xxHash](https://github.com/Cyan4973/xxHash), [Zstandard](https://github.com/facebook/zstd), [fmt](https://github.com/fmtlib/fmt), [magic_enum](https://github.com/Neargye/magic_enum), [stb](https://github.com/nothings/stb), [LibAtrac9](https://github.com/Thealexbarney/LibAtrac9), and the [Cinzel](https://github.com/NDISCOVER/Cinzel) typeface.

## License

GPLv2 or later. Third-party components keep their own licenses in [`licenses/`](licenses) (shipped in the release ZIP with notices in `THIRD-PARTY-NOTICES.txt`). The upscaler binaries in `_rehooked_/dlls` are unmodified NVIDIA/AMD files under their own licenses (`NVIDIA-DLSS-SDK.txt`, `AMD-FSR-SDK-binaries.txt` on Windows), not GPL.

God of War is a trademark of Sony Interactive Entertainment. Not affiliated with or endorsed by Sony Interactive Entertainment or Santa Monica Studio.

Provided as is, without warranty. No roadmap, no commitment to fix bugs, add features, or release updates.
