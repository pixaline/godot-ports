import os
import sys
from methods import detect_darwin_sdk_path, get_compiler_version, is_vanilla_clang


def is_active():
    return True


def get_name():
    return "OSX"


def can_build():
    if sys.platform == "darwin" or ("OSXCROSS_ROOT" in os.environ):
        return True

    return False


def get_opts():
    from SCons.Variables import BoolVariable, EnumVariable

    return [
        ("osx_version", "Minimum macOS version to target, e.g. 10.5 or 10.13 (empty: default for the selected arch)", ""),
        ("osxcross_sdk", "OSXCross SDK version", "darwin14"),
        ("MACOS_SDK_PATH", "Path to the macOS SDK", ""),
        ("cc", "C compiler override (empty: gcc for pre-10.7 targets, else clang natively / 'cc' with OSXCross)", ""),
        ("cxx", "C++ compiler override (empty: g++ for pre-10.7 targets, else clang++ natively / 'c++' with OSXCross)", ""),
        ("linkflags", "Extra linker flags, space separated (e.g. a libatomic path for OSXCross PPC)", ""),
        EnumVariable("use_glad", "Load OpenGL through GLAD (auto: only for 10.7+ targets)", "auto", ("auto", "yes", "no")),
        EnumVariable("macports_clang", "Build using Clang from MacPorts", "no", ("no", "5.0", "devel")),
        BoolVariable("debug_symbols", "Add debugging symbols to release/release_debug builds", True),
        BoolVariable("separate_debug_symbols", "Create a separate file containing debugging symbols", False),
        BoolVariable("use_ubsan", "Use LLVM/GCC compiler undefined behavior sanitizer (UBSAN)", False),
        BoolVariable("use_asan", "Use LLVM/GCC compiler address sanitizer (ASAN))", False),
        BoolVariable("use_lsan", "Use LLVM/GCC compiler leak sanitizer (LSAN))", False),
        BoolVariable("use_tsan", "Use LLVM/GCC compiler thread sanitizer (TSAN))", False),
    ]


def get_flags():
    return []


# Architectures understood by this platform. An empty `arch` means x86_64,
# matching upstream (the binary suffix keeps using `bits` in that case).
_ARCH_INFO = {
    # arch: (bits, -arch value, OSXCross triple prefix, default minimum version)
    "x86_64": ("64", "x86_64", "x86_64", "10.13"),
    "arm64": ("64", "arm64", "arm64", "11.0"),
    "i386": ("32", "i386", "i386", "10.5"),
    "ppc": ("32", "ppc", "powerpc", "10.5"),
    "ppc64": ("64", "ppc64", "powerpc64", "10.5"),
}


def _parse_version(v):
    # Compare versions as integer tuples: float("10.13") < float("10.5").
    return tuple(int(x) for x in str(v).strip().split("."))


