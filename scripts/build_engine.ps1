$ErrorActionPreference = 'Stop'
$dir = Split-Path -Parent $PSScriptRoot
$zig = if (Test-Path "$dir\tools\zig\zig.exe") { "$dir\tools\zig\zig.exe" } else { "zig" }
$jpg = "$dir\third_party\jpeg-9f"
$build = "$dir\build"
New-Item -ItemType Directory -Force -Path $build | Out-Null

if (-not (Test-Path $jpg)) {
    throw "未找到 libjpeg-9f 源码目录：$jpg，请先下载解压 libjpeg-9f 至 third_party\jpeg-9f"
}

$jpgSrcs = Get-ChildItem "$jpg\j*.c" | Where-Object {
    $_.Name -notmatch '^(jmemdos|jmemmac|jmemansi|jmemname|jpegtran)'
} | ForEach-Object { $_.FullName }

Write-Output "Compiling Windows test binary (build\ritual_win.exe)..."
& $zig cc -O3 -I $jpg -D_CRT_SECURE_NO_WARNINGS "$dir\src\ritual_engine.c" @jpgSrcs -o "$build\ritual_win.exe"
if ($LASTEXITCODE -ne 0) { throw "Windows build failed" }

Write-Output "Compiling WX50 ARMv6 static binary (build\ritual_arm)..."
& $zig cc -target arm-linux-musleabi -mcpu=arm1176jz_s -O3 -static -s -pthread -I $jpg "$dir\src\ritual_engine.c" @jpgSrcs -o "$build\ritual_arm"
if ($LASTEXITCODE -ne 0) { throw "ARMv6 build failed" }

Copy-Item "$build\ritual_arm" "$dir\sdcard_kit\MFILM\RITUAL.BIN" -Force
Get-Item "$build\ritual_win.exe", "$build\ritual_arm", "$dir\sdcard_kit\MFILM\RITUAL.BIN" | Select-Object Name, Length | Format-Table -AutoSize
