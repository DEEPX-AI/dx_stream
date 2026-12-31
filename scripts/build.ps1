# Build DX-Stream from this checkout on Windows x64. Run scripts\install_build_deps.ps1 first.
# Usage: scripts\build.ps1 [-Debug] [-Clean] [-Tests|-BuildTests] [-Install] [-Uninstall] [-Jobs N]
#                          [-Prefix DIR] [-D <opt>=<val>[,...]] [-D<opt>=<val>]... [-VcpkgRoot DIR] [-CheckOnly] [-Plan]
#   (none)      configure (first run) and compile in build\ (VS2022 x64 /MD)
#   -Debug      debug build in build-debug\
#   -Clean      delete the build directory first
#   -Tests      build and run the unit tests (some need an NPU)
#   -BuildTests build the unit tests without running them
#   -Prefix DIR install prefix, plugins to DIR\lib\gstreamer-1.0 (kept in the build directory);
#               -Dprefix=DIR does the same and wins, -Dplugindir=DIR overrides the plugin dir
#   -D <opt>=<val>  meson option, applied last on setup and reconfigure, e.g. -D dxrt=enabled,tests=true
#               or -Ddxrt=enabled -Dtests=true (repeatable; PowerShell takes -D <x> only once) (meson_options.txt)
#   -Install    install to -Prefix (must end in \DX-Stream; default C:\Program Files\DEEPX\DX-Stream; admin), then check it loads
#   -Uninstall  remove what -Install installed (needs the same build directory)
#   -Jobs N     parallel compile jobs (default: all cores)
#   -CheckOnly  check the tools and libraries, build nothing
#   -Plan       print the commands, run nothing
# GStreamer finds the installed plugin through GST_PLUGIN_PATH=<prefix>\lib\gstreamer-1.0 and
# needs <prefix>\bin on PATH; the MSI sets both, -Install only prints them.
param(
    [switch]$Debug, [switch]$Clean, [switch]$Tests, [switch]$BuildTests, [switch]$Install, [switch]$Uninstall,
    [int]$Jobs = 0, [string]$Prefix = '', [string[]]$D = @(), [string]$VcpkgRoot = '', [switch]$CheckOnly, [switch]$Plan
)
. (Join-Path $PSScriptRoot 'common.ps1')

