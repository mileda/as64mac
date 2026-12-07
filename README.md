# as64mac

**Men of War: Assault Squad 2 — AS64 1.2.15, running natively on Apple Silicon Macs.**

No Wine, no CrossOver, no Rosetta, no emulator. The game's 64-bit Windows code (`as64.exe` from the
[AS64](https://github.com/Pannoniae/as64) community release) is translated **ahead of time** into C and compiled
for ARM64 on your own Mac. The Windows APIs the game calls are reimplemented here on macOS:

| Windows | on the Mac |
|---|---|
| Direct3D 11, HLSL | Metal (shaders translated DXBC → Metal at run time) |
| windows, keyboard, mouse (USER32) | SDL2 |
| Steamworks (`steam_api64.dll`) | the Mac Steam client's own `libsteam_api` — profile, friends, lobbies, multiplayer |
| Miles sound (`mss64.dll` and its providers) | translated like the game; its `waveOut` output plays through Core Audio |
| files, threads, sockets (kernel32, ws2_32) | macOS directly |

The result is a normal arm64 program, `build/as64mac`.

> **Version note:** as64mac is built for exactly **AS64 1.2.15** (the current release). Multiplayer needs the same AS64
> version on both sides. When AS64 releases a new version, as64mac has to be ported to it before online play works
> with players who updated.

> This repository contains **no game code and no game data**. You need your own copy of Men of War: Assault Squad 2
> on Steam. The build translates *your* files on *your* Mac.

---

## What you need

- An **Apple Silicon Mac** (M1 or newer), macOS 13 (Ventura) or newer (developed on the current macOS).
- **Men of War: Assault Squad 2** in your Steam library.
- **Steam for Mac**, installed and logged in to that account.
- About **2 GB** free disk space. The build takes a few minutes (3.5 min on an M-series Mac with 18 cores).
- Developer tools (one time):
  ```bash
  xcode-select --install
  ```
  ```bash
  brew install sdl2 sevenzip python@3.13
  ```
  (Homebrew: https://brew.sh. The translator needs Python 3.10 or newer; macOS's own is older.)

## 1. Get the game's Windows files

There is no Mac version of AS2, so Steam for Mac won't install it. Download the Windows files with Valve's
SteamCMD (you must own the game):

```bash
brew install --cask steamcmd
```
```bash
steamcmd +@sSteamCmdForcePlatformType windows +force_install_dir "$HOME/Games/Men of War Assault Squad 2" +login YOUR_STEAM_NAME +app_update 244450 validate +quit
```

(It asks for your password and Steam Guard code.) Copying the game folder from a Windows PC or a CrossOver
bottle works too. This folder is only read, never written.

## 2. Get AS64 1.2.15

Download `AS64.7z` from the [AS64 1.2.15 release](https://github.com/Pannoniae/as64/releases/tag/1.2.15) and unpack it
into a folder of its own:

```bash
mkdir -p "$HOME/Games/AS64-1.2.15" && 7zz x -o"$HOME/Games/AS64-1.2.15" ~/Downloads/AS64.7z
```

It must be exactly **1.2.15**: the build checks the files and stops on any other version.

## 3. Get the Steamworks SDK 1.65

Log in at https://partner.steamgames.com/downloads/list (a free Steamworks account), download
**Steamworks SDK v1.65**, and unzip it. You need its `sdk/public` folder (the one holding `steam/steam_api.h`).
AS64 was built against this exact version, so newer SDKs will not work.

## 4. Build

```bash
git clone https://github.com/mileda/as64mac.git && cd as64mac
```
```bash
cp local.env.example local.env
```

Edit `local.env` so its three paths point to the folders from steps 1–3, then:

```bash
sh build.sh
```

`sh build.sh check` only checks the tools and files. If a step fails, the end of its log is printed. The whole
log is in `build/build.log`.

What the build does:

1. It checks your `as64.exe`, its DLLs and the vanilla `d3dcompiler_47.dll` against known SHA-256 hashes.
2. It makes `game/`, a folder of links to your AS2 and AS64 files. Nothing is ever written into your AS2 or AS64
   folders.
3. It translates `as64.exe`, ICU 77 and vcomp140 (x86-64), plus the 32-bit `d3dcompiler_47.dll` the shader
   compiler helper runs, into C.
4. It compiles everything with profile-guided optimisation (the profile is in `pgo/`) and links `build/as64mac`.

## 5. Play

Start Steam for Mac and log in, then:

```bash
./build/as64mac
```

It plays like the Windows version: menus, skirmish and multiplayer through Steam lobbies, with your Steam profile
and friends. As on Windows, your settings, profiles, saves, logs and shader cache are in
`~/Documents/My Games/men of war - assault squad 2/`. as64mac's own log is `log/as64mac.log` there.

**The first launch is slow, once.** Two one-time jobs run before the menu:

- AS64 compiles its ~2,300 shader variants (HLSL) into its shader cache, as it does on Windows the first time.
- macOS compiles those shaders for Metal (about 35 s of compiling on an M5 Pro; the first menu of a fresh clone took
  about 1.5 minutes in our test). macOS caches the result per folder: later launches, and rebuilds into the same
  `build/` folder, skip it. A build in a new folder (a fresh clone, a copy elsewhere) compiles once again. macOS may
  also drop old entries from that cache on its own.

AS64 may write a `hang_*.txt` report into its log folder while it waits; that is expected. Let it finish.

**"AS64 x.y.z is available … Update now?"**: AS64 asks this at start when a newer release exists. Answer either way: as64mac never installs
updates (the translated game can only run the `as64.exe` it was built from).

Useful switches (environment variables):

| variable | effect |
|---|---|
| `AS64MAC_STEAM_WRITE=0` | never change your Steam account (no achievements, stats or cloud writes) |
| `AS64_DIR=<folder>` | use another game folder instead of `game/` |

## Troubleshooting

- **"different file: …as64.exe"**: your AS64 is not 1.2.15, or your AS2 files are not the current Steam version.
  Download them again.
- **"no libsteam_api.dylib from the Mac Steam client"**: open Steam for Mac once and log in.
- **No Steam features in game (offline)**: Steam must be running *before* you start `build/as64mac`.
- **AS64 releases a new version**: as64mac is built for one exact `as64.exe`. A new release needs a new as64mac
  version; the translated game can't update itself. Online play needs the same AS64 version as the other players.
  To move to a new as64mac version: unpack the new AS64 package into a new folder, point `AS64_PKG` in `local.env`
  at it and run `sh build.sh` again; the links in `game/` are repointed to it (what the game wrote there stays).
- **Low frame rate on battery**: macOS may throttle on battery; compare on the charger.
- **Sound options "DirectSound3D" and "EAX"**: they need DirectSound output, which as64mac does not have. The game
  then plays in stereo and changes the option to "stereo speakers". Use "use system settings" (the default),
  "headphones" or a speaker layout such as 5.1 instead: those work.

## How it works (short)

- `tools/` is the x86-64 → C translator (used for `as64.exe`, its ICU/vcomp DLLs and Miles) (`discover.py`, `ehinfo.py`, `memorder.py`, `lift.py`, `lift_all.py`).
  It decodes every function, keeps x86 floating-point rounding bit-exact (multiplayer stays in sync with Windows
  players), gives lock-free code x86 memory ordering on ARM, and handles C++ exceptions/SEH.
- `runtime/` is the Windows API on macOS: kernel32, user32 (SDL2), D3D11 → Metal (`d3d11.m`, `dxbc_msl.c`), Steam
  (`steam.cpp`), waveOut (Core Audio) for Miles, Winsock, DirectWrite, WIC and more.
- `d3dc/` is the `D3DCompile` helper. AS64 compiles HLSL at run time, so the vanilla 32-bit `d3dcompiler_47.dll` is
  translated too (by the 32-bit translator in `d3dc/lift/`) and runs as a separate helper process.

## Legal

as64mac is an unofficial fan project, not affiliated with Digitalmindsoft, 1C Entertainment, Valve or the AS64
authors. It contains no copyrighted game, Microsoft or Valve files: every translated file is produced on your Mac
from the copies you own. Men of War: Assault Squad 2 is a trademark of its owners.

Thanks to the AS64 team for the 64-bit build of the game.
