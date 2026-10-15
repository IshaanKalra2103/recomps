# Deadpool Recompiled (unofficial)

A native Apple Silicon macOS port of **Deadpool (2013, PC)**, made by statically recompiling the
game's 32-bit Windows code to C++ and running it on a from-scratch Win32 / Direct3D 9 → Metal
runtime. No Wine, no emulation.

> [!IMPORTANT]
> This repository contains no game files and no game code. You need your own copy of the PC game
> (Steam). The installer recompiles *your* copy on *your* Mac.

## Status

Playable from boot through menus, the campaign intro and in-game, with keyboard + mouse, audio,
movies and saves. Tested on an M1 Pro MacBook Pro (macOS 26) with one copy of the game.

- MetalFX upscaling to Retina resolution; full native resolution available (`--native-res`)
- Shader cache: a few seconds of background compilation on first launch, no compile freezes after
- Cmd-Q quits; a crash shows an alert pointing at the log

Known gaps: only the opening levels have been tested in depth; occasional short hitches when the
game streams content; game controllers are wired up (XInput via SDL) but untested; Steam's DRM
makes each buyer's executable slightly different, so other copies may need fixes - please report.

## Requirements

- Apple Silicon Mac, macOS 13.3 or later
- Deadpool for PC (Steam). On a Mac you can download the Windows files with SteamCMD
  (`+@sSteamCmdForcePlatformType windows`) or copy the folder from a Windows install.
- Xcode command line tools (`xcode-select --install`) and Homebrew; the installer installs
  `cmake`, `ninja`, `uv` and `sdl3` if missing.

## Install

```bash
git clone --recursive https://github.com/IshaanKalra2103/recomps
cd recomps/ports/deadpool
./install.sh "/path/to/Deadpool"     # the folder containing Binaries/DP.exe
open dist/Deadpool.app
```

Escape skips the intro movie. Logs: `~/Library/Application Support/DeadpoolRecomp/runtime.log`.
Extra options (one per line) can go in `~/Library/Application Support/DeadpoolRecomp/args.txt`,
e.g. `--native-res` or `--upscale linear`.

## How it works

- `dprecomp/` + `tools/recompile.py` - x86 → C++ static recompiler: relocation-driven function
  discovery, switch tables, EFLAGS liveness, x87/SSE, x86 memory ordering on ARM. One C++ function
  per guest function over a 4 GB guest address space.
- `runtime/` - the "operating system": PE loader, memory, threads/TLS/SEH, kernel32/user32/msvcrt,
  file system mapping, SDL3 windows and input (DirectInput, XInput), DirectSound/waveOut audio,
  Direct3D 9 on Metal (shader bytecode → MSL translator, fixed function, MetalFX), Steam interfaces.
- The game's middleware DLLs (PhysX, APEX, Bink, FMOD) are recompiled alongside the executable.

Developer tools: `tools/run.sh` (headless runs, scripted input, frame captures, tracing),
`tools/conformance.py` (checks generated code against real x86 execution under Rosetta),
`tools/dis.py`, `tools/pe_info.py`. See the flags list in `runtime/src/main.cpp`.

## Credits

By [Ishaan Kalra](https://github.com/IshaanKalra2103), built with Claude Code. Inspired by
[EdgeOfTimeRecompiled](https://github.com/goliathret/EdgeOfTimeRecomp) and the wider static
recompilation scene. Uses [SDL3](https://libsdl.org) and [iced-x86](https://github.com/icedland/iced).

Deadpool is a trademark of Marvel. This is an unofficial fan project, not affiliated with Marvel,
Activision or High Moon Studios.
