# Builds FPP for Windows (x64): src\fppd.exe, src\fpp.exe, src\fppmm.exe,
# src\fsequtils.exe, src\fpp-frontdoor.exe and src\fpp-crashreport.exe.
#
#   powershell -ExecutionPolicy Bypass -File SD\Windows-App\build-fpp.ps1 [-Clean] [-Deps FOLDER]
#
# It needs Visual Studio 2026 with "Desktop development with C++", which
# brings CMake and Ninja, and git.  The prebuilt libraries are downloaded, unless
# -Deps names a folder that has them.
param([switch]$Clean, [string]$Deps)
$ErrorActionPreference = 'Stop'

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = if (Test-Path $vswhere) {
    & $vswhere -latest -products * -version '[18.0,)' -property installationPath `
        -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 Microsoft.VisualStudio.Component.VC.CMake.Project
}
if (-not $vs) { throw 'Visual Studio 2026 with C++ and CMake was not found' }
# vcvars64.bat sets up the environment of the cmd.exe that runs it: copy it here.
cmd /c "`"$vs\VC\Auxiliary\Build\vcvars64.bat`" >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($matches[1])" $matches[2] }
}

if (-not $Deps) { $Deps = & "$PSScriptRoot\..\desktop-deps\fetch.ps1" }
$src = (Resolve-Path "$PSScriptRoot\..\..\src\win32").Path
$build = "$src\build"
if ($Clean -and (Test-Path $build)) { Remove-Item $build -Recurse -Force }

cmake -S $src -B $build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo "-DFPP_DEPS=$($Deps -replace '\\', '/')"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
cmake --build $build -- -k 0 # every error, not just the first
exit $LASTEXITCODE
