# Builds bin\BeforeEmpty.exe (static, no DLL dependencies).
# Needs an llvm-mingw clang++ whose sysroot includes the C++/WinRT headers (winrt/Windows.*.h).
# The toolchain bundled with Windhawk (C:\Program Files\Windhawk\Compiler) works as-is.
# Usage: .\build.ps1 [-Clang <path to clang++.exe>]   (or set $env:BEFOREEMPTY_CLANG)
param([string]$Clang)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$candidates = @($Clang, $env:BEFOREEMPTY_CLANG, 'C:\Program Files\Windhawk\Compiler\bin\clang++.exe')
$onPath = Get-Command clang++ -ErrorAction SilentlyContinue; if ($onPath) { $candidates += $onPath.Source }
$cxx = $candidates | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $cxx) { throw 'clang++ not found. Pass -Clang <path> or set BEFOREEMPTY_CLANG (llvm-mingw with C++/WinRT headers).' }
New-Item -ItemType Directory -Force "$here\bin" | Out-Null
& $cxx --target=x86_64-w64-windows-gnu -std=c++23 -Os -DNDEBUG -DUNICODE -D_UNICODE -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 `
  -ffunction-sections -fdata-sections -Wno-unknown-pragmas -Wno-logical-op-parentheses `
  -mwindows -municode -static -static-libgcc -static-libstdc++ "-Wl,--gc-sections" -s `
  -o "$here\bin\BeforeEmpty.exe" "$here\src\main.cpp" `
  -lgdiplus -lgdi32 -luser32 -lshell32 -ldwmapi -lole32 -ladvapi32 -lshcore -lwindowsapp -lruntimeobject `
  -lhid -lsetupapi -luiautomationcore -loleaut32 -luuid -ld2d1 -ldwrite -lcomctl32 -luxtheme
if ($LASTEXITCODE -ne 0) { throw "build failed ($LASTEXITCODE)" }
Get-Item "$here\bin\BeforeEmpty.exe" | Select-Object Name, Length
