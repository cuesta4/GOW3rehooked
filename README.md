<p align="center"><img src="assets/logo.png" alt="GOW3rehooked" width="600"></p>

<p align="center"><i>“Your pawn has failed you, Gaia. Perhaps you should have chosen the other one!”</i></p>

---

![God of War III Rehooked title menu](assets/screenshots/title-menu.png)

GOW3rehooked lets you play God of War III Remastered on Windows and Linux PCs. The same developer who created the original GOW3 build for shadPS4 made it with a lot of love, care and obsession for performance.

No game code or assets are included. You need your own copy of the game.

<p align="center">
  <br>
  <a href="https://github.com/cuesta4/GOW3rehooked/releases/latest">
    <img src="assets/download-button.svg" alt="Download latest release" width="286" height="58">
  </a>
  <br><br>
</p>

> [!IMPORTANT]
> GOW3rehooked is independent from shadPS4. Please don't take questions or bug reports about it to the shadPS4 developers. Use the [Issues](../../issues) page of this repository.

<br>

[Requirements](#requirements) | [Installation](#installation) | [Performance](#performance) | [Features](#features) | [Settings](#settings) | [Troubleshooting](#troubleshooting) | [Opening issues](#opening-issues) | [Credits](#credits) | [License](#license)

<br>

## Requirements

<p align="center"><img src="assets/minimum-requirements.png" alt="Minimum requirements: Intel Core 4th-gen (Haswell) or AMD Ryzen 1000 CPU, NVIDIA GeForce GTX 950 or AMD Radeon 5300 GPU, 16 GB RAM, 48 GB storage" width="80%"></p>

| Component | Requirement |
| --- | --- |
| Operating system | Windows 10 or 11, or Linux x86-64 |
| Intel CPU | 4th-generation Core (Haswell) or newer for the standard build. |
| AMD CPU | Ryzen 1000 or newer for the standard build. |
| AMD GPU | Radeon RX 5300 (RDNA 1) or newer. Vega and Polaris: experimental. |
| NVIDIA GPU | GeForce GTX 950 or newer. |
| Intel GPU | UHD Graphics: experimental. Arc and Xe: untested. |
| Memory | 16 GB of RAM recommended |
| Game | God of War III Remastered, European (CUSA01715) or American (CUSA01623) release, updated to version 1.02 |

The standard build requires an x86-64-v3 CPU (including AVX2, BMI1/2, FMA, F16C, LZCNT and MOVBE). Six cores or more are recommended.

The experimental AVX1 build may work on some CPUs older than 4th-generation Intel Core or AMD Ryzen 1000. The same GPU requirements apply. Feel free to [report any issues](#reporting-bugs).

The renderer requires Vulkan 1.3 with depth clip control, push descriptors, conditional rendering, sparse buffer residency and min/max sampler filtering, and uses shader objects where the driver has them. Experimental fallbacks support older GPUs without them (AMD Vega/Polaris, Intel UHD Graphics; Arc/Xe untested, but should also work). Please update to the latest drivers. On Linux, Radeon also needs `VK_KHR_maintenance5`.

## Installation

Only use the AVX1 build if your CPU doesn't meet the requirements for the standard build.

### Windows

1. Download `GOW3rehooked-Windows-x86_64.zip` (standard) or `GOW3rehooked-Windows-x86_64-AVX1.zip` (AVX1) from the [Releases](../../releases/latest) page.
2. Extract the ZIP into the game folder, next to `eboot.bin`:

   ```text
   God of War III\
   ├── eboot.bin
   ├── sce_module\
   ├── sce_sys\
   ├── EXEC\ ...
   ├── gow3.exe
   ├── gow3_debug.cmd
   ├── licenses\
   └── _rehooked_\      shader recipes, upscaler libraries and Controller Display images
   ```

3. Run `gow3.exe`. The first few launches may show the [shader preparation screen](#shaders-prepared-in-advance).
4. Choose your settings under Rehooked in the title menu.

Windows releases check for updates at startup. Choose **Yes** to install the same CPU variant and reopen the game, or **No** to skip that release. To see the offer again, delete `_rehooked_/settings/skipped-release.txt`. The previous `gow3.exe` is kept as `gow3.update.old`.

### Linux

1. Download `GOW3rehooked-Linux-x86_64.zip` (standard) or `GOW3rehooked-Linux-x86_64-AVX1.zip` (AVX1) from the [Releases](../../releases/latest) page.
2. Extract the ZIP into the game folder, next to `eboot.bin`.
3. Run `./gow3.AppImage`.

On startup, release AppImages offer to install the latest version for your CPU variant. Choose **Yes** to update both AppImages and restart, or **No** to skip that release. The previous game AppImage is kept as `gow3.AppImage.old`. To see a skipped release again, delete `_rehooked_/settings/skipped-release.txt` from the game folder.

If your extractor dropped the executable bits, run `chmod +x gow3*.AppImage`. On systems without FUSE, run `APPIMAGE_EXTRACT_AND_RUN=1 ./gow3.AppImage`. For [diagnostics](#reporting-bugs), use `./gow3_debug.AppImage` with the same prefix if needed.

For a source build, use Clang and LLD, a C++23 standard library such as libstdc++ 14, CMake, Ninja, NASM, Vulkan headers 1.4.328 or newer, `glslc`, shaderc, glslang, SPIRV-Tools, and libunwind. The [workflow](.github/workflows/windows.yml) lists the Ubuntu 24.04 packages. Run `bash build-fast.sh --release`, then `build-fast/Linux/Release/bin/gow3 --game-dir /path/to/game`. Add `--ivy-bridge` to build for AVX1.

### Important files

The game stores its settings, saves and diagnostics in `_rehooked_`:

| Path | Contents |
| --- | --- |
| `settings/config.cfg` | Your Rehooked settings. See [Tools](#tools) for the in-game reset. |
| `saves/` | Your saves and trophies |
| `shader_cache/` | Translated shaders, and the shader recipes from the ZIP, which grow as you play |
| `textures/R_UI.PROMPTS.WAD` | Cache for the [3D interaction prompts](#3d-interaction-prompts) |
| `textures/*.png` | The [Controller Display](#3d-interaction-prompts) illustrations |
| `dlls/` | The DLSS and FSR libraries, see [Image quality](#image-quality) |
| `gow3.log` | A log, which grows with every launch |
| `GOW3-F9-<date>_<time>.zip` | One F9 press in a debug launcher run, see [Reporting bugs](#reporting-bugs) |
| `GOW3-glitch-<date>_<time>.zip` | A glitch the debug launcher collected by itself |
| `GOW3-session-<date>_<time>.zip` | Diagnostics of a debug launcher run, written when the game closes normally |
| `GOW3-crash-<date>_<time>.dmp` | Windows crash dump, see [Reporting bugs](#reporting-bugs) |

A ZIP larger than 24 MB is split into `.part1.zip`, `.part2.zip` and so on.

To update, extract the new ZIP over the old files and let it replace them. Your settings, saves and translated shaders are not in the ZIP and stay as they are. To uninstall, delete `gow3.exe` and `gow3_debug.cmd` (or the two AppImages) and `licenses`, and `_rehooked_` as well if you don't want to keep your saves.

## Performance

Performance is the main goal of the project. Both screenshots show the same scene on a Ryzen 5 5600 with an RTX 3060. At 4K the graphics card sets the frame rate. At 480p it no longer does, so the second number shows what the processor can deliver.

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

The game can render at resolutions from 480p up to 5120x2880, with 1080p as the PS4 original. The higher, the heavier. The frame rate can be 30, 40, 60, 120, 240 or 480 FPS, with deltatime.

The game supports 16:9, 16:10, 21:9, 32:9, 4:3 and 5:4. Wider screens show more of the scene. On ultrawide, menus and HUD elements such as the combo rating and the Photo Mode HUD stay near the screen edges.

### Image quality

The game's default is 2x MSAA and trilinear texture filtering. You can go up to 4x MSAA or turn it off for better performance. For textures, you can use 4x to 16x anisotropic filtering in place of the original trilinear.

From the title menu, open **Rehooked → Rendering → Anti-Aliasing** to choose SMAA for the 3D scene, CMAA2 or Fast Adaptive AA for the finished image, or SMAA + FAAA to apply both SMAA and Fast Adaptive AA.

**Rendering → Upscaler** replaces MSAA and Anti-Aliasing with a temporal upscaler, and those two rows then show its **Quality Mode** and its **Preset** (DLSS) or **Version** (FSR):

- **DLSS** (NVIDIA RTX) renders the 3D scene below the selected resolution and reconstructs it up to it; its **DLAA** mode stays at the selected resolution.
- **FSR** uses AMD's Vulkan upscaler. On Windows, with Version on Auto, the SDK picks FSR 4 on supported hardware and FSR 3.1 elsewhere. AMD ships no Linux library, so the Linux build has FSR 3.1.4 compiled in from the [FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v1.1.4) source. Check `_rehooked_/gow3.log` for the active version.

The releases ship the upscaler libraries in `_rehooked_/dlls`: NVIDIA's DLSS library from the [DLSS SDK](https://github.com/NVIDIA/DLSS) (`nvngx_dlss.dll` on Windows, `libnvidia-ngx-dlss.so` on Linux) and, on Windows, AMD's signed `amd_fidelityfx_upscaler_vk.dll` from the [FSR SDK 2.4](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v2.4.0). To try another DLSS version, replace the file there. Without its library, an upscaler turns off and the game keeps the selected resolution and MSAA setting.

**Rehooked → Effects** toggles **Motion Blur**, **Depth of Field**, and **Bloom**. All three are on by default and changes apply immediately. Bloom stays on in the game's menus to keep text legible.

When the game's resolution and your monitor's differ, the image needs to be resized. You can use bilinear scaling (faster) or FSR 1 to enlarge and Lanczos 2 to shrink (better).

### Shaders prepared in advance

A shader is a small program the graphics card runs to draw a surface or an effect. The game's shaders were written for the PS4's GPU, so each one has to be translated before your graphics card can run it. Emulators usually translate a shader the first time the game needs it, in the middle of gameplay, and that pause is the familiar shader stutter.

GOW3rehooked translates the game's shaders before gameplay instead, behind a progress screen at startup. This mode is called AOT (ahead of time) and is the default. The work is spread over up to four launches, so the first one isn't a long wait, and the results are saved for the next launches. The ZIP brings recipes for every shader variant met in a complete playthrough, and the first launch prepares all of them before the rest. On the experimental fallbacks for older GPUs, the same screen also prepares the graphics pipelines, a longer step on weak GPUs.

After some updates, you'll see the preparation screen again while the game rebuilds its shader cache.

JIT (just in time) translates a shader when the game first needs it. With AOT it stays active as a safety net for any shader the preparation didn't catch, so nothing goes missing. It can also be used alone, with no preparation screen. Holding Esc, Circle (PlayStation controllers) or B (other gamepads) on the preparation screen skips it, and the game then restarts once with JIT alone.

On GPUs that support fast pipeline linking, the renderer builds new graphics pipelines quickly during play. It records the pipelines it encounters so that the next AOT preparation after restarting can optimize them.

Both modes are described under [Settings](#settings).

<p align="center"><img src="assets/screenshots/shader-preparation.png" alt="Shader preparation screen with a progress bar and a hold-to-skip prompt" width="80%"></p>

### Controls and Extras

You can play with a gamepad or with keyboard and mouse. From the title menu or during play, open **Options → Controls → Remap Controls** to change bindings. **Tools**, **Cheats and Patches**, and **Help** open directly from **Options**.

- [**Tools**](#tools) schedules shader compilation, imports saves and restores the default Rehooked settings.
- **Controls** remaps the gamepad and the keyboard and mouse. **Single Button Dodge** adds a Dodge action: press it while moving to evade in that direction, or at rest to evade backward, instead of flicking the right stick. It can share a button or key with another action, such as R3. **Photo Mode** can be mapped to any button or key. **Keep Mouse Cursor Hidden** hides the cursor in the game window even while the mouse moves.
- **Cheats and Patches** holds cheats. They apply as soon as you change them and stay as you left them for the next launch.
- **Help** explains each Rehooked setting.

You can also bind the Xbox Guide button or the PlayStation PS button.

Press **W** or **↑** to move up and **S** or **↓** to move down. Use **Page Up** and **Page Down** to switch tabs, **Enter** or **Space** to confirm, and **Esc** to go back. You can also use the D-pad to move through the Controls and save lists.

The added screens show PlayStation symbols for a DualShock 3, DualShock 4 or DualSense, and Xbox-style buttons for other gamepads.

Open **Options → Game Settings → Vibration** to adjust the controller's vibration with the game's slider, from 0% (off) to 100% (default). Turn on **Options → Audio → Silence on Background** to mute the game while its window is in the background.

| Option | What it does |
| --- | --- |
| Infinite Health | Kratos's health stays full. |
| Infinite Magic | The magic meter stays full. |
| Infinite Item Meter | The item meter stays full: the Bow of Apollo, the Head of Helios and the Boots of Hermes never run dry. |
| Infinite Rage of Sparta | The Rage of Sparta meter stays full. |
| Max Red Orbs | Red orbs stay at the maximum, so every upgrade can be bought. |
| Infinite Double Jumps | Kratos can jump again in the air as many times as you like. |
| Unlock Chaos Difficulty | Chaos can be chosen in New Game without finishing the game first. |
| Automatic QTE | Quick-time prompts answer themselves: single presses, repeated presses, holds and stick rotations. |

Cheats are off by default.

Thanks to the people involved in developing, researching and porting these cheats and patches: **SpartanPort**, **Celogamez** and **MayankS-Code**.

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

In **Options → Controls → Remap Controls**, **Controller Prompts** defaults to **AUTO**, which switches prompts as you play. Choose **PLAYSTATION**, **XBOX** or **PC** to always show that style. The PC prompts show your assigned keys and mouse buttons. The setting also applies to Rehooked's menu hints and is saved for the next launch.

Rehooked builds the new prompts from your game files on first launch.

**Controller Display** follows the same saved setting. In **AUTO**, using a different device switches the buttons and center illustration together, even while the screen is open. The ZIP includes these illustrations in `_rehooked_/textures/`, and you can replace any of them with your own transparent PNG. Rehooked fits each one into the original frame.

| File | Used for |
| --- | --- |
| `keyboard.png` | Keyboard and mouse, or forced PC |
| `xbox_one.png` | Xbox One |
| `xbox_series.png` | Xbox 360, Xbox Series, generic gamepads, or forced Xbox |
| `dualsense.png` | DualSense, or forced PlayStation |
| `switch_pro.png` | Switch Pro in Auto mode. Button prompts still use the Xbox layout. |

In Auto, DualShock controllers keep the original illustration. Either Xbox image can cover both variants. If no matching image loads, the game uses the original. PNG files are read at launch.

#### Tools

| Option | What it does |
| --- | --- |
| Compile shaders | Choose **Schedule compilation** to start an AOT shader preparation pass on the next launch, including when your saved shader mode is JIT. |
| Import saves | Choose **Choose source** to import saves from shadPS4 or SpartanPort. Open the overlay through **Options** on the title menu to use this feature. |
| Free up space | Reclaim storage by replacing verified bonus videos. Available from the title menu. |
| Reset settings | Choose **Reset to defaults** and confirm to restart with the default Rehooked settings, including vibration, cheats and patches. You can resume from your existing saves. |

### ZAR game archives

Choose **Options → Tools → Compress to ZAR** from the title screen of an unpacked game. Pick a new file on a volume with room for the original data plus 1% and 1 MiB. The operation verifies the output and keeps the source installation. Saves, settings, executables and port caches are separate. Keep a backup before reclaiming the space occupied by the source.

Start the game with `gow3.exe --game-dir "D:\Games\game.zar"` on Windows or `gow3 --game-dir /games/game.zar` on Linux. A game directory containing `game.zar` is also recognized when it has no loose `eboot.bin`. An explicit archive path takes priority over a loose game. The parent directory of the archive is the home of `_rehooked_/` and local settings. Use a dedicated directory per game. When moving an archive to a new directory, bring the port files and saves separately.

The runtime reads compressed blocks on demand. It uses JIT shaders for this session because the offline AOT scanner requires memory-mapped loose game files. Generated controller prompt resources and normal caches can still occupy disk space. Use a trusted, verified local archive.

### Bonus video cleanup

Choose **Options → Tools → Free up space** from the title screen to permanently replace the 18 original CUSA01623 bonus streams with short black H.264 videos. Campaign playback and saves are preserved. **Treasures → Videos** becomes unavailable, including campaign replays in the gallery.

For an unpacked installation, the tool reads roughly 16 GB of original video data in `EXEC/CINEMATICS`. It verifies the size and SHA-256 of each original before replacing any file. It stages the whole batch and attempts to restore prior replacements if a write fails. An interruption can leave temporary originals ending in `.tmp.original`. Reopen the tool to verify those originals and finish cleanup. To restore the gallery, copy the original bonus streams back and relaunch.

For a mounted ZAR, the tool verifies the archive and bonus streams, then verifies a rewritten sibling archive before switching to it. This needs temporary disk space. Open readers can keep the previous archive's disk space occupied until they close. Keep a separate original archive to restore the gallery.

### Trophies

The game's 35 trophies unlock as you play, each with a notification. From the title menu, open **Treasures → Trophies** to see which ones you have.

### Menus and saves

Continue appears above New Game once you have a save and directly loads the latest. The game originally has 32 manual save slots. GOW3rehooked raises that to 64. The save and load screens let you duplicate or delete saves. Open Save Folder opens the selected save in your file manager.

On first launch, GOW3rehooked offers to import existing saves from **shadPS4** or **SpartanPort**. It recognizes both American (`CUSA01623`) and European (`CUSA01715`) save folders. To import later, choose **Options → Tools → Import saves** from the title menu.

If the automatic search doesn't find your saves, extract any ZIP you have and choose the `CUSA…` folder, its parent, or a save slot directly inside it. Select the source that made the saves. SpartanPort exports pair each slot with a `<slot>.sce_sys` folder.

If you import a different autosave, the previous one is kept as `AUTOSAVE - OLD` with a numbered suffix if needed. Other saves with the same slot name are skipped. Look for `Save import:` in `_rehooked_/gow3.log` for rejection reasons.

The Rehooked menus, save and load dialogs, and startup screens follow the game's text language. Set it in the game's Options menu.

The opening logos can be skipped, and so can any video or cutscene, by pressing Cross.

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

Defaults are in bold.

### Discord

Open **Rehooked → Discord** to change what the Discord desktop app shows while you play. Changes apply immediately. Existing preferences are preserved. Discord's activity privacy settings control who sees your activity.

| Setting | Values | Description |
| --- | --- | --- |
| Discord RPC | **On**, Off | Show God of War III Remastered and the current area in the game's text language. |
| Area Image | On, **Off** | Show the area as the large image and the game icon as the small image. Without an area, or with this option off, show only the game icon. |
| Total Play Time | **On**, Off | Use the active save time as the starting value of the Discord timer. Off shows the current session. |
| Difficulty | On, **Off** | Show the localized difficulty when available from the active save. |

Area detection uses scene and music loads and can change early or late during transitions. Missing translations fall back to English. The Discord timer runs continuously. In the main menu or without a valid save time it shows the current session.

Discord uses registered application assets `icon0` and `savept01` through `savept30`. Each scene selects a representative save point. A matching save image can refine the choice in areas with multiple points. The game never uploads local icons, screenshots or save files. No bot, token or account linking is required.

### Display

| Option | Choices | What it does |
| --- | --- | --- |
| Display Mode | Windowed, **Borderless**, Exclusive | Windowed: a resizable window, opened maximized. Borderless: full screen at the desktop's current resolution and refresh rate. Exclusive: full screen, switching the display to the closest mode that holds the game's resolution, up to the desktop's, at the refresh rate closest to the chosen FPS; with VRR, the highest. |
| HDR10 | **Off**, On | Maps the game's SDR picture to HDR10 and uses the brightness Windows reports for the display. Needs HDR on for the display. |
| Paper White | **Auto** (Windows), 80–500 nits | How bright the game's white is in HDR10. Auto follows the SDR content brightness set in Windows. Higher values make the whole picture brighter; highlights still stop at the display's peak. |
| Frame Rate | 30, 40, **60**, 120, 240, 480 FPS | The game runs at 30, 40, 60, 120, 240 or 480 FPS with deltatime. Higher FPS needs more CPU and GPU power. |
| VRR | **Off**, On | For G-SYNC and FreeSync displays, in full screen. The display runs at its highest refresh rate and follows the game FPS. |
| VSync | **FIFO**, Mailbox, Off | FIFO waits for the display: no tearing, the most input lag. Mailbox also waits, with less lag and extra GPU work. Off does not wait: the least lag, and the picture may tear. A mode your driver lacks falls back to FIFO. Mailbox presents through the desktop, so on Windows it runs Exclusive as borderless. |
| NVIDIA Reflex | **Off**, On | Lowers input lag when the GPU is the limit, at a small cost in frame rate and frame pacing. Needs an NVIDIA GPU and driver that support Reflex. |

On Windows, HDR10 takes the peak brightness from the profile of the Windows HDR Calibration app when the display has one, and otherwise the peak the display reports. On Linux, or with `hdr_auto=false`
in `config.cfg`, it uses `hdr_paper_white` (80–500 nits, default 200) and `hdr_peak` (400–10,000 nits, default 1000).
A Paper White value other than Auto keeps the reported peak and sets `hdr_auto_paper_white=false`.

### Rendering

| Option | Choices | What it does |
| --- | --- | --- |
| Aspect Ratio | **16:9**, 16:10, 21:9, 32:9, 4:3, 5:4 | The shape of the picture. |
| Resolution | 16:9: 1280x720, 1600x900, **1920x1080**, 2560x1440, 3840x2160 [...]<br>16:10: 1440x900, 1680x1050, 1920x1200, 2560x1600 [...]<br>21:9: 2560x1080, 3440x1440, 3840x1600 [...]<br>32:9: 3840x1080, 5120x1440 [...]<br>4:3: 1024x768, 1600x1200 [...]<br>5:4: 1280x1024 [...] | The output resolution. 1080p is the original. Higher looks sharper and needs more GPU power and video memory. With an upscaler, the 3D scene renders below it and is reconstructed up to it. |
| Upscaler | **Off**, DLSS, FSR | Replaces MSAA and Anti-Aliasing with temporal reconstruction of the 3D scene (see [Image quality](#image-quality)). |
| MSAA | Off, **2x**, 4x | Without an upscaler. Smooths jagged edges in the game's own rendering. 2x is the original. 4x is smoother and needs more GPU power and video memory. |
| Anti-Aliasing | **Off**, CMAA2, Fast Adaptive AA, SMAA, SMAA + FAAA | Without an upscaler. SMAA smooths the 3D scene before transparencies and the HUD. CMAA2 and Fast Adaptive AA filter the finished image before scaling. SMAA + FAAA applies SMAA to the scene and Fast Adaptive AA to the finished image. |
| Quality Mode | DLSS: DLAA, **Quality**, Balanced, Performance, Ultra Performance<br>FSR: Native AA, **Quality**, Balanced, Performance, Ultra Performance | With an upscaler, in place of MSAA. DLAA and Native AA keep the selected resolution. The others render each dimension at about 67%, 58%, 50% or 33% of it. |
| Preset | DLSS: Default, Preset E (CNN), J, K, L, **M** | With DLSS, in place of Anti-Aliasing; applies immediately. M and L are the newest and the most stable, and cost much more GPU time on RTX 20 and 30 series cards. K is lighter but can show a faint grid in dark areas. E is the older, lightest model. |
| Version | FSR: **Auto**, then the versions the SDK offers your GPU | With FSR, in place of Anti-Aliasing; applies immediately. Auto lets the SDK pick the best your GPU supports. |
| Texture Filtering | **Trilinear**, 4x, 8x, 16x | Trilinear is the original. 4x to 16x anisotropic filtering replaces it, keeping textures sharp at steep angles for a small GPU cost. |
| Scaler | **Bilinear**, FSR 1 / Lanczos 2 | How the picture is resized when its resolution and the display's differ. Bilinear / Bilinear uses bilinear both ways, the fastest. FSR 1 / Lanczos 2 uses FSR 1 to enlarge and Lanczos 2 to shrink, keeping more detail. |

### Effects

These apply immediately.

| Option | Choices | What it does |
| --- | --- | --- |
| Motion Blur | **On**, Off | The game's motion blur while the camera turns. Off keeps the picture sharp and costs a little less GPU. |
| Depth of Field | **On**, Off | Blurs what is out of focus in cutscenes and close-ups. Off keeps the whole picture sharp and costs a little less GPU. |
| Bloom | **On**, Off | Adds a glow around bright areas. Off costs a little less GPU. The game's menus keep bloom so their text stays legible. |

### Other

| Option | Choices | What it does |
| --- | --- | --- |
| Skip Opening Logos | **Off**, On | Skips the opening logos. |
| Skip Videos with X | Off, **On** | Skips any game cutscene when pressing Cross, A or the equivalent keyboard key. |
| Shader Mechanism | JIT, **AOT** | AOT prepares the shaders before you play, so stutter is rare; JIT translates each shader the first time it is used, which can stutter. With AOT, JIT still covers what the preparation missed. On the preparation screen, hold Esc or Circle to skip compilation. |
| Shader Recompilation | Sync, **Async** | How shaders are translated during gameplay. Async: no stutter, but an object can appear a moment late. Sync: nothing appears late, but a hitch is possible. |
| Lazy AOT | Off, **On** | On: each launch prepares a quarter of the game's shaders, so the first launch is short and all are ready after four. Off: one launch prepares them all. The EBOOT's shaders and the packaged recipes are always prepared in full. |

### Audio

| Option | Choices | What it does |
| --- | --- | --- |
| Vibration | 0% to **100%** | The strength of the controller's vibration, from 0% (off) to 100% (default). |
| Silence on Background | **Off**, On | Mutes the game while its window is in the background. |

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

- “EBOOT.BIN NOT FOUND” at startup means the launcher did not find the game folder. Put `gow3.exe` or `gow3.AppImage` next to `eboot.bin`.
- “YOUR GAME IS COMPRESSED” means the folder holds a packaged game. Extract it first.
- “YOUR GAME IS NOT VERSION 1.02” means the game needs its 1.02 update, or is not the European (CUSA01715) or American (CUSA01623) release.
- If the game crashed before reaching the title menu, the next launch offers to reset your settings. Answer Yes if the crashes began after you changed one.
- To restore defaults, open **Options → Tools → Reset settings**. If you can't reach the menu, delete `_rehooked_/settings/config.cfg`.
- Windows Security reporting `gow3.exe` as `Trojan:Win32/Wacatac.B!ml` is a false positive that hit the small launchers of v0.1.5 to v0.2.1. Install the latest release, which no longer has them.

## Opening issues

Search [open and closed issues](../../issues?q=is%3Aissue) before filing. If the problem was reported before the current diagnostics were available, reproduce it on the [latest release](../../releases/latest) and add the new files to the existing issue.

Use the **Bug or feature request** form and pick **Bug** or **Feature request** at the top. For a feature request, explain what is missing and how you would like it to work. Issues that skip these instructions, including bug reports missing required diagnostics, will be closed without review.

### Reporting bugs

1. Reproduce the problem on the [latest release](../../releases/latest). Use `gow3_debug.cmd` (or `gow3.exe --debug`) on Windows or `gow3_debug.AppImage` on Linux. The game runs slower with diagnostics turned on.
2. For a visual bug, press **F9** while it is visible and wait for **DEBUG DUMP SAVED** in the bottom-left corner. If the game is still running, quit normally so it can write the session ZIP.
3. Open `_rehooked_` next to `eboot.bin` and attach `gow3.log` and the applicable diagnostics from that run.

   | What happened | What to attach |
   | --- | --- |
   | The game exited normally | `GOW3-session-<date>_<time>.zip` |
   | You pressed F9 while the bug was visible | The resulting `GOW3-F9-<date>_<time>.zip` |
   | The debug launcher captured a glitch automatically | Any `GOW3-glitch-<date>_<time>.zip` from that run |
   | The game crashed on Windows | Put `GOW3-crash-<date>_<time>.dmp` in a `.zip` before uploading it. If the ZIP exceeds 25 MB, include a download link in **Anything else**. |

   Attach every `.part1.zip`, `.part2.zip`, and so on if a capture was split. If the game could not generate an applicable diagnostic, explain what happened in **Describe it** and attach the files it did produce. A crash can prevent the session ZIP from being written.

4. Fill in **GOW3rehooked version** with the exact version. In **Describe it**, say what happened, where it happens, the steps to reproduce it, and what you expected. In **System and settings**, include your CPU, GPU, driver version, operating system version, and any settings you changed. A save from `_rehooked_/saves` made just before the problem helps.

In debug mode, press **F2** to freeze the game. Press **→** once per frame you want to advance, then press **F2** again to resume.

If you are asked for a more detailed capture, add `--debug=2` to the debug launcher. It is slower than the default debug mode.

```powershell
& "C:\your\game\path\gow3_debug.cmd" --debug=2
```

```sh
./gow3_debug.AppImage --debug=2
```

## Credits

- The [shadPS4](https://github.com/shadps4-emu/shadPS4) team, for the PS4 kernel, system library and loader work the system layer is built on.
- kvicken, for the original resolution patches, extended here.
- [StunnaStream](https://github.com/StunnaStream), for the logo, minimum requirements graphics and [Controller Display illustrations](https://github.com/cuesta4/GOW3rehooked/issues/182).
- [LanternEngine](https://github.com/Awakenchan/LanternEngine), for its DLSS implementation used as reference.
- Third-party components: [SDL3](https://github.com/libsdl-org/SDL), [Dear ImGui](https://github.com/ocornut/imgui), [FFmpeg](https://ffmpeg.org), [NVIDIA DLSS](https://github.com/NVIDIA/DLSS), [AMD FSR SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v2.4.0), [AMD FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tree/v1.1.4) (FSR 3.1 on Linux), [AMD FidelityFX Super Resolution 1](https://github.com/GPUOpen-Effects/FidelityFX-FSR), [Intel CMAA2](https://github.com/GameTechDev/CMAA2), [Fast Adaptive AA](https://github.com/grebord/Fast-Adaptive-AA), [shaderc](https://github.com/google/shaderc) with [glslang](https://github.com/KhronosGroup/glslang) and [SPIRV-Tools](https://github.com/KhronosGroup/SPIRV-Tools), [Zydis](https://github.com/zyantific/zydis), [Xbyak](https://github.com/herumi/xbyak), [xxHash](https://github.com/Cyan4973/xxHash), [Zstandard](https://github.com/facebook/zstd), [fmt](https://github.com/fmtlib/fmt), [magic_enum](https://github.com/Neargye/magic_enum), [stb](https://github.com/nothings/stb), [LibAtrac9](https://github.com/Thealexbarney/LibAtrac9) and the [Cinzel](https://github.com/NDISCOVER/Cinzel) typeface.

## License

GOW3rehooked is licensed under the GNU General Public License v2.0 or later. Third-party components keep their own licenses, and their texts are in [`licenses/`](licenses). The release ZIP carries the same folder, with each component's copyright notice in `THIRD-PARTY-NOTICES.txt`. The upscaler libraries in `_rehooked_/dlls` are NVIDIA's and AMD's unmodified binaries under their own licenses (`NVIDIA-DLSS-SDK.txt`, `AMD-FSR-SDK-binaries.txt` on Windows), not the GPL.

God of War is a trademark of Sony Interactive Entertainment. This project is not affiliated with or endorsed by Sony Interactive Entertainment or Santa Monica Studio.

The software is provided as is, without warranty of any kind. There is no roadmap, and no commitment to fix bugs, add features or release updates.
