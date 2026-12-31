# Install what scripts\build.ps1 needs on Windows x64. Changes nothing system-wide:
# meson/ninja go to the user's Python (pip --user), mosquitto, librdkafka, eigen3 and nlohmann-json
# to a private vcpkg with OpenSSL linked statically (default <checkout>\.deps\vcpkg, or -VcpkgRoot / DXS_VCPKG_ROOT),
# at the versions pinned by builtin-baseline in <checkout>\vcpkg.json (manifest mode).
# Visual Studio 2022 (C++ x64), GStreamer MSVC x86_64 >= 1.16.3 (runtime + devel), Python 3,
# CMake and Git are checked only; the error says how to install them. DX-RT v2 (its own MSI) is optional
# and checked only: without it dxinfer is built without the dxrt backend.
# -Msi adds what scripts\internal\package.ps1 needs: WiX 5.0.2 as a .NET global tool of the user
# (dotnet tool install --global, into %USERPROFILE%\.dotnet\tools; the .NET SDK is checked only).
# Usage: scripts\install_build_deps.ps1 [-VcpkgRoot DIR] [-Msi] [-NoRevokeCheck] [-CheckOnly] [-Plan]
#   -Msi            also WiX 5.0.2 for the MSI
#   -NoRevokeCheck  download with curl --ssl-no-revoke (networks that block certificate revocation lookups)
#   -CheckOnly      report what is missing, install nothing
#   -Plan           print the commands, run nothing
param([string]$VcpkgRoot = '', [switch]$Msi, [switch]$NoRevokeCheck, [switch]$CheckOnly, [switch]$Plan)
. (Join-Path $PSScriptRoot 'common.ps1')

function Write-DxrtStatus {
    $d = Find-DxrtPackage
    if ($d) { Write-Output "DX-RT v2 found ($d): dxinfer is built with the dxrt backend" }
    else { Warn 'DX-RT v2 not found (install the DX-RT v2 MSI first): dxinfer is built without the dxrt backend' }
    Warn 'DX-VNPU has no Windows release: the V-NPU elements and the vnpu backend are not built'
}
$WixVersion = '5.0.2'
$DotnetTools = Join-Path $env:USERPROFILE '.dotnet\tools'
function Test-Wix { if (-not (Get-Command wix -ErrorAction SilentlyContinue)) { return $false }; $v = & wix --version 2>$null; $LASTEXITCODE -eq 0 -and "$v" -like "$WixVersion*" }

$missing = @()
if (-not (Get-VsPath)) { $missing += 'Visual Studio 2022 with "Desktop development with C++" (winget install Microsoft.VisualStudio.2022.Community)' }
$gst = Get-GstRoot
if (-not $gst) { $missing += "GStreamer MSVC x86_64 >= $GstMin runtime and devel MSIs (https://gstreamer.freedesktop.org/download/)" }
elseif ((Get-GstVersion $gst) -lt $GstMin) { $missing += "GStreamer >= $GstMin (found $(Get-GstVersion $gst) in $gst)" }
elseif (-not (Test-GstDevel $gst)) { $missing += "GStreamer devel MSI (headers and .pc files missing in $gst)" }
$py = Get-Command python -ErrorAction SilentlyContinue
if (-not $py) { $missing += 'Python 3 (winget install Python.Python.3.12)' }
foreach ($t in 'cmake', 'git') {
    if (-not (Get-Command $t -ErrorAction SilentlyContinue)) { $missing += "$t (winget install $(@{cmake='Kitware.CMake'; git='Git.Git'}[$t]))" }
}
if ($Msi -and -not (Get-Command dotnet -ErrorAction SilentlyContinue)) { $missing += '.NET SDK 8 or later, for WiX (winget install Microsoft.DotNet.SDK.8)' }
if ($missing) { Die ("missing, install by hand:`n  " + ($missing -join "`n  ")) }

$VcpkgRoot = Get-VcpkgRoot $VcpkgRoot
$Inst = Join-Path $VcpkgRoot "installed\$Triplet"
$mesonOk = (Get-Command meson -ErrorAction SilentlyContinue) -and ([version](meson --version) -ge [version]'1.0')
$ninjaOk = [bool](Get-Command ninja -ErrorAction SilentlyContinue)
Use-BuildEnv $gst $VcpkgRoot
& pkg-config --exists nlohmann_json 2>$null
$portsOk = ($LASTEXITCODE -eq 0) -and (Test-Path -LiteralPath (Join-Path $Inst 'include\mosquitto.h')) -and
           (Test-Path -LiteralPath (Join-Path $Inst 'include\librdkafka\rdkafka.h')) -and (Test-Path -LiteralPath (Join-Path $Inst 'include\eigen3\Eigen\Core'))
# Kafka SSL needs librdkafka[ssl]; an older install without it is rebuilt
$status = Join-Path $VcpkgRoot 'installed\vcpkg\status'
$sslOk = (Test-Path -LiteralPath $status) -and [bool]((Get-Content -Raw -LiteralPath $status) -split '\r?\n\r?\n' |
    Where-Object { $_ -match "(?m)^Package: librdkafka\r?$" -and $_ -match "(?m)^Feature: ssl\r?$" -and $_ -match "(?m)^Architecture: $Triplet\r?$" -and $_ -match '(?m)^Status: install ok installed' })
