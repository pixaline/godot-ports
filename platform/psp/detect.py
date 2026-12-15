import os
import sys

# Sony PSP (PlayStation Portable) homebrew target, built with the PSPDEV
# toolchain (https://pspdev.github.io). Export templates only (tools=no).


def is_active():
    return True


def get_name():
    return "PSP"


def get_program_suffix():
    return "psp"


def _pspdev():
    return os.environ.get("PSPDEV", "")


def can_build():
    pspdev = _pspdev()
    if pspdev == "":
        return False
    return os.path.isfile(os.path.join(pspdev, "bin", "psp-gcc"))


def get_opts():
    from SCons.Variables import BoolVariable

    return [
        ("psp_title", "Title shown in the PSP XMB (PARAM.SFO)", "Godot"),
        ("psp_icon0", "Optional 144x80 PNG for the XMB icon (ICON0.PNG)", ""),
        ("psp_pic1", "Optional 480x272 PNG for the XMB background (PIC1.PNG)", ""),
        ("psp_fw_version", "Firmware version the EBOOT targets (_PSP_FW_VERSION)", "600"),
        ("psp_memsize", "PARAM.SFO MEMSIZE: 1 = all of a PSP-2000+'s 64 MB", "1"),
        ("psp_cpu_mhz", "CPU clock at startup (222, 266 or 333)", "333"),
        ("psp_main_stack_kb", "Main thread stack in KB", "1024"),
        ("psp_thread_stack_kb", "Default stack in KB for threads created without attributes (std::thread)", "256"),
        ("psp_heap_reserve_kb", "Memory in KB kept out of the malloc heap for thread stacks and the system", "1024"),
        ("psp_gu_list_kb", "GE display list size in KB (vertex data for a frame lives in it)", "1024"),
        BoolVariable("psp_prx", "Package a PRX instead of an ELF (needed for PSPLink debugging)", False),
        BoolVariable("psp_gc_sections", "Drop unreferenced code and data at link time (ELF builds)", True),
        BoolVariable("psp_debug_screen", "Also print the engine log on screen (pspDebugScreen)", True),
        BoolVariable("debug_symbols", "Add debugging symbols to release/release_debug builds", False),
    ]


def get_flags():
    return [
        ("tools", False),
        ("glff", True),
        # Modules that can't work here (no sockets, dlopen, SSE, editor-only)
        # or are too heavy for 32/64 MB. Enable explicitly if needed.
        ("builtin_pcre2_with_jit", False),
        ("module_bullet_enabled", False),
        ("module_denoise_enabled", False),
        ("module_enet_enabled", False),
        ("module_gdnative_enabled", False),
        ("module_lightmapper_cpu_enabled", False),
        ("module_mbedtls_enabled", False),
        ("module_mono_enabled", False),
        ("module_raycast_enabled", False),
        ("module_theora_enabled", False),
        ("module_upnp_enabled", False),
        ("module_vhacd_enabled", False),
        ("module_webm_enabled", False),
        ("module_webrtc_enabled", False),
        ("module_websocket_enabled", False),
        ("module_xatlas_unwrap_enabled", False),
    ]


def _psp_gc_linker_script(pspdev):
    import re
    import subprocess

    out = subprocess.check_output([os.path.join(pspdev, "bin", "psp-ld"), "--verbose"]).decode()
    script = out.split("==================================================")[1]
    kept = 0
    for name in [
        r"\.sceStub\.text",
        r"\.lib\.ent\.top",
        r"\.lib\.ent",
        r"\.lib\.ent\.btm",
        r"\.lib\.stub\.top",
        r"\.lib\.stub",
        r"\.lib\.stub\.btm",
        r"\.rodata\.sceModuleInfo",
        r"\.rodata\.sceResident",
        r"\.rodata\.sceNid",
        r"\.rodata\.sceVstub",
    ]:
        # "  .name   : { *(...) ... }" -> every input pattern inside KEEP().
        pattern = re.compile(r"^(\s*" + name + r"\s*:\s*\{)(.*)(\})\s*$", re.M)
        match = pattern.search(script)
        if not match:
            print("Error: psp-ld's default linker script has no " + name.replace("\\", "") + " section; build with psp_gc_sections=no.")
            sys.exit(255)
        body = re.sub(r"(\*\([^()]*(?:\([^()]*\))?[^()]*\))", r"KEEP(\1)", match.group(2))
        script = script[: match.start()] + match.group(1) + body + match.group(3) + script[match.end() :]
        kept += 1
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "psp_gc_sections.gen.ld")
    with open(path, "w") as f:
        f.write(script)
    return path


