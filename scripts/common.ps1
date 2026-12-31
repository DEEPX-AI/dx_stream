# Helpers for scripts/*.ps1 (dot-sourced). Windows x64, PowerShell 5.1 or 7.
# Changes environment variables in the current process only.
Set-StrictMode -Version 3
$ErrorActionPreference = 'Stop'

$DxsRoot = Split-Path -Parent $PSScriptRoot
if ((Split-Path -Leaf $PSScriptRoot) -eq 'internal') { $DxsRoot = Split-Path -Parent $DxsRoot }
$GstMin = [version]'1.16.3'
$Triplet = 'x64-windows'
# vcpkg DLLs shipped next to ours (DLL -> ports in it, license from windows\licenses\<port>.txt or vcpkg's
# share\<port>\copyright); must match what our DLLs import. OpenSSL is static (scripts\vcpkg-triplets).
$RuntimeDlls = [ordered]@{ 'mosquitto.dll' = 'mosquitto', 'openssl'; 'pthreadVC3.dll' = 'pthreads'; 'rdkafka.dll' = 'librdkafka', 'openssl'; 'lz4.dll' = 'lz4' }
$VcpkgTriplets = Join-Path $DxsRoot 'scripts\vcpkg-triplets'
$DefaultPrefix = Join-Path $env:ProgramFiles 'DEEPX\DX-Stream'
$ScriptName = Split-Path -Leaf $MyInvocation.PSCommandPath
if (-not (Test-Path variable:Plan)) { $Plan = $false }

function Die($msg) { [Console]::Error.WriteLine("${ScriptName}: $msg"); exit 1 }
function Warn($msg) { [Console]::Error.WriteLine("${ScriptName}: warning: $msg") }

