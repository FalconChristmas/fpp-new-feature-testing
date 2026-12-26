# Puts the FPP app for Windows together in a folder, from a built tree: FPP and
# every library and program it needs, so nothing has to be installed.  Then,
# with Inno Setup 6, makes the installer from it.
#
#   powershell -ExecutionPolicy Bypass -File SD\Windows-App\build-app.ps1 [-Out FOLDER] [-Deps FOLDER] [-NoInstaller]
#
# Build FPP first (build-fpp.ps1).  It writes FOLDER\FPP and
# FOLDER\FPP-Setup-<version>.exe; FOLDER is SD\Windows-App\output by default.
param([string]$Out, [string]$Deps, [switch]$NoInstaller)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version 2

$tree = (Resolve-Path "$PSScriptRoot\..\..").Path
if (-not $Out) { $Out = "$PSScriptRoot\output" }
if (-not $Deps) { $Deps = & "$PSScriptRoot\..\desktop-deps\fetch.ps1" }
$Deps = (Resolve-Path $Deps).Path
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$app = "$Out\FPP"
if (Test-Path $app) { Remove-Item $app -Recurse -Force }

function Need($path) { if (-not (Test-Path -LiteralPath $path)) { throw "missing: $path" } }
function CopyTree($from, $to, [string[]]$options = @()) {
    Need $from
    & robocopy $from $to /E /NFL /NDL /NJH /NJS /NP /R:1 /W:1 @options | Out-Null
    if ($LASTEXITCODE -ge 8) { throw "copying $from failed (robocopy $LASTEXITCODE)" }
}
function CopyFiles([string[]]$files, $to) {
    New-Item -ItemType Directory -Force $to | Out-Null
    foreach ($f in $files) { Need $f; Copy-Item -LiteralPath $f $to }
}

# --- FPP's own files ----------------------------------------------------------
# What runs, not the sources.  The UI reads its version from
# www\fppversion.php, which the build wrote; there is no git in the app.
if ([IO.File]::ReadAllText("$tree\scripts\common").Contains("`r")) {
    throw "scripts\common has Windows line endings, which the shell can't run: check the tree out again with git config core.autocrlf false"
}
Need "$tree\www\fppversion.php"
if (-not (Select-String -Quiet -SimpleMatch "define('FPPD_MAX_CHANNELS'" "$tree\www\fppdefines.php")) {
    throw 'www\fppdefines.php holds no defines: build FPP again (build-fpp.ps1 -Clean)'
}
foreach ($d in 'www', 'scripts', 'etc', 'capes') {
    # /XJ: www\virtualdisplay_assets is a link into an appliance's media
    # folder; the front door serves that path from the media folder itself.
    CopyTree "$tree\$d" "$app\fpp\$d" @('/XJ', '/XF', '.git*', '.DS_Store', 'apache2.csp', '/XD', '.git')
}
Remove-Item "$app\fpp\www\virtualdisplay_assets" -Recurse -Force -ErrorAction SilentlyContinue
if (Test-Path "$tree\media") { CopyTree "$tree\media" "$app\fpp\media" @('/XJ') }
CopyFiles @(Get-ChildItem "$tree\LICENSE*" -File | ForEach-Object FullName) "$app\fpp"
# fppd.pdb: without it a crash report has no function names or line numbers.
CopyFiles @('fppd.exe', 'fppd.pdb', 'fpp.exe', 'fppmm.exe', 'fsequtils.exe', 'fpp-frontdoor.exe', 'fpp-crashreport.exe' | ForEach-Object { "$tree\src\$_" }) "$app\fpp\src"
Need "$tree\src\fpp-launcher.exe"
Copy-Item "$tree\src\fpp-launcher.exe" "$app\FPP.exe"

# --- programs and libraries ---------------------------------------------------
CopyFiles @('busybox', 'ffmpeg', 'ffprobe', 'gm', 'jq' | ForEach-Object { "$Deps\bin\$_.exe" }) "$app\bin"
# git, which plugins are installed and updated with.
if (Test-Path "$Deps\git") { CopyTree "$Deps\git" "$app\git" }
$php = 'php.exe', 'php-cgi.exe', 'php8.dll', 'license.txt'
CopyFiles @($php | ForEach-Object { "$Deps\php\$_" }) "$app\php"
# The extensions the front door's php.ini loads (startPhpCgi() in Desktop.cpp)
$exts = 'curl', 'ffi', 'fileinfo', 'gd', 'mbstring', 'openssl', 'sockets', 'sqlite3', 'zip', 'opcache'
CopyFiles @($exts | ForEach-Object { "$Deps\php\ext\php_$_.dll" }) "$app\php\ext"

