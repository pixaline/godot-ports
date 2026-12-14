# PSP platform (Godot 3.6)

Export templates for Sony PSP homebrew, built with the PSPDEV toolchain.
Untested: written against the pspsdk/pspdev sources (GCC 15.2 `allegrex-v15.2.0`,
newlib 4.6, binutils 2.44) and Godot 3.6, but never compiled.

## Status (milestone 2: rendering through GLFF)

| Part | State |
|---|---|
| Boot, main loop, GDScript, `.pck` loading | Implemented |
| Rendering | GLFF on `gl_gu` (OpenGL 1.2 subset on sceGu). First version: untested on hardware |
| Audio | sceAudio channel, 16-bit stereo, 44.1 kHz |
| Input | Built-in buttons and analog stick as joypad 0 (Sony layout: Cross = `ui_accept`) |
| `user://` | `<EBOOT folder>/userdata` |
| Threads | `std::thread` via pthread-embedded, 256 KB default stack (see `psp_thread_stack_kb`) |
| Network, IP | None. Core prints one `Condition "!_create" is true` error at startup (no IP implementation); harmless |
| HOME → Exit | Stops the main loop and exits cleanly |

## Files

| File | Purpose |
|---|---|
| `detect.py` | Toolchain, flags, options, module defaults |
| `SCsub` | Builds `bin/godot.psp.<target>.elf`, runs `psp-fixup-imports`, packages `bin/godot.psp.<target>.pbp` |
| `godot_psp.cpp` | `main()`, module info, heap/stack sizes, CPU clock, HOME exit callback |
| `gl_gu.h` / `gl_gu.cpp` | The GL 1.2 subset GLFF uses, on sceGu (see the comment at the top of `gl_gu.cpp`) |
| `os_psp.*` | `OS` implementation (time, files via newlib, power, locale, run loop) |
| `audio_driver_psp.*` | Audio output thread |
| `joypad_psp.*` | Controls → Godot joypad events |
| `psp_runtime.c` | `pthread_create` wrapper (stack size for `std::thread`) and 64-bit atomics |
| `export/` | Editor exporter ("PSP" in the export dialog) |
| `logo.png` | Placeholder (copied from `platform/server`); replace with a 32x32 PSP icon |

## 1. Install PSPDEV

Prebuilt toolchain (Linux, macOS, Windows/WSL): download the latest release archive
from <https://github.com/pspdev/pspdev/releases>, unpack it, then:

```sh
export PSPDEV=~/pspdev            # wherever you unpacked it
export PATH="$PATH:$PSPDEV/bin"
psp-gcc --version                 # should print GCC 15.x
```

Or use Docker: `docker run -it -v "$PWD":/src -w /src pspdev/pspdev:latest`
(PSPDEV is preset in the image; install `scons` in it with `pip`).

## 2. Add the platform to your tree

1. Copy `platform/psp/` into your Godot 3.6 tree.
2. `drivers/SCsub`: the GL drivers must not be built for the PSP. Replace

   ```python
   if env["platform"] != "server":
   ```

   with

   ```python
   if env["platform"] not in ["server", "psp"]:
   ```

   (so the PSP gets `drivers/dummy`, like the server platform).
3. Recommended (performance): `Memory::alloc_count` is a 64-bit atomic bumped on
   every allocation. On the PSP that's a mutex lock per `malloc`. Make it 32-bit:
   - `core/os/memory.h`: `static SafeNumeric<uint64_t> alloc_count;` → `static SafeNumeric<uint32_t> alloc_count;`
   - `core/os/memory.cpp`: `SafeNumeric<uint64_t> Memory::alloc_count;` → `SafeNumeric<uint32_t> Memory::alloc_count;`
4. Optional: the `THREAD_LOCAL_UNSUPPORTED` fallback from the `ppc` branch
   (commit 90fee01, `core/os/thread.cpp` hunk). `detect.py` defines it. Without the
   change, `thread_local` still works through GCC's emulated TLS, just slower.

## 3. Build

