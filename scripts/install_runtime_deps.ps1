# Check what a source-built DX-Stream (scripts\build.ps1 -Install) needs at run time on Windows x64,
# and install the VC++ 2015-2022 x64 redistributable if it is missing (administrator, system-wide).
# Not needed with the MSI: it checks both and refuses to install without them.
# GStreamer MSVC x86_64 >= 1.16.3 (runtime MSI) is checked only: it is a system-wide install.
# DX-RT v2 (its own MSI; dxinfer's default backend) is checked only: dxrt_v2.dll must be on PATH.
# Usage: scripts\install_runtime_deps.ps1 [-CheckOnly] [-Plan]
param([switch]$CheckOnly, [switch]$Plan)
. (Join-Path $PSScriptRoot 'common.ps1')

$VcRedistMin = [version]'14.30'
$VcRedistUrl = 'https://aka.ms/vs/17/release/vc_redist.x64.exe'

$gst = Get-Gst
$vc = Get-VcRedistVersion
if ($vc -and $vc -ge $VcRedistMin) {
    Write-Output "VC++ redistributable $vc present"
} elseif ($CheckOnly) {
    Warn "VC++ 2015-2022 x64 redistributable >= $VcRedistMin missing ($VcRedistUrl)"
    exit 1
} else {
    if (-not $Plan -and -not (Test-Admin)) { Die 'installing the VC++ redistributable needs an administrator shell' }
    $exe = Join-Path $env:TEMP 'vc_redist.x64.exe'
    if ($Plan) { Write-Output "Invoke-WebRequest $VcRedistUrl -OutFile $exe" }
    else { Invoke-WebRequest $VcRedistUrl -OutFile $exe -UseBasicParsing }
    if ($Plan) { Write-Output "$exe /install /quiet /norestart" }
    else {
        $rc = (Start-Process $exe '/install /quiet /norestart' -Wait -PassThru).ExitCode
        Remove-Item -LiteralPath $exe
        # 1638: a newer version is installed, 3010: reboot needed
        if ($rc -notin 0, 1638, 3010) { Die "vc_redist.x64.exe failed (exit $rc)" }
    }
}
$dxrt = Find-DxrtDll
if ($dxrt) { Write-Output "DX-RT v2 present ($dxrt)" }
else { Warn 'DX-RT v2 not found (dxrt_v2.dll not on PATH; install the DX-RT v2 MSI): dxinfer cannot run inference' }
Warn 'DX-VNPU has no Windows release: the vnpu backend is not available'
Write-Output "runtime dependencies present (GStreamer $(Get-GstVersion $gst) in $gst)"
