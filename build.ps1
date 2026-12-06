# Builds Shader Stutter Fix as a Zygisk module zip (Windows).
# Needs: Android NDK (set ANDROID_NDK_HOME, or installed via Android Studio), Python.
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot

$ndk = $env:ANDROID_NDK_HOME
if (-not $ndk) {
  $ndkDir = "$env:LOCALAPPDATA\Android\Sdk\ndk"
  if (Test-Path $ndkDir) { $ndk = (Get-ChildItem $ndkDir -Directory | Sort-Object Name | Select-Object -Last 1).FullName }
}
if (-not $ndk) { throw "Android NDK not found. Set ANDROID_NDK_HOME." }
$clang = "$ndk\toolchains\llvm\prebuilt\windows-x86_64\bin\clang++.exe"
if (-not (Test-Path $clang)) { throw "clang++ not found at $clang" }

$out = "$root\build"
if (Test-Path $out) { Remove-Item -Recurse -Force $out }
New-Item -ItemType Directory -Force "$out\zygisk" | Out-Null

Write-Host "== native library"
& $clang --target=aarch64-linux-android29 -std=c++17 -O2 -fPIC -shared -fvisibility=hidden `
  -static-libstdc++ -Wall -Wextra -Wno-unused-parameter `
  -o "$out\zygisk\arm64-v8a.so" "$root\native\main.cpp" `
  -llog -ldl '-Wl,-z,max-page-size=16384' '-Wl,--gc-sections' '-Wl,--exclude-libs,ALL' -s
if ($LASTEXITCODE -ne 0) { throw "clang failed" }

Write-Host "== zip"
$zip = "$root\ShaderStutterFix-zygisk.zip"
python -I -c @"
import sys, zipfile
zpath, prop, so = sys.argv[1:4]
with zipfile.ZipFile(zpath, 'w', zipfile.ZIP_DEFLATED) as z:
    z.write(prop, 'module.prop')
    z.write(so, 'zygisk/arm64-v8a.so')
"@ $zip "$root\module.prop" "$out\zygisk\arm64-v8a.so"
if ($LASTEXITCODE -ne 0) { throw "zip failed" }
Write-Host "== built $zip"
