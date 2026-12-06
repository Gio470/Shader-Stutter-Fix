#!/usr/bin/env bash
# Builds Shader Stutter Fix as a Zygisk module zip (Linux / macOS / Git Bash).
# Needs: Android NDK (set ANDROID_NDK_HOME, r26 or newer), python3 or zip.
set -euo pipefail

root="$(cd "$(dirname "$0")" && pwd)"
ndk="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-}}"
if [ -z "$ndk" ]; then
  echo "Set ANDROID_NDK_HOME to your Android NDK path" >&2
  exit 1
fi
clang=$(ls "$ndk"/toolchains/llvm/prebuilt/*/bin/clang++* 2>/dev/null | head -n1)
[ -n "$clang" ] || { echo "clang++ not found in $ndk" >&2; exit 1; }

out="$root/build"
rm -rf "$out"
mkdir -p "$out/zygisk"

echo "== native library"
"$clang" --target=aarch64-linux-android29 -std=c++17 -O2 -fPIC -shared -fvisibility=hidden \
  -static-libstdc++ -Wall -Wextra -Wno-unused-parameter \
  -o "$out/zygisk/arm64-v8a.so" "$root/native/main.cpp" \
  -llog -ldl -Wl,-z,max-page-size=16384 -Wl,--gc-sections -Wl,--exclude-libs,ALL -s

echo "== zip"
cp "$root/module.prop" "$out/module.prop"
zipfile="$root/ShaderStutterFix-zygisk.zip"
rm -f "$zipfile"
if command -v zip >/dev/null 2>&1; then
  (cd "$out" && zip -q -r "$zipfile" module.prop zygisk)
else
  py=""
  for c in python3 python; do
    if command -v "$c" >/dev/null 2>&1 && "$c" -c "import zipfile" >/dev/null 2>&1; then py="$c"; break; fi
  done
  [ -n "$py" ] || { echo "Need zip or python3 to create the module zip" >&2; exit 1; }
  "$py" - "$zipfile" "$out" <<'EOF'
import sys, zipfile, os
zpath, out = sys.argv[1:3]
with zipfile.ZipFile(zpath, 'w', zipfile.ZIP_DEFLATED) as z:
    z.write(os.path.join(out, 'module.prop'), 'module.prop')
    z.write(os.path.join(out, 'zygisk', 'arm64-v8a.so'), 'zygisk/arm64-v8a.so')
EOF
fi
echo "== built $zipfile"