def configure(env):
    arch = env["arch"] or "x86_64"
    if arch not in _ARCH_INFO:
        print("Unsupported macOS architecture '%s'. Supported: %s" % (arch, ", ".join(sorted(_ARCH_INFO))))
        sys.exit(255)
    bits, arch_flag, triple, default_version = _ARCH_INFO[arch]

    osx_version = env["osx_version"] or default_version
    version = _parse_version(osx_version)
    if arch == "arm64" and version < (11, 0):
        print("arm64 requires macOS 11.0 or later, raising osx_version to 11.0.")
        osx_version, version = "11.0", (11, 0)

    # Targets older than 10.7 can't use the 3.2 Core profile, modern SDK
    # features or (usually) clang; they need the legacy toolchain paths.
    legacy = version < (10, 7)

    # Exposed for SCsubs/module configs (e.g. camera needs QTKit vs AVFoundation).
    env["macos_min_version"] = version
    env["macos_legacy"] = legacy
    env["strict_std"] = legacy  # See SConstruct: legacy toolchains build with -std=c11/c++14.

    ## Build type

    if env["target"] == "release":
        if env["optimize"] == "speed":  # optimize for speed (default)
            env.Prepend(CCFLAGS=["-O3"])
        elif env["optimize"] == "size":  # optimize for size
            env.Prepend(CCFLAGS=["-Os"])
        if arch in ["x86_64", "i386"]:
            env.Prepend(CCFLAGS=["-msse2"])

        if env["debug_symbols"]:
            env.Prepend(CCFLAGS=["-g2"])

    elif env["target"] == "release_debug":
        if env["optimize"] == "speed":  # optimize for speed (default)
            env.Prepend(CCFLAGS=["-O2"])
        elif env["optimize"] == "size":  # optimize for size
            env.Prepend(CCFLAGS=["-Os"])

        if env["debug_symbols"]:
            env.Prepend(CCFLAGS=["-g2"])

    elif env["target"] == "debug":
        env.Prepend(CCFLAGS=["-g3"])
        env.Prepend(LINKFLAGS=["-Xlinker", "-no_deduplicate"])

    ## Architecture

    env["bits"] = bits

    print("Building for macOS %s+, architecture %s." % (osx_version, arch))
    arch_flags = ["-arch", arch_flag, "-mmacosx-version-min=" + osx_version]
    env.Append(ASFLAGS=arch_flags)
    env.Append(CCFLAGS=arch_flags)
    env.Append(LINKFLAGS=arch_flags)

    if arch in ["ppc", "ppc64"]:
        # PowerPC is big-endian. core/io/resource_format_binary.cpp only
        # byte-swaps bulk PoolVector<int/real> array reads when this is
        # defined; without it, packed scene/resource data (written
        # little-endian, as virtually all real-world Godot files are)
        # gets loaded raw, corrupting every int/float array value.
        env.Append(CPPDEFINES=["BIG_ENDIAN_ENABLED"])
    if arch == "ppc":
        # 32-bit PowerPC has no native 64-bit CAS instruction, so 8-byte
        # std::atomic ops (used by core/os/memory.cpp) are lowered to
        # libatomic calls instead of inline instructions.
        env.Append(LIBS=["atomic"])

    ## Compiler configuration

    # Save this in environment for use by other modules
    if "OSXCROSS_ROOT" in os.environ:
        env["osxcross"] = True

    ccache_path = os.environ.get("CCACHE")

    if not "osxcross" in env:  # regular native build
        if env["macports_clang"] != "no":
            mpprefix = os.environ.get("MACPORTS_PREFIX", "/opt/local")
            mpclangver = env["macports_clang"]
            env["CC"] = mpprefix + "/libexec/llvm-" + mpclangver + "/bin/clang"
            env["CXX"] = mpprefix + "/libexec/llvm-" + mpclangver + "/bin/clang++"
            env["AR"] = mpprefix + "/libexec/llvm-" + mpclangver + "/bin/llvm-ar"
            env["RANLIB"] = mpprefix + "/libexec/llvm-" + mpclangver + "/bin/llvm-ranlib"
            env["AS"] = mpprefix + "/libexec/llvm-" + mpclangver + "/bin/llvm-as"
            env.Append(CPPDEFINES=["__MACPORTS__"])  # hack to fix libvpx MM256_BROADCASTSI128_SI256 define
        else:
            cc = env["cc"] or ("gcc" if legacy else "clang")
            cxx = env["cxx"] or ("g++" if legacy else "clang++")
            if ccache_path is None:
                env["CC"] = cc
                env["CXX"] = cxx
            else:
                env["CC"] = ccache_path + " " + cc
                env["CXX"] = ccache_path + " " + cxx

        detect_darwin_sdk_path("osx", env)
        env.Append(CCFLAGS=["-isysroot", "$MACOS_SDK_PATH"])
        env.Append(LINKFLAGS=["-isysroot", "$MACOS_SDK_PATH"])

    else:  # osxcross build
        root = os.environ.get("OSXCROSS_ROOT", 0)
        basecmd = root + "/target/bin/" + triple + "-apple-" + env["osxcross_sdk"] + "-"

        # Legacy targets need the GCC built by OSXCross' build_gcc.sh.
        cc = basecmd + (env["cc"] or ("gcc" if legacy else "cc"))
        cxx = basecmd + (env["cxx"] or ("g++" if legacy else "c++"))
        if ccache_path is None:
            env["CC"] = cc
            env["CXX"] = cxx
        else:
            # there aren't any ccache wrappers available for OS X cross-compile,
            # to enable caching we need to prepend the path to the ccache binary
            env["CC"] = ccache_path + " " + cc
            env["CXX"] = ccache_path + " " + cxx
        env["AR"] = basecmd + "ar"
        env["RANLIB"] = basecmd + "ranlib"
        env["AS"] = basecmd + "as"
        env.Append(CPPDEFINES=["__MACPORTS__"])  # hack to fix libvpx MM256_BROADCASTSI128_SI256 define

        if legacy:
            # GCC-based legacy toolchains otherwise pick up the host ld/as
            # instead of the cctools ones next to the compiler.
            env.Append(CCFLAGS=["-B" + basecmd])
            env.Append(LINKFLAGS=["-B" + basecmd])
            if bits == "64":
                env.Append(CCFLAGS=["-ld64"])
            if arch in ["i386", "x86_64"]:
                # Newer GCC with an older SDK complains about SDK headers.
                env.Append(CXXFLAGS=["-fpermissive"])

        # Note: tools=yes PPC builds can fail to link with
        # 'bl PPC branch out of range' (the binary exceeds +/-16MB).

    cc_version = get_compiler_version(env) or [-1, -1]
    vanilla = is_vanilla_clang(env)

    # Workaround for Xcode 15 linker bug.
    if not vanilla and cc_version[0] == 15 and cc_version[1] == 0:
        env.Prepend(LINKFLAGS=["-ld_classic"])

    if legacy:
        # Clang enables this by default for Objective-C; old GCC doesn't.
        env.Append(CCFLAGS=["-fobjc-exceptions"])
        # No usable thread_local/__thread on pre-10.7 Darwin toolchains;
        # core/os/thread.cpp and Bullet fall back to uncached/pthread keys.
        env.Append(CPPDEFINES=["THREAD_LOCAL_UNSUPPORTED"])

    if env["linkflags"]:
        env.Append(LINKFLAGS=env.Split(env["linkflags"]))

    ## OpenGL loader

    if env["use_glad"] == "auto":
        env["use_glad"] = not legacy
    else:
        env["use_glad"] = env["use_glad"] == "yes"

    if not env["use_glad"]:
        # drivers/gl_context/SCsub defines this alongside GLAD_ENABLED;
        # without GLAD we still target desktop GL through the system headers.
        env.Append(CPPDEFINES=["GLES_OVER_GL"])

    if env["gles3"] and (legacy or not env["use_glad"]):
        # GLES3 needs the 3.2 Core profile (10.7+) and GLAD's GL3 headers.
        print("GLES3 is not available for this macOS target, building with gles3=no.")
        env["gles3"] = False

    # LTO

    if env["lto"] == "auto":  # LTO benefits for macOS (size, performance) haven't been clearly established yet.
        env["lto"] = "none"

    if env["lto"] != "none":
        if env["lto"] == "thin":
            env.Append(CCFLAGS=["-flto=thin"])
            env.Append(LINKFLAGS=["-flto=thin"])
        else:
            env.Append(CCFLAGS=["-flto"])
            env.Append(LINKFLAGS=["-flto"])

    # Sanitizers

    if env["use_ubsan"] or env["use_asan"] or env["use_lsan"] or env["use_tsan"]:
        env.extra_suffix += "s"

        if env["use_ubsan"]:
            env.Append(CCFLAGS=["-fsanitize=undefined"])
            env.Append(LINKFLAGS=["-fsanitize=undefined"])

        if env["use_asan"]:
            env.Append(CCFLAGS=["-fsanitize=address"])
            env.Append(LINKFLAGS=["-fsanitize=address"])

        if env["use_lsan"]:
            env.Append(CCFLAGS=["-fsanitize=leak"])
            env.Append(LINKFLAGS=["-fsanitize=leak"])

        if env["use_tsan"]:
            env.Append(CCFLAGS=["-fsanitize=thread"])
            env.Append(LINKFLAGS=["-fsanitize=thread"])

    ## Dependencies

    if env["builtin_libtheora"]:
        if arch in ["x86_64", "i386"]:
            env["x86_libtheora_opt_gcc"] = True

    ## Flags

    env.Prepend(CPPPATH=["#platform/osx"])
    env.Append(
        CPPDEFINES=[
            "OSX_ENABLED",
            "UNIX_ENABLED",
            "GLES_ENABLED",
            "APPLE_STYLE_KEYS",
            "COREAUDIO_ENABLED",
            "COREMIDI_ENABLED",
            "GL_SILENCE_DEPRECATION",
        ]
    )
    env.Append(
        LINKFLAGS=[
            "-framework",
            "Cocoa",
            "-framework",
            "Carbon",
            "-framework",
            "OpenGL",
            "-framework",
            "AGL",
            "-framework",
            "AudioUnit",
            "-framework",
            "CoreAudio",
            "-framework",
            "CoreMIDI",
            "-framework",
            "IOKit",
            "-framework",
            "ForceFeedback",
            "-framework",
            "CoreVideo",
        ]
    )

    if version >= (10, 7):
        env.Append(LINKFLAGS=["-framework", "AVFoundation", "-framework", "CoreMedia"])
    elif version >= (10, 5):
        # Camera capture through QTKit (modules/camera/camera_osx.mm).
        env.Append(LINKFLAGS=["-framework", "QTKit"])

    if not env["builtin_zlib"]:
        env.Append(LINKFLAGS=["-lz"])

    env.Append(LIBS=["pthread"])