def configure(env):
    pspdev = _pspdev()
    if pspdev == "":
        print("PSPDEV is not set. Install the PSPDEV toolchain and export PSPDEV.")
        sys.exit(255)

    if env["tools"]:
        print("The PSP platform only builds export templates. Use tools=no.")
        sys.exit(255)

    env["bits"] = "32"

    ## Toolchain

    env.PrependENVPath("PATH", os.path.join(pspdev, "bin"))
    env["CC"] = "psp-gcc"
    env["CXX"] = "psp-g++"
    env["LINK"] = "psp-g++"
    env["AS"] = "psp-as"
    env["AR"] = "psp-ar"
    env["RANLIB"] = "psp-ranlib"
    env["PROGSUFFIX"] = ".elf"

    ## Build type

    if env["target"] == "release":
        if env["optimize"] == "speed":
            env.Prepend(CCFLAGS=["-O2"])
        elif env["optimize"] == "size":
            env.Prepend(CCFLAGS=["-Os"])
        if env["debug_symbols"]:
            env.Prepend(CCFLAGS=["-g2"])
    elif env["target"] == "release_debug":
        if env["optimize"] == "speed":
            env.Prepend(CCFLAGS=["-O2"])
        elif env["optimize"] == "size":
            env.Prepend(CCFLAGS=["-Os"])
        if env["debug_symbols"]:
            env.Prepend(CCFLAGS=["-g2"])
    elif env["target"] == "debug":
        env.Prepend(CCFLAGS=["-g3"])

    ## Flags

    # -G0: no small-data section; a binary this size overflows the $gp range.
    env.Append(CCFLAGS=["-G0"])
    # int32_t is long here; int and long are both 32-bit, so int*/long* mixups in
    # thirdparty C (pcre2, ...) are harmless. GCC 14+ makes them errors by default.
    env.Append(CFLAGS=["-Wno-error=incompatible-pointer-types"])

    env.Append(CPPPATH=["#platform/psp"])
    env.Append(CPPPATH=[os.path.join(pspdev, "psp", "include"), os.path.join(pspdev, "psp", "sdk", "include")])
    env.Append(LIBPATH=[os.path.join(pspdev, "lib"), os.path.join(pspdev, "psp", "lib"), os.path.join(pspdev, "psp", "sdk", "lib")])

    env.Append(
        CPPDEFINES=[
            "PSP_ENABLED",
            # gl_gu exports the core names for the extensions it advertises
            # (glGenBuffers for ARB_vertex_buffer_object): GLFF may use them.
            "GLFF_DIRECT_EXTENSIONS",
            # FileAccessUnix / DirAccessUnix on top of newlib + libcglue.
            "LIBC_FILEIO_ENABLED",
            # The toolchain is built with --disable-tls (emulated TLS only).
            "THREAD_LOCAL_UNSUPPORTED",
            # newlib's int32_t/uint32_t are long/unsigned long on this target.
            "NEED_LONG_INT",
            # No sockets yet; skips drivers/unix/net_socket_posix.cpp.
            "UNIX_SOCKET_UNAVAILABLE",
            ("_PSP_FW_VERSION", env["psp_fw_version"]),
            ("PSP_CPU_MHZ", env["psp_cpu_mhz"]),
            ("PSP_MAIN_STACK_KB", env["psp_main_stack_kb"]),
            ("PSP_THREAD_STACK_KB", env["psp_thread_stack_kb"]),
            ("PSP_HEAP_RESERVE_KB", env["psp_heap_reserve_kb"]),
            ("PSP_GU_LIST_KB", env["psp_gu_list_kb"]),
        ]
    )
    if env["psp_debug_screen"]:
        env.Append(CPPDEFINES=["PSP_DEBUG_SCREEN_ENABLED"])

    # std::thread can't set a stack size and pthread-embedded's default is
    # 4 KB; psp_runtime.c wraps pthread_create to give such threads
    # psp_thread_stack_kb instead.
    env.Append(LINKFLAGS=["-Wl,--wrap=pthread_create"])
    env.Append(LINKFLAGS=["-Wl,-zmax-page-size=128"])

    # --gc-sections needs the PSP sections kept: the toolchain's default
    # script lists .lib.ent/.lib.stub, .rodata.sceModuleInfo etc. without
    # KEEP(), so the module info and firmware import tables would be
    # discarded. A copy of that script with KEEP() added is generated from
    # psp-ld itself, so it follows the toolchain.
    if env["psp_gc_sections"] and not env["psp_prx"]:
        env.Append(CCFLAGS=["-ffunction-sections", "-fdata-sections"])
        script = _psp_gc_linker_script(pspdev)
        env.Append(LINKFLAGS=["-Wl,--gc-sections", "-Wl,-T," + script])

    if env["psp_prx"]:
        env.Append(LINKFLAGS=["-specs=" + os.path.join(pspdev, "psp", "sdk", "lib", "prxspecs")])
        env.Append(LINKFLAGS=["-Wl,-q,-T" + os.path.join(pspdev, "psp", "sdk", "lib", "linkfile.prx")])

    # Link-time optimization (lto=full; auto means full, thin is LLVM-only).
    # The archives need GCC's wrappers so they keep the LTO objects.
    if env["lto"] == "auto":
        env["lto"] = "full"
    if env["lto"] != "none":
        if env["lto"] == "thin":
            print("ThinLTO needs LLVM; using lto=full.")
            env["lto"] = "full"
        env.Append(CCFLAGS=["-flto"])
        env.Append(LINKFLAGS=["-flto=" + str(env.GetOption("num_jobs"))])
        env["AR"] = "psp-gcc-ar"
        env["RANLIB"] = "psp-gcc-ranlib"

    # libc, libm, pthread, libcglue, utility, rtc, net and user stubs come
    # from psp-gcc's own LIB_SPEC.
    env.Append(LIBS=["pspgu", "pspdebug", "pspdisplay", "pspge", "pspctrl", "pspaudio", "psppower"])
