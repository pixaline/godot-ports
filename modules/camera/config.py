def can_build(env, platform):
    if platform == "osx":
        # Needs QTKit (10.5+) or AVFoundation (10.7+).
        return env.get("macos_min_version", (10, 13)) >= (10, 5)
    return platform == "windows"


def configure(env):
    pass