# The GStreamer plugins fppd's pipelines use, not all 270.
$plugins = -split @'
    coreelements playback typefindfunctions app autodetect
    audioconvert audioresample audiorate audiomixer audioparsers auparse audiofx audiotestsrc volume level interleave
    videoconvertscale videorate videofilter videocrop videoparsersbad videotestsrc compositor overlaycomposition
    deinterlace inter pango debugutilsbad
    isomp4 matroska avi asf ogg vorbis opus opusparse flac wavparse mpg123 lame aiff alaw mulaw apetag id3demux icydemux
    libav dav1d vpx x264 x265 openh264 theora jpeg png multifile mpegtsdemux mpegpsdemux subparse
    soup tcp udp rtp rtpmanager rtpmanagerbad rtsp sdpelem dash hls adaptivedemux2
    wasapi2 wasapi directsound d3d11 d3d mediafoundation
'@
$gst = "$Deps\gstreamer"
$found = @(Get-ChildItem "$gst\lib\gstreamer-1.0\*.dll")
CopyFiles @(foreach ($p in $plugins) {
        $f = $found | Where-Object { $_.BaseName -in "gst$p", "libgst$p" }
        if ($f) { $f.FullName } else { throw "GStreamer has no plugin $p" }
    }) "$app\gstreamer\lib\gstreamer-1.0"
CopyFiles @("$gst\libexec\gstreamer-1.0\gst-plugin-scanner.exe") "$app\gstreamer\libexec\gstreamer-1.0"
CopyFiles @("$gst\lib\gio\modules\gioopenssl.dll") "$app\gstreamer\lib\gio\modules"
if (Test-Path "$gst\etc") { CopyTree "$gst\etc" "$app\gstreamer\etc" }
# The tools FPP's pages and scripts call, and libsoup, which the soup plugin
# loads by name.
CopyFiles @(('gst-inspect-1.0', 'gst-launch-1.0', 'gst-discoverer-1.0', 'gst-device-monitor-1.0' | ForEach-Object { "$gst\bin\$_.exe" }) +
    @(Get-ChildItem "$gst\bin\*soup-3.0*.dll" | ForEach-Object FullName)) "$app\gstreamer\bin"
CopyTree "$Deps\licenses" "$app\licenses"
if (Test-Path "$gst\share\licenses") { CopyTree "$gst\share\licenses" "$app\licenses\gstreamer" }

# --- what those need, and what that needs... ------------------------------------
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vs = & $vswhere -latest -products * -version '[18.0,)' -property installationPath `
    -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64
if (-not $vs) { throw 'Visual Studio 2026 with C++ was not found' }
$dumpbin = Get-ChildItem "$vs\VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe" | Sort-Object { [version]$_.Directory.Parent.Parent.Parent.Name } | Select-Object -Last 1 -ExpandProperty FullName
$crt = Get-ChildItem "$vs\VC\Redist\MSVC\*\x64\*.CRT" -Directory | Sort-Object { [version]$_.Parent.Parent.Name } | Select-Object -Last 1 -ExpandProperty FullName
Need $crt
# Each folder of the app with the folders its libraries come from: PHP's own
# first, since it has some of GStreamer's under the same names.
function Imports([string[]]$files) {
    $list = [IO.Path]::GetTempFileName()
    $files | ForEach-Object { "`"$_`"" } | Set-Content -Encoding Default $list
    & $dumpbin /nologo /dependents "@$list" | ForEach-Object { if ($_ -match '^\s+(\S+\.dll)\s*$') { $matches[1].ToLower() } } | Sort-Object -Unique
    Remove-Item $list
}
function Binaries($dir) { @(Get-ChildItem $dir -Recurse -File | Where-Object { $_.Extension -in '.exe', '.dll' } | ForEach-Object FullName) }
$missing = @{}
function AddImports([string[]]$files, $sources) {
    while ($files) {
        $new = @()
        foreach ($name in Imports $files) {
            if ($name -match '^(api-ms-win-|ext-ms-|vcruntime140|msvcp140|concrt140|vccorlib140)') { continue }
            $have = $false; $from = $null
            foreach ($s in $sources) {
                if (Test-Path "$($s.to)\$name") { $have = $true; break }
                if (Test-Path "$($s.from)\$name") { $from = $s; break }
            }
            if ($have) { continue }
            if ($from) { Copy-Item "$($from.from)\$name" $from.to; $new += "$($from.to)\$name" }
            elseif (-not (Test-Path "$env:SystemRoot\System32\$name")) { $missing[$name] = 1 }
        }
        $files = $new
    }
}
$shared = @{ from = "$Deps\bin"; to = "$app\bin" }, @{ from = "$gst\bin"; to = "$app\gstreamer\bin" }
AddImports (Binaries "$app\php") @(@{ from = "$Deps\php"; to = "$app\php" })
AddImports (@(Binaries "$app\fpp\src") + @(Binaries "$app\bin") + @(Binaries "$app\gstreamer")) $shared
if ($missing.Count) { throw "neither in the libraries nor in Windows: $($missing.Keys -join ', ')" }
# The C++ runtime beside every program: an older one in Windows' own folder
# would be found before one on the PATH.
foreach ($d in "$app\fpp\src", "$app\bin", "$app\php", "$app\gstreamer\bin", "$app\gstreamer\libexec\gstreamer-1.0") {
    CopyFiles @('vcruntime140', 'vcruntime140_1', 'msvcp140', 'msvcp140_1', 'msvcp140_2', 'msvcp140_atomic_wait', 'concrt140' | ForEach-Object { "$crt\$_.dll" }) $d
}

