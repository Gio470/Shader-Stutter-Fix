# Shader Stutter Fix

A Zygisk module that removes the 1-3 second freezes in **Minecraft Bedrock Edition on Android** when **Vibrant Visuals** is enabled.

## The problem

With Vibrant Visuals on, Minecraft keeps deleting and rebuilding the same set of OpenGL ES shader programs while you play. On the test device every freeze was the game compiling about 30 shaders and linking 36 programs from scratch on the render thread, every 10-30 seconds. Switching Graphics Mode to Fancy avoids it, because Fancy does not rebuild shaders this way.

## How it works

The module runs only inside the Minecraft process and hooks a few OpenGL ES functions:

- **Program cache.** The first time a program is linked, its compiled binary is saved with `glGetProgramBinary`. When the game links an identical program again (same shader sources, attribute bindings and parameters), the binary is loaded with `glProgramBinary` instead. That takes under 1 ms instead of 50-100 ms.
- **Compile skipping.** A shader whose exact source already compiled successfully is not compiled again; the game is told it compiled. If a program using it ever has to be linked normally (cache miss or a binary that fails to load), the shader is compiled for real first.
- **Saved to storage.** The cache is written to `/data/data/com.mojang.minecraftpe/cache/shaderstutterfix.bin`, so it survives restarts. It is discarded automatically when the GPU driver or the Minecraft install changes.
- **Safe fallback.** If a cached binary fails to load, the program is built the normal way and the bad entry is dropped.

It does not modify Minecraft's files, its game logic, or any other app.

## Results

Same world, Vibrant Visuals on, about 4 minutes of play each:

| After the world loaded | Without module | With module |
|---|---|---|
| Freezes over 0.5 s | 9 (2.1-3.6 s each) | 0 |
| Worst frame | 3.6 s | 218 ms |
| Programs served from cache | - | 96% |
| Failed cache loads / visual glitches | - | none |

Tested on a Red Magic 10 Pro (Snapdragon 8 Elite, Adreno 830, Android 16), Minecraft 1.26.66.1. Other devices are untested; reports are welcome.

## Requirements

- Rooted arm64 Android device with **Zygisk** enabled: Magisk with Zygisk on, or KernelSU / KernelSU Next / APatch with a Zygisk provider (for example Zygisk Next, ReZygisk or YukiZygisk).
- Minecraft Bedrock (`com.mojang.minecraftpe`) using its OpenGL ES renderer.

**LSPosed does not work for this.** Minecraft includes Google Play's anti-tamper protection (PairIP), which crashes the game when an LSPosed module is injected into it. This module is a plain Zygisk native module and does not go through LSPosed.

## Install

1. Download `ShaderStutterFix-zygisk.zip` from Releases (or build it, see below).
2. Install it from your root manager (Magisk / KernelSU / APatch), or with `ksud module install ShaderStutterFix-zygisk.zip` on KernelSU.
3. Reboot.
4. Start Minecraft. The first world load still builds shaders once; after that they come from the cache.

To remove it, disable or uninstall the module in your root manager and reboot.

## Checking that it works

Start the log first, then open Minecraft (the startup lines can scroll out of the log buffer if you check later):

```sh
adb logcat -s ShaderStutterFix
```

On start you should see `hooks ready`, then `loaded cache: ...` (or `no cache file yet, created` on the first run, which builds the cache, so expect the usual freezes that first time). A line like `hook glLinkProgram failed` or `cannot relocate` means the GL library on your device has a different layout and that function was left alone.

Optional settings, read when Minecraft starts (set them, then restart Minecraft):

| Property | Values |
|---|---|
| `debug.shaderstutterfix.mode` | unset: everything on. `off`: no hooks. `noskip`: cache only, no compile skipping. `nodisk`: do not save the cache. `clear`: delete the saved cache, then run normally. |
| `debug.shaderstutterfix.stats` | `1`: log FPS and frame spikes every 10 seconds |

```sh
adb shell setprop debug.shaderstutterfix.stats 1
```

## Limitations

- arm64 only, OpenGL ES only.
- The hooks patch the GL entry points in `libGLESv2.so` / `libGLESv3.so`. Each one is checked against the expected instruction pattern before patching; if a future Android version changes it, that hook is skipped (the freezes come back, nothing breaks).
- New areas or effects still cause a short hitch the first time their shaders are built.

## Building

Needs the Android NDK (r26 or newer) and Python.

Windows:

```powershell
.\build.ps1
```

Linux / macOS:

```sh
export ANDROID_NDK_HOME=/path/to/ndk
./build.sh
```

Output: `ShaderStutterFix-zygisk.zip`.

## Files

- `native/main.cpp`: the module (hooks, cache, inline hooker).
- `native/zygisk.hpp`: Zygisk API header from [topjohnwu/zygisk-module-sample](https://github.com/topjohnwu/zygisk-module-sample) (ISC license, unmodified).
- `module.prop`: module metadata.
- `build.ps1`, `build.sh`: build scripts.
- `LICENSE`: GPL-3.0.

## License

Shader Stutter Fix is licensed under the [GNU General Public License v3.0](LICENSE). `native/zygisk.hpp` keeps its original ISC license.