# -D a=b,c=d binds $D; -Da=b lands in $args (-Da=C:\x as '-Da=C:', '\x'). All become -Da=b, in order.
$extra = @()
for ($i = 0; $i -lt $args.Count; $i++) {
    $a = "$($args[$i])"
    if ($a -notmatch '^-D.+=') { Die "unknown option $a (see the Usage header)" }
    if ($a.EndsWith(':') -and $i + 1 -lt $args.Count) { $i++; $a += "$($args[$i])" }
    $extra += $a
}
$MesonD = @(@($D) + $extra | Where-Object { $_ } | ForEach-Object { '-D' + ($_ -replace '^-D', '') })
# the last -Dprefix wins over -Prefix, so plugindir follows it
$p = @($MesonD | Where-Object { $_ -like '-Dprefix=*' }) | Select-Object -Last 1
if ($p) { $Prefix = $p.Substring(9); $MesonD = @($MesonD | Where-Object { $_ -notlike '-Dprefix=*' }) }
$PrefixGiven = [bool]$Prefix
if ($Install -and $Uninstall) { Die '-Install and -Uninstall together' }
if (-not $Prefix) { $Prefix = $DefaultPrefix }
$Prefix = [IO.Path]::GetFullPath($Prefix).TrimEnd('\')
# install/uninstall write and delete inside the prefix: refuse shared folders like C:\Program Files\DEEPX
if (($Install -or $Uninstall) -and (Split-Path -Leaf $Prefix) -ne 'DX-Stream') { Die "-Prefix must end in \DX-Stream (got $Prefix)" }
$type = 'release'; $dir = 'build'
if ($Debug) { $type = 'debug'; $dir = 'build-debug' }
$B = Join-Path $DxsRoot $dir
$PluginDir = Join-Path $Prefix 'lib\gstreamer-1.0'
$VcpkgRoot = Get-VcpkgRoot $VcpkgRoot
$Inst = Join-Path $VcpkgRoot "installed\$Triplet"
$opts = Join-Path $B 'meson-info\intro-buildoptions.json'
$CfgPrefix = if (Test-Path -LiteralPath $opts) { ((Get-Content -Raw -LiteralPath $opts | ConvertFrom-Json) | Where-Object { $_.name -eq 'prefix' }).value.TrimEnd('\') } else { $null }
if ($Uninstall -and $CfgPrefix -and $CfgPrefix -ne $Prefix) { Die "$B was installed to $CfgPrefix, not $Prefix" }
$Manifest = Join-Path $B 'dxs-runtime-dlls.txt'
$Ours = @(Get-Content -LiteralPath $Manifest -ErrorAction SilentlyContinue | Where-Object { $_.StartsWith("$Prefix\", 'OrdinalIgnoreCase') })

if ($Uninstall) {
    if (-not (Test-Path -LiteralPath (Join-Path $B 'meson-logs\install-log.txt'))) { Die "no install log in $B; remove $Prefix by hand" }
    Invoke-Step 'ninja' @('-C', $B, 'uninstall')
    if (-not $Plan) {
        foreach ($f in $Ours) { Remove-Item -LiteralPath $f -ErrorAction SilentlyContinue }
        Remove-Item -LiteralPath $Manifest -ErrorAction SilentlyContinue
        if (Test-Path -LiteralPath $Prefix) {
            Get-ChildItem -LiteralPath $Prefix -Recurse -Directory | Sort-Object { $_.FullName.Length } -Descending |
                Where-Object { -not (Get-ChildItem -LiteralPath $_.FullName -Force) } | Remove-Item
            if (-not (Get-ChildItem -LiteralPath $Prefix -Force)) { Remove-Item -LiteralPath $Prefix }
        }
        Write-Output 'uninstalled'
    }
    exit 0
}

# checks
$gst = Get-Gst -Devel
Use-BuildEnv $gst $VcpkgRoot
foreach ($t in 'meson', 'ninja', 'pkg-config', 'cmake', 'git') {
    if (-not (Get-Command $t -ErrorAction SilentlyContinue)) { Die "$t not found; run scripts\install_build_deps.ps1" }
}
if ([version](meson --version) -lt [version]'1.0') { Die "meson $(meson --version) < 1.0; run scripts\install_build_deps.ps1" }
if (-not (Get-VsPath)) { Die 'Visual Studio 2022 with the C++ x64 tools not found; run scripts\install_build_deps.ps1' }
& pkg-config --exists nlohmann_json
if ($LASTEXITCODE -ne 0) { Die "nlohmann_json not found (vcpkg $Inst or PKG_CONFIG_PATH); run scripts\install_build_deps.ps1" }
foreach ($m in 'libmosquitto', 'rdkafka') {
    & pkg-config --exists $m
    if ($LASTEXITCODE -ne 0) { Warn "$m not found: its dxmsgbroker module is not built" }
}
if ($CheckOnly) { Write-Output "ok: GStreamer $(Get-GstVersion $gst) in $gst, vcpkg $Inst, VS $(Get-VsPath)"; exit 0 }

if ($Clean -and (Test-Path -LiteralPath $B)) { if ($Plan) { Write-Output "Remove-Item -Recurse -LiteralPath $B" } else { Remove-Item -Recurse -Force -LiteralPath $B } }
$testOpt = if ($Tests -or $BuildTests) { 'true' } else { 'false' }
if (-not (Test-Path -LiteralPath (Join-Path $B 'build.ninja'))) {
    Invoke-Step 'meson' (@('setup', $B, $DxsRoot, '--vsenv', "--buildtype=$type", "--prefix=$Prefix", '--libdir=lib',
        "-Dplugindir=$PluginDir", "-Dtests=$testOpt", "--cmake-prefix-path=$Inst") + $MesonD)
} else {
    $cfg = @()
    if ($Tests -or $BuildTests) { $cfg += '-Dtests=true' }
    if (($Install -or $PrefixGiven) -and $CfgPrefix -ne $Prefix) { $cfg += "--prefix=$Prefix", "-Dplugindir=$PluginDir" }
    $cfg += $MesonD
    if ($cfg) { Invoke-Step 'meson' (@('configure', $B) + $cfg) }
}
$jarg = @(); if ($Jobs -gt 0) { $jarg = @('-j', "$Jobs") }
Invoke-Step 'meson' (@('compile', '-C', $B) + $jarg)

if ($Tests) {
    $env:PATH = "$(Join-Path $B 'src\meta');$env:PATH"
    Use-IsolatedGst $gst (Join-Path $B 'src\core') (Join-Path $B 'gst-registry.bin')
    Invoke-Step 'meson' (@('test', '-C', $B, '--print-errorlogs') + $jarg)
}

if ($Install) {
    if (-not $Plan -and $Prefix.StartsWith($env:ProgramFiles) -and -not (Test-Admin)) { Die "installing to $Prefix needs an administrator shell" }
    Invoke-Step 'meson' @('install', '-C', $B, '--no-rebuild', '--quiet')
    # vcpkg DLLs our binaries import (same list as the MSI) and their licenses
    $bin = Join-Path $Prefix 'bin'
    $files = if ($Plan) { @() } else { Get-RuntimeFiles $Prefix $Inst }
    $copied = foreach ($f in $files) {
        $dst = Join-Path $Prefix $f[1]
        if ((Test-Path -LiteralPath $dst) -and $Ours -notcontains $dst) { Warn "$dst exists and is not ours; left as is"; continue }
        New-Item -ItemType Directory -Force (Split-Path -Parent $dst) | Out-Null
        Copy-Item -LiteralPath $f[0] $dst -Force; $dst
    }
    if ($Plan) { exit 0 }
    foreach ($f in $Ours) { if ($copied -notcontains $f) { Remove-Item -LiteralPath $f -ErrorAction SilentlyContinue } }
    @($copied) | Sort-Object -Unique | Set-Content -LiteralPath $Manifest
    $env:PATH = "$bin;$env:PATH"
    Use-IsolatedGst $gst $PluginDir (Join-Path $B 'gst-registry-install.bin')
    $got = & (Join-Path $gst 'bin\gst-inspect-1.0.exe') dxstream 2>$null | Select-String '^\s*Filename\s+(.+)$' | Select-Object -First 1
    $want = Join-Path $PluginDir 'gstdxstream.dll'
    if (-not $got -or $got.Matches[0].Groups[1].Value.Trim() -ne $want) { Die "GStreamer did not load $want (got: $got)" }
    Write-Output "installed to $Prefix. To use it, add to the environment:"
    Write-Output "  GST_PLUGIN_PATH=$PluginDir"
    Write-Output "  PATH=$bin;..."
}

# dxrt=auto builds without DX-RT and says nothing; dxinfer then fails at run time with "backend load failed"
if (-not $Plan -and -not (Test-Path -LiteralPath (Join-Path $B 'src\modules\dxs-dxrt.dll'))) {
    Warn ("DX-RT v2 not found, so dxs-dxrt.dll was not built and dxinfer has no default backend (infer-backend=auto fails with 'backend load failed'). " +
        "Install the DX-RT v2 MSI or put C:\Program Files\DEEPX\Runtime\bin on PATH, then run scripts\build.ps1 -Clean.")
}