# --- check it -------------------------------------------------------------------
# With nothing but Windows and the app to load from.
$saved = @{}
$check = @{
    PATH                         = "$app\bin;$app\gstreamer\bin;$env:SystemRoot\System32;$env:SystemRoot"
    GST_PLUGIN_SYSTEM_PATH_1_0   = "$app\gstreamer\lib\gstreamer-1.0"
    GST_PLUGIN_SCANNER_1_0       = "$app\gstreamer\libexec\gstreamer-1.0\gst-plugin-scanner.exe"
    GST_REGISTRY_1_0             = "$Out\check-registry.bin"
}
foreach ($k in $check.Keys) { $saved[$k] = [Environment]::GetEnvironmentVariable($k); [Environment]::SetEnvironmentVariable($k, $check[$k]) }
$bad = @()
try {
    $ErrorActionPreference = 'Continue'
    Remove-Item "$Out\check-registry.bin" -ErrorAction SilentlyContinue
    $elements = @(& "$app\gstreamer\bin\gst-inspect-1.0.exe" 2>$null | ForEach-Object { if ($_ -match '^\S+:\s+(\S+):') { $matches[1] } })
    foreach ($e in -split 'appsink appsrc audioconvert audiorate audioresample audiotestsrc autoaudiosink wasapi2sink capsfilter tee queue volume
        decodebin uridecodebin playbin filesrc souphttpsrc videoconvert videoscale videoconvertscale videocrop videorate videotestsrc autovideosink
        d3d11videosink intervideosink intervideosrc errorignore qtdemux matroskademux avdec_h264 avdec_aac mpg123audiodec flacdec vorbisdec opusdec
        jpegenc x264enc x265enc rtspsrc udpsrc udpsink rtph264depay rtph265depay rtpjpegdepay rtpmp2tdepay rtpvrawpay rtpL24pay
        opusenc rtpopuspay rtpopusdepay rtpjitterbuffer') {
        if ($e -notin $elements) { $bad += "GStreamer element $e" }
    }
    foreach ($c in @(@("$app\bin\ffmpeg.exe", '-version'), @("$app\bin\ffprobe.exe", '-version'), @("$app\bin\gm.exe", 'version'), @("$app\bin\jq.exe", '--version'),
            @("$app\git\cmd\git.exe", '--version'), @("$app\bin\busybox.exe", 'true'), @("$app\php\php.exe", '-n', '-v'), @("$app\fpp\src\fpp-frontdoor.exe", '--help'))) {
        if (-not (Test-Path $c[0]) -and $c[0] -like '*\git.exe') { continue } # libraries without one
        & $c[0] $c[1..9] *> $null
        if ($LASTEXITCODE) { $bad += "$(Split-Path -Leaf $c[0]) (exit $LASTEXITCODE)" }
    }
    $ini = @('-n', '-d', "extension_dir=$app\php\ext") + @($exts | Where-Object { $_ -ne 'opcache' } | ForEach-Object { '-d'; "extension=$_" })
    $loaded = @(& "$app\php\php.exe" @ini -m 2>$null)
    foreach ($e in $exts) { if ($e -ne 'opcache' -and $e -notin $loaded) { $bad += "PHP extension $e" } }
} finally {
    $ErrorActionPreference = 'Stop'
    foreach ($k in $saved.Keys) { [Environment]::SetEnvironmentVariable($k, $saved[$k]) }
    Remove-Item "$Out\check-registry.bin" -ErrorAction SilentlyContinue
}
if ($bad) { throw "does not work in the app: $($bad -join ', ')" }

$version = if ([IO.File]::ReadAllText("$tree\www\fppversion.php") -match 'return "([^"]+)"') { $matches[1] } else { throw 'www\fppversion.php names no version' }
"{0}: {1:N0} MB, version {2}" -f $app, ((Get-ChildItem $app -Recurse -File | Measure-Object Length -Sum).Sum / 1MB), $version
if ($NoInstaller) { exit 0 }

# --- the installer --------------------------------------------------------------
$iscc = "${env:ProgramFiles(x86)}\Inno Setup 6\ISCC.exe", "$env:LOCALAPPDATA\Programs\Inno Setup 6\ISCC.exe", "$env:ProgramFiles\Inno Setup 6\ISCC.exe" |
    Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $iscc) { throw 'Inno Setup 6 was not found (winget install JRSoftware.InnoSetup), or use -NoInstaller' }
& $iscc /Q "/DAppDir=$app" "/DAppVersion=$version" "/O$Out" "$PSScriptRoot\FPP.iss"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
Get-ChildItem "$Out\FPP-Setup-*.exe" | Sort-Object LastWriteTime | Select-Object -Last 1 | ForEach-Object { "{0}: {1:N0} MB" -f $_.FullName, ($_.Length / 1MB) }
exit 0