```sh
scons -j4 platform=psp target=release tools=no \
    optimize=size disable_advanced_gui=yes deprecated=no minizip=no \
    modules_enabled_by_default=no module_gdscript_enabled=yes \
    unwind_tables=no zstd_compressor=no hq2x=no
```

The last three options exist only with the retro-3 patch; drop them without it.
Add `disable_3d=yes` for a smaller 2D-only template.

Output:

- `bin/godot.psp.opt.elf`: unstripped ELF (for addr2line / PSPLink)
- `bin/godot.psp.opt.pbp`: the EBOOT

Use `target=release_debug` for a debug template (`bin/godot.psp.opt.debug.pbp`).

PSP options (`scons platform=psp --help` lists them):

| Option | Default | Meaning |
|---|---|---|
| `psp_title` | `Godot` | Title in the XMB |
| `psp_icon0` / `psp_pic1` | none | ICON0 (144x80 PNG) / PIC1 (480x272 PNG) |
| `psp_memsize` | `1` | PARAM.SFO MEMSIZE; 1 gives a PSP-2000+ its full 64 MB |
| `psp_cpu_mhz` | `333` | CPU clock at startup |
| `psp_main_stack_kb` | `1024` | Main thread stack |
| `psp_thread_stack_kb` | `256` | Stack for `std::thread` threads |
| `psp_heap_reserve_kb` | `4096` | Memory kept out of the heap for thread stacks |
| `psp_gu_list_kb` | `1024` | GE display list; a frame's converted vertices live in it |
| `psp_debug_screen` | `yes` | Print the engine log on screen |
| `psp_prx` | `no` | Package a PRX (needed for PSPLink) |

Don't add `-Wl,--gc-sections`: the PSP linker script doesn't `KEEP()` the
module info and firmware import sections, so the EBOOT wouldn't load.

## 4. Export a project

1. Rebuild your **editor** with this tree; "PSP" then appears under
   *Project → Export → Add…*.
2. Point *Custom Template → Release/Debug* at `godot.psp.opt.pbp` /
   `godot.psp.opt.debug.pbp` (or copy them into the templates folder as
   `psp_release.pbp` / `psp_debug.pbp`).
3. Leave *Embed Pck* off. Export as `EBOOT.PBP`; the editor writes `EBOOT.pck`
   next to it.
4. Copy both files to `ms0:/PSP/GAME/<YourGame>/`.

Keep *Texture Format → S3TC* on: the GE samples DXT directly (once there is a renderer).

## 5. Run

- **PPSSPP:** load `EBOOT.PBP` from that folder. `printf`/engine output also goes to
  PPSSPP's log.
- **Hardware:** PSP-2000/3000/Go on custom firmware (PRO/ARK/LME). A PSP-1000 has
  32 MB and won't fit.

A good first test project: one scene whose script prints a few lines, plays a WAV
on Cross and prints joypad events. Success = text on screen, sound, and input
events in the log.

## Renderer notes (gl_gu)

- Framebuffer RGBA8888 double-buffered, 16-bit depth; stencil is the framebuffer alpha.
- Textures: power of two, max 512, in main RAM. S3TC isn't passed through yet
  (GLFF decompresses), so keep an eye on memory.
- Vertex arrays are converted to the GE format every draw: fine for 2D, slow for
  big 3D meshes until GLFF gets a GE-native mesh path.
- Four lights (GE limit); GLFF lights 4-7 are ignored.
- Sphere-map texgen is approximated from the eye-space normal.
- If every 3D mesh draws inside out, swap `GU_CW`/`GU_CCW` in `apply_cull()`.
- The GE rejects triangles that reach far outside the screen (guard band),
  so huge triangles close to the camera can vanish.

## Likely first-build issues

- GCC 15 may be stricter than the GCC used for desktop builds (missing `<cstdint>`
  in a thirdparty file, new warnings promoted to errors). Fix as they come.
- Link errors for POSIX functions libcglue doesn't provide: add a stub to
  `psp_runtime.c`.
- If `std::thread` reports that threads are unavailable, the toolchain's libstdc++
  wasn't built with POSIX threads; check `psp-g++ -v` for `Thread model: posix`.