if ($portsOk -and -not $sslOk) { Warn "librdkafka in $Inst lacks the ssl feature"; $portsOk = $false }
# OpenSSL must be static (scripts\vcpkg-triplets); one built as DLLs is removed with its dependents and rebuilt
$sslDll = Test-Path -Path (Join-Path $Inst 'bin\libcrypto-*.dll')
if ($sslDll) { Warn "OpenSSL in $Inst is a DLL; mosquitto and librdkafka are rebuilt with static OpenSSL"; $portsOk = $false }
if ($Msi -and $env:PATH -notlike "*$DotnetTools*") { $env:PATH = "$env:PATH;$DotnetTools" }
$wixOk = -not $Msi -or (Test-Wix)
if ($CheckOnly) {
    if (-not $wixOk) { Warn "WiX $WixVersion not found (dotnet tool install --global wix --version $WixVersion)" }
    if (-not $mesonOk) { Warn 'meson >= 1.0 not found' }
    if (-not $ninjaOk) { Warn 'ninja not found' }
    if (-not $portsOk) { Warn "vcpkg packages missing in $Inst" }
    Write-DxrtStatus
    if ($mesonOk -and $ninjaOk -and $portsOk -and $wixOk) { Write-Output 'build dependencies present' } else { exit 1 }
    exit 0
}

if (-not ($mesonOk -and $ninjaOk)) {
    Invoke-Step 'python' @('-m', 'pip', 'install', '--user', '-q', 'meson>=1.0,<1.12', 'ninja')
    if (-not $Plan -and -not (Get-Command meson -ErrorAction SilentlyContinue)) {
        $us = & python -c "import sysconfig; print(sysconfig.get_path('scripts', 'nt_user'))"
        Warn "meson installed in $us; add it to PATH"
    }
}

if (-not (Test-Path -LiteralPath (Join-Path $VcpkgRoot '.vcpkg-root'))) {
    Invoke-Step 'git' @('clone', '-q', 'https://github.com/microsoft/vcpkg', $VcpkgRoot)
}
if (-not $Plan -and -not (Test-Path -LiteralPath (Join-Path $VcpkgRoot '.git'))) {
    Die "$VcpkgRoot is not a git clone of vcpkg; vcpkg.json's builtin-baseline needs one (git clone https://github.com/microsoft/vcpkg)"
}
# vcpkg takes the port versions from its checkout: one older than the baseline is moved to it, with a matching vcpkg.exe
$baseline = (Get-Content -Raw -LiteralPath (Join-Path $DxsRoot 'vcpkg.json') | ConvertFrom-Json).'builtin-baseline'
if (-not $Plan) { & git -C $VcpkgRoot merge-base --is-ancestor $baseline HEAD 2>$null }
$old = $Plan -or $LASTEXITCODE -ne 0
if ($old) {
    Invoke-Step 'git' @('-C', $VcpkgRoot, 'fetch', '-q', 'origin')
    Invoke-Step 'git' @('-C', $VcpkgRoot, 'checkout', '-q', $baseline)
}
$vcpkg = Join-Path $VcpkgRoot 'vcpkg.exe'
if ($old -or -not (Test-Path -LiteralPath $vcpkg)) { Invoke-Step (Join-Path $VcpkgRoot 'bootstrap-vcpkg.bat') @('-disableMetrics') }
# a VCPKG_ROOT of another vcpkg would take over; keep this one private
Remove-Item env:VCPKG_ROOT -ErrorAction SilentlyContinue
$pc = Get-Command pkgconf, pkg-config -ErrorAction SilentlyContinue | Select-Object -First 1
if ($pc) {
    # ports fix up .pc files with pkg-config; without one vcpkg downloads it from msys2 mirrors
    $env:PKG_CONFIG = $pc.Source
    $env:VCPKG_KEEP_ENV_VARS = 'PKG_CONFIG'
}
if ($NoRevokeCheck) {
    $curl = 'x-script,' + (Join-Path $env:SystemRoot 'System32\curl.exe') + ' --ssl-no-revoke -fsSL --connect-timeout 20 --retry 2 -o {dst} {url}'
    # keep an asset cache already configured (docs: offline and CI builds)
    $env:X_VCPKG_ASSET_SOURCES = if ($env:X_VCPKG_ASSET_SOURCES) { "$env:X_VCPKG_ASSET_SOURCES;$curl" } else { "clear;$curl" }
}
# always run: brings an existing install to the baseline versions and rebuilds ports whose triplet changed (OpenSSL DLL -> static)
Invoke-Step $vcpkg @('install', '--triplet', $Triplet, "--x-manifest-root=$DxsRoot", "--overlay-triplets=$VcpkgTriplets",
    "--x-install-root=$(Join-Path $VcpkgRoot 'installed')")

if (-not $wixOk) {
    # another version first: dotnet tool install does not change an installed tool
    if (& dotnet tool list --global | Select-String '^wix\s') { Invoke-Step 'dotnet' @('tool', 'uninstall', '--global', 'wix') }
    $wix = @('tool', 'install', '--global', 'wix', '--version', $WixVersion)
    # without nuget.org: a wix.$WixVersion.nupkg in the NuGet cache (copied from another host) is a local feed
    $cache = Join-Path $env:USERPROFILE '.nuget\packages'
    if (Test-Path -LiteralPath (Join-Path $cache "wix\$WixVersion\wix.$WixVersion.nupkg")) { $wix += '--add-source', $cache, '--ignore-failed-sources' }
    Invoke-Step 'dotnet' $wix
    if (-not $Plan -and -not (Test-Wix)) { Die "wix --version is not $WixVersion after the install" }
}

Write-DxrtStatus
if (-not $Plan) { Write-Output "build dependencies installed (vcpkg $Inst). Next: scripts\build.ps1" }
