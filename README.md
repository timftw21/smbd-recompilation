<p align="center">
  <img src="resources/smbd.png" alt="Super Monkey Ball Deluxe project icon" width="128">
</p>

<h1 align="center">Super Monkey Ball Deluxe — Static Recompilation</h1>

<p align="center">
  <em>From the creator of the <a href="https://github.com/timftw21/burnout2-recompilation">Burnout 2</a> and <a href="https://github.com/timftw21/scoobymm-recompilation">Scooby-Doo! Mystery Mayhem</a> recompilations.</em>
</p>

An unofficial native version of the original Xbox game for Windows, Linux x86-64, and Steam Deck, built around accurate gameplay, original presentation, and enhancements. This fan project is independent of SEGA. You must provide your own US Xbox game disc image. Original game files are not distributed here.

**[Release 1.3.0](https://github.com/timftw21/smbd-recompilation/releases/tag/v1.3.0)** is available for [Windows x64](#windows-x64) and [Linux x86-64](#linux-x86-64). Steam Deck users can [build from source](#building-on-linux-and-steam-deck).

## AI disclosure

OpenAI Codex and Anthropic Claude have assisted with development and research. Changes are checked using native diagnostics, scripted gameplay, and rendering comparisons. Those checks establish specific results, rather than complete game compatibility.

## Screenshots

| Mode Select | Stage Select |
| :---: | :---: |
| [<img src="resources/screenshots/mode-select.jpg" alt="Mode Select menu with Party Game highlighted" width="400">](resources/screenshots/mode-select.jpg) | [<img src="resources/screenshots/stage-select.jpg" alt="World 1 Stage Select showing ESCALATORS" width="400">](resources/screenshots/stage-select.jpg) |
| **Gameplay** | **Party Game** |
| [<img src="resources/screenshots/gameplay.jpg" alt="AIAI on 3-15 CASCADE" width="400">](resources/screenshots/gameplay.jpg) | [<img src="resources/screenshots/party-game.jpg" alt="Monkey Bowling" width="400">](resources/screenshots/party-game.jpg) |

## Current status

### Changes in 1.3.0

- **Ball physics above 60 Hz.** Landings, bounces and goal crossings now use the original 60 Hz game clock. This fixes a bug that could leave the ball in the air longer at higher refresh rates.
- **Goal animation.** Monkeys spin at the original speed as they fly up after crossing the goal.
- **Stage Overview.** Choose **View stage** from the pause menu. Left-stick rotation and right-stick panning now update every rendered frame.
- **Controller shortcut.** Hold **Back** and press **Start** to open settings. Press **Back** to close them. During play, **Back** on its own is available to the game.
- **Safer uninstall.** Setup now keeps a disc image you put in place of the copy it installed. It also keeps older copies it cannot identify.

See the [full changelog](https://github.com/timftw21/smbd-recompilation/compare/v1.2.5...v1.3.0) and [upgrade instructions](#saves-and-updates). The optional [GameCube stick response](#controls) introduced in [1.2.5](https://github.com/timftw21/smbd-recompilation/releases/tag/v1.2.5) remains available.

### Known issues

- Minor timing issues can occur at higher refresh rates.
- The Windows installer is unsigned. If Windows shows a publisher warning, compare the file's SHA-256 checksum with the one on the release page.
- Some game modes and stages still need testing. Steam Deck hardware testing is pending.

### What works

- Startup, opening movies, and the main menus.
- Story Mode, Practice Mode, Challenge Mode, most minigames, and other miscellaneous features. Competition mode still needs to be tested.
- Keyboard and gamepad input, pause/resume, and native audio playback.
- Creating and reopening game saves.
- Saved display, refresh-rate, audio, game-file, and keyboard/controller bindings.
- Original 4:3, widescreen 16:9 and 16:10, and ultrawide 21:9 options with 1×–4× internal resolution, FXAA/MSAA, and anisotropic filtering.
- Fresh scene rendering above 60 Hz, with the original rule and input timing preserved.
- Frame captures, offline rendering replay, and CPU/GPU performance reports.

### What still needs work

- Testing every stage, game mode, and progression path.
- Wider visual, audio, and gameplay comparisons against the original Xbox release.
- Sustained 360 Hz performance. Selecting a refresh rate does not guarantee the hardware can reach it.
- Linux and Steam Deck hardware validation.

## Getting started

### Windows x64

You need a Direct3D 11-capable graphics card and an XISO image of the **US Xbox release of Super Monkey Ball Deluxe**. A full raw-disc dump must first be converted to XISO. The executable is checked against [the supported-target registry](knowledge/supported_target.json).

**[Download the 1.3.0 Windows installer](https://github.com/timftw21/smbd-recompilation/releases/download/v1.3.0/smbd-1.3.0-windows-x64-setup.exe)** · [SHA-256 checksum](https://github.com/timftw21/smbd-recompilation/releases/download/v1.3.0/smbd-1.3.0-windows-x64-setup.exe.sha256)

1. Run the installer and select your US Xbox XISO image.
2. Choose an installation folder. You can keep a copy of the image with the game and create a desktop shortcut.
3. Choose **Install**. The progress panel shows verification, extraction, and copying as they happen.
4. Choose **Play game**, or launch it later from the Start menu or desktop shortcut.

The installer supplies the compiled game and runtime libraries. It checks your image and prepares the game files automatically. If you leave the image in its original location, keep it available while playing. The default installation is in `%LOCALAPPDATA%\Programs\Super Monkey Ball Deluxe`.

### Building from source

Install these build prerequisites:

- Visual Studio 2026 C++ build tools and the Windows SDK, including MASM.
- LLVM 22.1 or newer, including `clang-cl`, LLD, and `llvm-lib`.
- CMake 4.2 or newer, Git, PowerShell 7 or newer, and JDK 21 or newer.
- Ninja; the build script can use the copy included with Visual Studio.

Clone the repository, then run from its folder in PowerShell:

```powershell
git clone https://github.com/timftw21/smbd-recompilation.git
cd smbd-recompilation
.\tools\Build.ps1 -Disc 'C:\Games\Super Monkey Ball Deluxe (USA).xiso.iso' -AllowPartial
.\Play.cmd
```

Replace the example disc path with your own. The first build downloads pinned dependencies, prepares the disc, runs offline analysis, and compiles the game. Python is not required. Unsupported paths stop with an error.

In **Game Files**, select your disc image and the prepared `data/local/default.xbe`, validate the files, then choose **Play game**. Keep the source folder, build output, and disc image available. See [BUILDING.txt](BUILDING.txt) for the build stages and developer commands.

### Linux x86-64

You need a Vulkan 1.4 driver compatible with DXVK 3.2.1 and a distribution with glibc 2.38 and GCC 13.2's libstdc++ or newer, such as Ubuntu 24.04, Fedora 39, Debian 13, or a current Arch-based system.

**[Download the 1.3.0 Linux installer](https://github.com/timftw21/smbd-recompilation/releases/download/v1.3.0/smbd-1.3.0-linux-x64-setup)** · [SHA-256 checksum](https://github.com/timftw21/smbd-recompilation/releases/download/v1.3.0/smbd-1.3.0-linux-x64-setup.sha256)

Allow the download to run as a program, either in your file manager's file properties or with `chmod +x smbd-1.3.0-linux-x64-setup`.

1. Open the installer and select your US Xbox XISO image. You can also drag the image onto the window.
2. Choose an installation folder. You can keep a copy of the image with the game and create a desktop shortcut.
3. Choose **Install**. Setup verifies your image, unpacks the game, and checks that your system can run it before changing any installed files.
4. Choose **Play game**, or launch it later from your application menu.

The default installation is in `~/.local/share/Super Monkey Ball Deluxe`. The installer bundles the game's SDL3, DXVK Native, libpng and libjpeg libraries. It does not need Wine or Flatpak. The Steam Deck release path is still untested, so the source setup below remains the supported route there.

#### Portable AppImage

**[Download the 1.3.0 Linux AppImage](https://github.com/timftw21/smbd-recompilation/releases/download/v1.3.0/smbd-1.3.0-linux-x86_64.AppImage)** · [SHA-256 checksum](https://github.com/timftw21/smbd-recompilation/releases/download/v1.3.0/smbd-1.3.0-linux-x86_64.AppImage.sha256)

Make the AppImage executable and import your US Xbox XISO once. Keep the disc image at the selected path. On subsequent launches, open the AppImage and choose **Play game**.

```sh
chmod +x smbd-1.3.0-linux-x86_64.AppImage
./smbd-1.3.0-linux-x86_64.AppImage --import-disc "/path/to/game.xiso.iso"
./smbd-1.3.0-linux-x86_64.AppImage
```

Settings, saves, and the verified game executable are stored under `~/.local/share/smbd-recompilation`, or under `$XDG_DATA_HOME/smbd-recompilation` if configured. You can move or replace the AppImage and keep this data. Build instructions are in [BUILDING.txt](BUILDING.txt).

### Building on Linux and Steam Deck

Install the Linux prerequisites in [BUILDING.txt](BUILDING.txt), then run the source setup from the source folder. It builds the game locally from your disc image.

```sh
bash Install.sh '/path/to/Super Monkey Ball Deluxe (USA).xiso.iso'
```

On Steam Deck, run the same command in Desktop Mode. SteamOS uses a user-installed Flatpak SDK. You can also select it with `Install.sh --steamdeck`. Setup adds Super Monkey Ball Deluxe to the application menu. In Steam, add that entry as a non-Steam game and leave the compatibility-tool override disabled. Launch from the menu or with `bash Play.sh`.

## Game settings

Press **F1** or **Esc** to open settings. On a controller, hold **Back** and press **Start** to open settings. Press **Back** to close them. Preferences save automatically.

Use the bottom row to close settings, restart the running game, restore defaults, or **Exit game**.

- **Game Files:** Select and validate the XISO and executable.
- **General:** Choose a refresh limit or Unlimited, toggle the frame-rate display, and opt in to Discord Rich Presence. Enable **GameCube stick response** under **Controller** to match the stick feel of the GameCube games. It is off by default.
- **Audio:** Adjust master volume, mute, or mute when the window loses focus. Enable **Classic ball rolling sound** under **Sound Effects** to hear the rolling samples from the Deluxe disc. It is off by default.
- **Graphics** lets you choose 4:3, 16:9, 16:10, or 21:9 and toggle fullscreen and V-sync.
- **Enhancements:** Choose 1×–4× internal resolution, FXAA or supported MSAA levels, and anisotropic filtering up to 16×. Upscaled FMVs sharpens the game's movies, and Upscaled HUD enlarges HUD, menu and text artwork with the Real-ESRGAN AI upscaler; both need 2× or higher. Corrected subtitles fixes typos in the story and ending subtitles. The render distance override is recommended at higher internal resolutions. These settings and aspect ratio apply immediately.
- **Controls:** Rebind keyboard keys, controller buttons, and stick directions, clear bindings, or restore the defaults.
- **Diagnostics:** Capture a frame or record a slowdown.

Higher rendering rates produce new scene updates. Game rules and input retain their original 60 Hz clock; audio keeps its own sample clock and movies retain their source cadence.

To share your game activity, start Discord desktop and turn on **Settings → General → Discord Rich Presence**. Discord shows the game mode and stage, such as *Challenge Mode: Beginner* on *Floor 2: DIAMOND*, *Story Mode* on *Stage 1-2: DIAMOND*, or the party game you're playing.

## Controls

Connected gamepads use the left stick for stage tilt, **A** to confirm, **B** to go back, and **Start** to pause. In the pause menu, choose **View stage** to open Stage Overview. Rotate with the left stick and pan with the right stick.

Deluxe adds its own dead zone on top of the one in the GameCube games, so it ignores roughly the first quarter of the stick's movement. **Settings → General → GameCube stick response** lowers that to about a tenth and makes tilting more gradual. If your stick drifts, leave it off.

| Action | Keyboard |
| --- | --- |
| Tilt the stage | W / A / S / D |
| Navigate menus | Arrow keys |
| Confirm / A | Space |
| Back / B | Left Shift |
| Start / Pause | Enter |
| Open settings | F1 / Esc |
| Capture a frame | F8 |
| Start / save performance recording | F9 |

Change game bindings in **Controls**. Movement keys apply full tilt. Short taps allow finer control. Game input is held neutral while settings are open.

## Saves and updates

Game saves and the local storage identity are in `data/user` inside your installation or source folder. **Back up that entire folder, including `storage.key`.** Preferences and control bindings are in `data/local/settings.cfg`.

For installed builds, close the game and run the newer installer using the same installation folder. Updates preserve saves and preferences. Uninstall through Windows **Installed apps**, or on Linux through the **Uninstall** action of the game's application-menu entry (right-click it). Saved games, preferences, and your original source image are kept. Uninstall removes a copied image only if Setup can still identify it as the copy it installed. Replaced images, copies from older installers with no file identity, and copies left after switching to an external image are kept.

For source builds, close the game, update the source, preserve your `data` and `build` folders, and rebuild. Launch `Play.cmd` on Windows or `bash Play.sh` on Linux and Steam Deck. When moving the project or disc image, update the paths in Game Files.

## Development and credits

Game code is translated ahead of time into native C++23. Xbox services use native implementations; the game does not run a CPU interpreter. Extraction, analysis, rendering inspection, and diagnostics share the project's native core.

- [Burnout 2 recompilation](https://github.com/timftw21/burnout2-recompilation): reusable extraction, CPU, and recompilation foundations.
- [@j-rve](https://github.com/j-rve) contributed the [Linux stage retry fix](https://github.com/timftw21/smbd-recompilation/pull/7).
- SDL3: windows, controllers, and audio.
- Dear ImGui: settings and diagnostic controls.
- Zydis and Ghidra: offline instruction analysis and generation.
- Direct3D 11 / HLSL: rendering on Windows and, through DXVK Native, on Linux and Steam Deck.
- XboxDev, xemu, and Cxbx-Reloaded: documented system and graphics behavior used as research references.

See [DESIGN.txt](DESIGN.txt), the [research notes](knowledge/), and [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt) for requirements, evidence, and dependency notices. Disc images, extracted game assets, generated game sources, saves, and local diagnostics are intentionally excluded from this repository.

## License

This project's source code is licensed under the [GNU General Public License](LICENSE), version 3 or (at your option) any later version (GPL-3.0-or-later). Third-party components keep their own licenses, listed in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt). The license does not cover Super Monkey Ball Deluxe itself or any of its game files, which remain the property of their respective owners and are not distributed here.
