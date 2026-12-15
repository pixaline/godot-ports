# Godot-Ports 3.6.3 for legacy systems

Godot-Ports is a customized version of Godot 3.6.3 that attempts to bring Godot to a variety of older, unsupported hardware and systems. This branch is made to continuously merge the changes in each of the sub-projects, with the idea that it can be applied on to another Godot 3 based engine of your choice to conveniently add lots of new export targets. Feel free to explore the various sub-projects below to get an idea of what's being done. I strive to test everything on real hardware.

# Sub-projects

- Mac OS X Tiger/Leopard ([ppc branch](../../tree/ppc)) - a port for Mac OS X Tiger and up with graceful fallbacks, compilable with OSXCross.
- Windows XP ([xp branch](../../tree/xp)) - a port for Windows XP and up, compilable with either MinGW or w64devkit.
- Playstation Portable ([psp branch](../../tree/psp)) - a port for the PSP 2000 and up (64 MB models) with required rendering through GLFF.
- GLFF video driver ([glff branch](../../tree/glff)) - a OpenGL 1.2+ video driver for for running fixed-function graphics on early 2000's graphics hardware. It falls back gracefully on missing features and has project settings to customize the features supported.
- Optimizations ([opts branch](../../tree/opts)) - optimizations made to the engine to improve performance, lower the memory footprint and reducing the size of runtime assets. Also includes an export budget control to cut down the size of exported assets.

# Integrating

This example is based on Godot 3.6.3. It should merge into other Godot 3 based engines too, though forks that have drifted further from 3.6.3 may need some conflict resolution.

```sh
# from your godot 3 engine's git folder
git remote add legacy https://github.com/pixaline/godot-ports.git
git fetch legacy

# everything:
git merge legacy/ports # this branch

# or only what you need, for example the PSP port:
git merge legacy/glff
git merge legacy/opts
git merge legacy/psp
```

When merging branches one by one, there may be conflicts.

# Contributing

I don't mind pull requests! Please make one and be mindful of which type of improvement goes where - platform specific improvements goes to their respective branches, and if your changes also touches glff or opts - please mention and link related PRs. AI contributed help is appreciated, but you should communicate to me as yourself.

# About

These ports were motivated by my desire to run my game, [Kemoverse Online](https://kemze.net), on real retro hardware.

Have fun! Amina / «kemze»

