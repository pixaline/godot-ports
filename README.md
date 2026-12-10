# Godot 3.6 for PowerPC and Intel Mac OS X 10.5+

A custom Godot 3.6 branch that builds for Mac OS X 10.5 Leopard on PowerPC and Intel. Generate a patch and apply to your own custom engine build!

## Changes
The project now detects older OS X versions down to 10.5 (10.4 support coming in the future) and offers feature sets fitting for each version. **10.7+ targets** build like upstream: GLES3, GLAD, AVFoundation, the 10.14 permission and TTS APIs, precise scrolling, and so on.

**Big-endian (PowerPC) support:** binary resources, mesh data and 16-bit audio samples are read and written correctly. Data stays little-endian on disk, so projects can be shared with Intel machines. CoreAudio output and capture use native byte order.

### Changes for OS X versions older than 10.7:
- GLES2 only, using Apple's OpenGL framework directly (no GLAD). GL features such as float textures, S3TC, NPOT and MSAA are detected through extensions instead of being assumed.
- GCC-based toolchain defaults, built with strict `-std=c11`/`-std=c++14`.
- A fallback where `thread_local` isn't available (Godot core and Bullet).
- QTKit camera backend, NSSpeechSynthesizer text-to-speech, and Carbon/AppKit fallbacks for APIs added after 10.5.

## Build options

| Option | Default | Description |
|---|---|---|
| `arch` | `x86_64` | `ppc`, `ppc64`, `i386`, `x86_64` or `arm64`. |
| `osx_version` | per arch | Minimum macOS version. Defaults: `10.5` for ppc/ppc64/i386, `10.13` for x86_64, `11.0` for arm64. |
| `use_glad` | `auto` | Load OpenGL through GLAD. `auto` means only for 10.7+ targets. |
| `gles3` | `yes` | Build the GLES3 renderer. Turned off automatically for targets older than 10.7. |
| `editor_translations` | `yes` | Embed editor and class reference translations. |
| `editor_font_fallbacks` | `yes` | Embed the CJK/Arabic/Hebrew/Thai/Devanagari fallback fonts. |
| `cc` / `cxx` | auto | Compiler override. Defaults: `gcc`/`g++` for targets older than 10.7; otherwise `clang`/`clang++` natively, or `cc`/`c++` with OSXCross. |
| `linkflags` | empty | Extra linker flags, separated by spaces (for example a libatomic path). |

## Building

PowerPC export template:

```
scons platform=osx arch=ppc tools=no target=release_debug debug_symbols=no
```

This builds a release target meant to be bundled with a `.pck` file. Put the `.pck` in `Contents/Resources/` with the same name as the executable when bundling an `.app`.

To build the editor, use `tools=yes`. On PowerPC, also add `editor_translations=no editor_font_fallbacks=no` to keep the binary small (see Issues).

`modules_enabled_by_default=no` gives a minimal build. Modules that can't build for the target (for example raycast and the CPU lightmapper on 32-bit) are skipped automatically. Enable or disable individual modules with `module_<name>_enabled=yes|no`.

Intel builds work the same way, with `arch=i386` (10.5 by default) or `arch=x86_64 osx_version=10.6` (or any version you need).

To see how a configuration is set up, read `platform/osx/detect.py`.

### OSXCross

Install [OSXCross](https://github.com/tpoechtrager/osxcross) and follow its readme, then run:

```
OSXCROSS_ROOT="/opt/osxcross-ppc" scons platform=osx osxcross_sdk=darwin9 arch=ppc [...]
```

The C++ compilers in the old Mac OS X SDKs are too old for Godot, so build a newer GCC in the OSXCross directory with `./build_gcc.sh`. For targets older than 10.7, the build uses `<triple>-gcc`/`<triple>-g++` by default. The PowerPC GCC needs a special build process; see the OSXCross readme.

You can install several SDKs and use different ones per architecture: for example `osxcross_sdk=darwin9` (10.5 SDK) for PowerPC and `osxcross_sdk=darwin14` (10.10 SDK) for Intel. The deployment target can't be newer than the SDK, so pass `osx_version=10.10` or lower when building x86_64 with the 10.10 SDK.

## Combining with the Windows XP branch

The [`xp`](https://github.com/pixaline/godot-ports/tree/xp) branch is kept separate but combines cleanly with this one. Both branches' changes apply to the same Godot 3.6 tree in either order, and their build switches don't overlap, so you can add both targets to your own engine.

## Issues

- **Mac OS X 10.4 is not supported yet.** Its OpenGL stack is limited to OpenGL 1.5 on all video cards ([reference](http://web.archive.org/web/20090823045343/http://homepage.mac.com/arekkusu/bugs/GLInfo_10411Intel.html)), so the shaders would need rewriting for older GLSL versions.

## OSXCross linker fix

PowerPC `bl` instructions only reach ±16 MB. Once the code section of a build grows past that, which Godot does easily, ld64 has to insert *branch islands*: small stubs placed within range that jump on to the real target. ld64-253.9, the version shipped with OSXCross's cctools-port, gets this wrong when the branch target is a symbol plus an offset.

`misc/ld64-253.9-ppc-branch-island-addend.patch` fixes both:

- **Last island in a chain:** the island that jumps to the real target now includes the offset (`cctools/ld64/src/ld/passes/branch_island.cpp`).
- **Original call:** its offset is cleared once it has been redirected to an island.

**This patch is needed for Mac OS X 10.4 builds under OSXCross to succeed.** Apply it to the cctools-port source your OSXCross toolchain uses, then rebuild ld64:

```
cd <cctools-port>
patch -p1 < ld64-253.9-ppc-branch-island-addend.patch
make install
```
