# Downloads the libraries the Windows app is built with, prebuilt by
# https://github.com/FalconChristmas/fpp-dependencies, and prints the folder
# they are in.  Like fetch.sh, which does this for macOS and updates VERSION.
#
# They go to %FPP_DEPS_CACHE% (default %LOCALAPPDATA%\fpp-dependencies), one
# folder per release, so every checkout shares them.
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue' # drawing it makes the download many times slower

$file = 'fpp-windows-dependencies-x64.zip'
$pins = @{}
foreach ($line in Get-Content "$PSScriptRoot\VERSION") {
    if ($line -match '^(\w+)=(.*)$') { $pins[$matches[1]] = $matches[2].Trim() }
}
$release = $pins['FPP_DEPS_RELEASE']
$want = $pins['FPP_DEPS_SHA256_windows']
if (-not $want) { throw 'VERSION has no checksum for windows' }

$cache = if ($env:FPP_DEPS_CACHE) { $env:FPP_DEPS_CACHE } else { "$env:LOCALAPPDATA\fpp-dependencies" }
# By checksum too: a release's files can be replaced.
$dest = "$cache\$release-windows-$($want.Substring(0, 12))"
if (-not (Test-Path $dest)) {
    $tmp = "$cache\.fetch-$PID"
    New-Item -ItemType Directory -Force "$tmp\out" | Out-Null
    try {
        Write-Host "Downloading $file $release"
        [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
        Invoke-WebRequest -UseBasicParsing -OutFile "$tmp\$file" `
            "https://github.com/FalconChristmas/fpp-dependencies/releases/download/$release/$file"
        $got = (Get-FileHash -Algorithm SHA256 "$tmp\$file").Hash
        if ($got -ne $want) { throw "$file has checksum $got, VERSION says $want" }
        Write-Host 'Unpacking'
        & "$env:SystemRoot\System32\tar.exe" -xf "$tmp\$file" -C "$tmp\out"
        if ($LASTEXITCODE) { throw "could not unpack $file" }
        $top = @(Get-ChildItem "$tmp\out")
        if ($top.Count -ne 1) { throw "$file is not laid out as expected" }
        # Another run may have been quicker.
        try { Move-Item $top[0].FullName $dest } catch { if (-not (Test-Path $dest)) { throw } }
    } finally {
        Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    }
}
$dest
