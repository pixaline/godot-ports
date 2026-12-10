# Godot 3.6 for Windows XP and later

A custom Godot 3.6 branch that builds for and runs on Windows XP and later.

## Changes

- **No import-time dependencies newer than XP:** with `target_win_version` below `0x0600`, the build doesn't link anything that needs Vista or later (WASAPI, bcrypt, DWM, MMCSS).
- **Vista+ features loaded at runtime:** DWM compositor vsync, MMCSS thread priority and known folders are looked up when the program starts. An XP build still uses them when it runs on Windows 7/10, and falls back on XP.
- **DirectSound audio driver:** always built. It's the main driver on XP and a fallback behind WASAPI on modern builds.
- **No secure CRT functions:** XP's `msvcrt.dll` has no `*_s` functions, so XP-targeted MinGW builds define `NO_SECURE_CRT` and use the plain CRT functions.
- **XP fallbacks:** CSIDL folders instead of known folders, `GetLocaleInfo` for keyboard layout names, and `CryptGenRandom` for mbedTLS entropy.

## Build options

| Option | Default | Description |
|---|---|---|
| `target_win_version` | `0x0601` | Minimum Windows version: `0x0601` (7), `0x0600` (Vista), `0x0501` (XP). |

DirectSound uses `audio/output_latency` from the project settings, with a minimum of 100 ms.

## Building

On a Windows host, install [w64devkit](https://github.com/skeeto/w64devkit). Building it from source is recommended, because the pre-built release can trigger virus warnings. Clone the w64devkit repository and run `./multibuild.sh -4` to build the 32-bit (x86) toolkit. Extract the resulting self-extracting package and start `w64devkit.exe`.

The devkit has no git, so clone this repository and branch outside of it.

In the devkit console, go to the repository and run:

```
python -m SCons platform=windows use_mingw=yes bits=32 target_win_version=0x0501 optimize=size tools=no target=release_debug
```

This builds a debug export template meant to run with a `.pck` file. To build the editor, use `tools=yes`. For a 64-bit build, use `bits=64`.

Leaving out `target_win_version` builds a regular Windows 7+ binary.

## Combining with the Mac OS X branch

The [`ppc`](https://github.com/pixaline/godot-ports/tree/ppc) branch is kept separate but combines cleanly with this one. Both branches' changes apply to the same Godot 3.6 tree in either order, and their build switches don't overlap, so you can add both targets to your own engine.

## Issues

- Touch input needs Windows 7 headers, so it isn't available in XP-targeted builds.
- Per-pixel window transparency needs Vista's DWM and is disabled in XP-targeted builds; a warning is printed instead.
