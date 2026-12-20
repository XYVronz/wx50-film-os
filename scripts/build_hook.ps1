$ErrorActionPreference = 'Stop'
$dir = Split-Path -Parent $PSScriptRoot
$zig = if (Test-Path "$dir\tools\zig\zig.exe") { "$dir\tools\zig\zig.exe" } else { "zig" }
$libs = "$dir\sony_libs"
$build = "$dir\build"
New-Item -ItemType Directory -Force -Path $build | Out-Null

if (-not (Test-Path "$libs\libsonyc.so")) {
    throw "未找到 $libs\libsonyc.so，请先从 DSC-WX50 固件提取 libc/libdl/libpthread 存根库放至 sony_libs\"
}

Write-Output "Compiling WX50 ARMv6 libritual_hook.so (2-PT_LOAD, zero __aeabi_ undefs)..."
& $zig cc -target arm-linux-gnueabi -mcpu=arm1176jzf_s -msoft-float -shared -fPIC -O2 -Wall -Wextra `
    -fno-stack-protector -fno-unwind-tables -fno-asynchronous-unwind-tables -ffunction-sections -fdata-sections `
    -nostdlib -nodefaultlibs `
    "-Wl,-T,$dir\src\sony_so.ld" "-Wl,--hash-style=sysv" "-Wl,--version-script=$dir\src\hook.map" `
    "-Wl,--gc-sections" "-Wl,-s" "-Wl,-soname,libritual_hook.so" `
    "$dir\src\ritual_hook.c" "$libs\libsonyc.so" "$libs\libsonydl.so" "$libs\libsonypthread.so" `
    -o "$build\libritual_hook.so"
if ($LASTEXITCODE -ne 0) { throw "Hook build failed" }

Copy-Item "$build\libritual_hook.so" "$dir\prebuilt\libritual_hook.so" -Force
Get-Item "$build\libritual_hook.so" | Select-Object Name, Length | Format-Table -AutoSize
