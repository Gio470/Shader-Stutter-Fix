<p align="center"><img src="media/logo.svg" alt="Shader Stutter Fix" width="440"></p>

# Shader Stutter Fix

Fixes the 1-3 second freezes in **Minecraft Bedrock on Android** with **Vibrant Visuals** on.

Minecraft keeps rebuilding the same shaders while you play, which freezes the game every 10-30 seconds. This Zygisk module saves the built shaders and reuses them, so the rebuilds take under a millisecond.

![Without the fix (top) the game freezes; with it (bottom) it does not](media/showcase.gif)

Top: without the fix. Bottom: with it. [Full video](media/showcase.mp4) (20 s, download).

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

## Credits

- [Gio470](https://github.com/Gio470): author and testing.
- [Claude](https://claude.ai) by Anthropic: tracked down the cause and wrote the module with Gio470.
- [Frida](https://frida.re): used to trace Minecraft's OpenGL calls and find the shader rebuilds.
- [Magisk](https://github.com/topjohnwu/Magisk) by topjohnwu, for Zygisk. The API header is from [zygisk-module-sample](https://github.com/topjohnwu/zygisk-module-sample).
- [KernelSU Next](https://github.com/KernelSU-Next/KernelSU-Next) and [YukiZygisk](https://github.com/Rouyashiki/YukiZygisk): the root and Zygisk setup it was tested on.
- [Android NDK](https://developer.android.com/ndk) for building, [FFmpeg](https://ffmpeg.org) for the comparison video.
- Logo based on the [HMA-OSS](https://github.com/frknkrc44/HMA-OSS) logo by frknkrc44, lettering in [Fredoka](https://github.com/google/fonts/tree/main/ofl/fredoka).

## License

[GPL-3.0](LICENSE). `native/zygisk.hpp` is from [topjohnwu/zygisk-module-sample](https://github.com/topjohnwu/zygisk-module-sample) (ISC). `media/logo.svg` is derived from the HMA-OSS logo and is under AGPL-3.0.
