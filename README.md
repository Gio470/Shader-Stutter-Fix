# Shader Stutter Fix

Fixes the 1-3 second freezes in **Minecraft Bedrock on Android** with **Vibrant Visuals** on.

Minecraft keeps rebuilding the same shaders while you play, which freezes the game every 10-30 seconds. This Zygisk module saves the built shaders and reuses them, so the rebuilds take under a millisecond.

[![Comparison video: without the fix (top) the game freezes, with it (bottom) it does not](media/showcase.jpg)](media/showcase.mp4)

[Watch the comparison video](media/showcase.mp4) (top: without, bottom: with).

| 4 min of play, Vibrant Visuals | Without | With |
|---|---|---|
| Freezes over 0.5 s | 9 | 0 |
| Worst frame | 3.6 s | 0.2 s |

Tested on a Red Magic 10 Pro (Snapdragon 8 Elite), Android 16, Minecraft 1.26.66.1. Reports from other devices are welcome.

## Install

Needs a rooted arm64 phone with **Zygisk** (Magisk, or KernelSU / APatch with Zygisk Next, ReZygisk or YukiZygisk). LSPosed will not work: Minecraft's anti-tamper crashes the game with LSPosed modules.

1. Download `ShaderStutterFix-zygisk.zip` from [Releases](https://github.com/Gio470/shader-stutter-fix/releases).
2. Install it in your root manager and reboot.
3. Play. The first world load still freezes while the cache is built; after that it is smooth.

To remove, uninstall the module and reboot.

## Troubleshooting

Run `adb logcat -s ShaderStutterFix` before opening Minecraft. You should see `hooks ready` and `loaded cache`.

To turn it off without uninstalling: `adb shell setprop debug.shaderstutterfix.mode off`, then restart Minecraft. Other values: `clear` (delete the cache), `noskip`, `nodisk`. `debug.shaderstutterfix.stats 1` logs FPS and freezes.

## Build

Needs the Android NDK (r26+) and Python. Run `.\build.ps1` on Windows, or `ANDROID_NDK_HOME=/path/to/ndk ./build.sh` on Linux/macOS.

## License

[GPL-3.0](LICENSE). `native/zygisk.hpp` is from [topjohnwu/zygisk-module-sample](https://github.com/topjohnwu/zygisk-module-sample) (ISC).