# Runs a native command, or only prints it with -Plan.
function Invoke-Step([string]$exe, [string[]]$argv = @()) {
    $q = ($argv | ForEach-Object { if ($_ -match '\s') { "`"$_`"" } else { $_ } }) -join ' '
    if ($Plan) { Write-Output "$exe $q"; return }
    & $exe @argv
    if ($LASTEXITCODE -ne 0) { Die "$exe $q failed (exit $LASTEXITCODE)" }
}

function Test-Admin {
    $id = [Security.Principal.WindowsIdentity]::GetCurrent()
    (New-Object Security.Principal.WindowsPrincipal $id).IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-VsPath {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
    if (-not (Test-Path -LiteralPath $vswhere)) { return $null }
    $p = & $vswhere -latest -products * -version '[17.0,18.0)' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if ($p) { $p } else { $null }
}

function Get-GstRoot {
    $r = $env:GSTREAMER_1_0_ROOT_MSVC_X86_64
    if (-not $r) {
        $k = Get-ItemProperty 'HKLM:\SOFTWARE\GStreamer1.0\x86_64' -ErrorAction SilentlyContinue
        # InstallDir is the msvc_x86_64 folder in recent installers, its grandparent in older ones
        if ($k -and ($k.PSObject.Properties.Name -contains 'InstallDir')) {
            $r = $k.InstallDir.TrimEnd('\')
            if (-not (Test-Path -LiteralPath (Join-Path $r 'bin'))) { $r = Join-Path $r '1.0\msvc_x86_64' }
        }
    }
    if (-not $r) { $r = Join-Path $env:ProgramFiles 'gstreamer\1.0\msvc_x86_64' }
    $r = $r.Trim().TrimEnd('\')
    if (Test-Path -LiteralPath (Join-Path $r 'bin\gst-inspect-1.0.exe')) { $r } else { $null }
}

function Get-GstVersion($root) {
    $pc = Join-Path $root 'lib\pkgconfig\gstreamer-1.0.pc'
    if (-not (Test-Path -LiteralPath $pc)) { return $null }
    $m = Select-String -Path $pc -Pattern '^Version:\s*(\S+)' | Select-Object -First 1
    if ($m) { [version]$m.Matches[0].Groups[1].Value } else { $null }
}

function Test-GstDevel($root) { Test-Path -LiteralPath (Join-Path $root 'lib\pkgconfig\gstreamer-video-1.0.pc') }

function Get-VcpkgRoot($param) {
    if ($param) { return $param }
    if ($env:DXS_VCPKG_ROOT) { return $env:DXS_VCPKG_ROOT }
    Join-Path $DxsRoot '.deps\vcpkg'
}

function Get-VcRedistVersion {
    $k = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\VisualStudio\14.0\VC\Runtimes\x64' -ErrorAction SilentlyContinue
    if ($k -and $k.Installed -eq 1) { [version]($k.Version.TrimStart('v')) } else { $null }
}

# PATH, PKG_CONFIG_PATH and CMAKE_PREFIX_PATH for meson (this process only).
function Use-BuildEnv($gst, $vcpkg) {
    $inst = Join-Path $vcpkg "installed\$Triplet"
    $env:PATH = "$inst\bin;$gst\bin;$env:PATH"
    $env:PKG_CONFIG_PATH = "$inst\lib\pkgconfig;$inst\share\pkgconfig;$gst\lib\pkgconfig;$env:PKG_CONFIG_PATH".TrimEnd(';')
    $env:CMAKE_PREFIX_PATH = $inst
}

# Load only GStreamer's own plugins plus $pluginDir, with a private registry (this process only).
function Use-IsolatedGst($gst, $pluginDir, $registry) {
    $env:GST_PLUGIN_PATH = $pluginDir
    Remove-Item env:GST_PLUGIN_PATH_1_0 -ErrorAction SilentlyContinue
    $env:GST_PLUGIN_SYSTEM_PATH = Join-Path $gst 'lib\gstreamer-1.0'
    $env:GST_REGISTRY = $registry
}

function Get-Gst([switch]$Devel) {
    $gst = Get-GstRoot
    if (-not $gst) { Die "GStreamer MSVC x86_64 not found; install it from https://gstreamer.freedesktop.org/download/ (set GSTREAMER_1_0_ROOT_MSVC_X86_64)" }
    $v = Get-GstVersion $gst
    if (-not $v -or $v -lt $GstMin) { Die "GStreamer $v in $gst is older than $GstMin" }
    if ($Devel -and -not (Test-GstDevel $gst)) { Die "GStreamer development files missing in $gst; install the 'devel' MSI too" }
    $gst
}

# DX-RT v2 (its own MSI, never shipped with ours). The build finds the CMake package dxrt_v2 through
# the CMake package registry; dxs-dxrt.dll loads dxrt_v2.dll from PATH. Each returns $null if missing.
function Find-DxrtPackage {
    foreach ($k in 'HKLM:\SOFTWARE\Kitware\CMake\Packages\dxrt_v2', 'HKCU:\SOFTWARE\Kitware\CMake\Packages\dxrt_v2') {
        $i = Get-Item -LiteralPath $k -ErrorAction SilentlyContinue
        if (-not $i) { continue }
        foreach ($n in $i.GetValueNames()) { $d = $i.GetValue($n); if ($d -and (Test-Path -LiteralPath $d)) { return $d.TrimEnd('\') } }
    }
    $null
}
function Find-DxrtDll {
    foreach ($d in ($env:PATH -split ';')) { if ($d -and (Test-Path -LiteralPath (Join-Path $d 'dxrt_v2.dll'))) { return $d.TrimEnd('\') } }
    $null
}

function Get-Dumpbin {
    $vs = Get-VsPath
    $d = if ($vs) { Get-ChildItem (Join-Path $vs 'VC\Tools\MSVC\*\bin\Hostx64\x64\dumpbin.exe') -ErrorAction SilentlyContinue | Select-Object -Last 1 }
    if (-not $d) { Die 'dumpbin.exe (Visual Studio 2022 C++ x64 tools) not found' }
    $d.FullName
}

# vcpkg files to ship with the binaries under $root, as (source, path relative to $root) pairs:
# the DLLs they import, followed through vcpkg's bin, and each one's licenses.
# Dies if an import is not in $RuntimeDlls or anything imports an OpenSSL DLL.
function Get-RuntimeFiles($root, $inst) {
    $dumpbin = Get-Dumpbin
    $vbin = Join-Path $inst 'bin'
    $need = @{}
    $todo = New-Object Collections.Queue
    Get-ChildItem -LiteralPath $root -Recurse -File -Include *.dll, *.exe |
        Where-Object { -not (Test-Path -LiteralPath (Join-Path $vbin $_.Name)) } | ForEach-Object { $todo.Enqueue($_.FullName) }
    while ($todo.Count) {
        $f = $todo.Dequeue()
        foreach ($l in (& $dumpbin /nologo /dependents $f)) {
            if ($l -notmatch '^\s+(\S+\.dll)\s*$') { continue }
            $d = $Matches[1]
            if ($d -match '^lib(ssl|crypto)') { Die "$f imports $d; OpenSSL must be static (rerun scripts\install_build_deps.ps1)" }
            if ($need.ContainsKey($d) -or -not (Test-Path -LiteralPath (Join-Path $vbin $d))) { continue }
            $need[$d] = $true
            $todo.Enqueue((Join-Path $vbin $d))
        }
    }
    $extra = @($need.Keys | Where-Object { -not $RuntimeDlls.Contains($_) })
    if ($extra) { Die "our binaries need vcpkg $($extra -join ', '), missing from `$RuntimeDlls in scripts\common.ps1 (add it and check its license)" }
    $ship = @($RuntimeDlls.Keys | Where-Object { $need.ContainsKey($_) })
    foreach ($d in $RuntimeDlls.Keys) { if (-not $need.ContainsKey($d)) { Warn "$d is in `$RuntimeDlls but nothing imports it; not shipped" } }
    foreach ($d in $ship) { , @((Join-Path $vbin $d), "bin\$d") }
    foreach ($p in ($ship | ForEach-Object { $RuntimeDlls[$_] } | Sort-Object -Unique)) {
        $lic = Join-Path $DxsRoot "windows\licenses\$p.txt"
        if (-not (Test-Path -LiteralPath $lic)) { $lic = Join-Path $inst "share\$p\copyright" }
        , @($lic, "share\licenses\dxstream\$p.txt")
    }
}
