# Source correctness audit, 21 December 2026

Baseline `745e032`. All 77 files in `src` were read in full, in seven areas. Findings were then checked again against the US executable, the disc, captured frames or public references before any code changed. Addresses are guest virtual addresses in the XBE with SHA-256 `9B49918BC4CD0D2541369534F9A458679F43C63462869F0F37C0ED69B3349DC2`.

## Visible defects

- **World 4 water used a wrong bump matrix** (`gpu.cpp`). The registers at `1B28 + stage*40` hold M00, M01, M11, M10. The decoder read the last pair the other way round, so a diagonal matrix smeared the ripples along one axis. The game's setter `0x204A0` sends its third float to state 19h (`1B34`) and its fourth to 18h (`1B30`). [xemu](https://github.com/xemu-project/xemu/blob/master/hw/xbox/nv2a/pgraph/pgraph.c) swaps the same pair. The old diagnostic wrote its registers in the decoder's wrong order and could not see this.
- **Lines were always one pixel wide** (`gpu.cpp`, `render.cpp`, `shaders.cpp`). The SDK setter `0x31B850` writes `width*8+0.5` to `SET_LINE_WIDTH` (0380). The game draws ball sparks 1.5 to 3 pixels wide. A small geometry shader now repeats lines across their minor axis, scaled by the internal resolution. Culling and polygon offset no longer reach lines.
- **Save times appeared in UTC** (`xbox.cpp`). The game converts save times with FileTimeToLocalFileTime (`0x305F17`), which reads the console's settings block through ordinal 24, index FFh (`0x305965`). That query failed. It now returns the 96-byte block with the host's current offset. Layout: [xboxdevwiki EEPROM](https://xboxdevwiki.net/EEPROM).
- **Classic rolling sound decoded ADX without the scale's +1** (`rolling.cpp`). See `ball_rolling_sound.txt`.

## Defects that could end a session

- **Debug prints stopped the game** (`decoder.cpp`, `recompiler.cpp`, `cpu.cpp`, `xbox.cpp`). OutputDebugString at `0x308C1C` ends in `INT 2Dh; INT3; LEAVE; RET 4`. The kernel skips the breakpoint and resumes, as [ReactOS](https://github.com/reactos/reactos/blob/master/ntoskrnl/kd64/kdtrap.c) and Cxbx-Reloaded do. Five warnings in the game's log helper `0xE61D0` continue after printing, such as "can't find stream file" at `0xE573E`. Only `MOV EAX,1 / INT 2Dh / INT3` resumes. Each new message is logged once, and an assertion that stops at INT3 still reports its text. The C runtime's error dialog at `0x30C10E` still stops.
- **Typing a volume above 100** made the mixer reject the gain. The slider and the gain are now clamped.
- **A controller that failed to open** ended the session. It is now logged and skipped.
- **Graphics settings could exceed the target budget later**, when the game created more surfaces. The check now reserves eight full-size images. Integrated adapters use shared memory for the budget, and the cap is 4 GiB.

## Other corrections

- **Timing:** overdue 60 Hz ticks are limited to six outside movies, so a window drag no longer replays at high speed.
- **Input:** a control held while closing settings must be released before the game sees it.
- **Settings:** the Windows file picker rejected the default paths because of their forward slashes. Restore defaults keeps the selected game files. Saves use one temporary file.
- **GPU:** repeated HUD quads renew their sampling bounds. A blit that creates its destination clears stale texture bindings. Immediate-mode vertices are drawn, which the game's fatal error text needs. Truncated or outdated HUD cache images are replaced.
- **Kernel services:** a signalled object satisfies an alertable wait before pending APCs. Memory queries start at the requested page. Save listings report timestamps.
- **CPU:** new threads start with x87 control word 027F.
- **Decoder:** range-derived jump tables are checked again on the complete flow graph. SCAS and CMPS report their index updates. Neither changed any recovered function.
- **Files:** a stale temporary no longer blocks later writes. Extraction publishes only verified files. Linux output works on FAT and exFAT. Empty XDVDFS directories filled with FFh are accepted.
- **Linux file services:** a write shortened by a full disk reports the error. Deleting a non-empty directory or a read-only file fails when requested.
- **Setup:** reinstalling over kept saves and preferences works. A stale empty lock is reused. Error text with non-ASCII paths no longer aborts Windows Setup. The uninstaller tolerates a missing Desktop folder and removes the manifest last. Settings changed during a long copy are kept. A read-only download no longer blocks updates. Linux refuses `%` in a registered path.
- **Diagnostics:** Windows records stack overflows and aborts. Linux no longer reports D3D11 validation that never ran. The tool fails when its report cannot be written. `Audit-Timing.ps1` no longer assigns to PowerShell's read-only `$Error`.

## Reviewed and left alone

- `RCPSS` and `RSQRTSS` return the host CPU's estimate. AMD and Intel differ by up to about 0.03 percent, for example in the keyframe interpolation at `0x98070`. The console's exact table was not measured, and `DESIGN.txt` allows harmless precision differences.
- Quad strips split along the other diagonal from xemu. No captured draw uses them.
- Neither setup program flushes staged file data before the final renames. A power loss just after setup completes could leave incomplete files. This was not tested.
- Disc file timestamps are reported as zero. No reachable caller reads them.
- DXVK 3.2.1 checksums a cached shader's code but not its metadata. Four diagnostics sharing one cache at the same time damaged it, and later runs of that tool aborted until the cache was replaced. Give parallel Linux runs their own `DXVK_SHADER_CACHE_PATH`. A single game process was not seen to do this.

## Verification

Structured results are local under `build/checks/source-review-20261221/`.

| Check | Observed result |
| --- | --- |
| Recompilation | 10,632 functions, no open sites. One generated function changed, by the two restored epilogue instructions |
| Arithmetic | About 84.6 million helper comparisons and 1.48 million generated-block runs against native instructions, no mismatches |
| Windows checks | CPU 25, services 337, input 61, audio 39, subtitles, rolling sound, image copy, blit, bump mapping, texture cache, movie and HUD upscaling, performance and presentation 487 passed |
| Timing probes | 759 of 759 passed |
| World 4 frame | 189,689 pixels changed. The frame has four bump-mapped stages and no lines |
| Story frame | 78 pixels changed, all around the ball. The frame has 19 wide lines and no bump mapping |
| Story Mode | A muted run with fresh storage completed 27 steps and four waits in stage 1-1 |
| Windows Setup | Install over a stale lock, uninstall, reinstall over kept data, repair, read-only Setup and three refusals behaved as intended with registration disabled |
| Linux x86-64 checks | CPU, services 341, input, audio, timing, subtitles, rolling sound, texture cache, bump mapping, image copy and movie upscaling passed on Ubuntu 24.04 under WSL2. HUD upscaling exceeded DXVK's GPU timeout on llvmpipe |
| Linux replay | The Story frame of 11 December has 459 pixels over a tolerance of eight, against 399 for the released 1.1.1 tool. The difference is the wider sparks. Both tools sometimes crash inside Mesa's software driver on this frame |
| Linux game and setup | A hidden 150-frame boot reached the main dispatcher. Install, uninstall, reinstall over kept data and two refusals behaved as intended |
| Crash records | Stack overflow on the main thread and in a fiber, and `std::terminate`, each left a record |
