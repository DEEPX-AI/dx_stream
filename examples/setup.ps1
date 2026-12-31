# Downloads the example models and sample videos. -Force downloads again.
# Assets go to assets\ next to this script, or to
# %LOCALAPPDATA%\DEEPX\DX-Stream\examples\assets when that folder is read-only (Program Files).
param([switch]$Force)
$ErrorActionPreference = 'Stop'

function Get-AssetsDir {
    $d = Join-Path $PSScriptRoot 'assets'
    if (Test-Path (Join-Path $d 'models')) { return $d }
    try {
        $t = Join-Path $PSScriptRoot '.write-test'
        [IO.File]::WriteAllText($t, '')
        Remove-Item $t
        return $d
    } catch {
        # no LOCALAPPDATA (service account, stripped env): use the temp folder
        $base = if ($env:LOCALAPPDATA) { $env:LOCALAPPDATA } else { [IO.Path]::GetTempPath() }
        return Join-Path $base 'DEEPX\DX-Stream\examples\assets'
    }
}

$MODEL_URL = 'https://sdk.deepx.ai/modelzoo/q-lite-dxnn/2_5_0'
$VIDEO_URL = 'https://sdk.deepx.ai/res/video/sample_videos.tar.gz'
$MODELS = 'mobilenetv1_224x224', 'fastdepth_224x224', 'deeplabv3plus_mobilenetv2_512x512',
          'ssd-mobilenetv2-lite_300x300', 'ulfgfd-rfb_240x320', 'centerpose_repvgg-a0_416x416',
          'yolact_regnet-x800mf_512x512'

function Get-Url($url, $out) {
    & curl.exe -fL --retry 3 -o "$out.part" $url
    if ($LASTEXITCODE) { throw "download failed: $url" }
    Move-Item -Force "$out.part" $out
}

$A = Get-AssetsDir
$modelDir = Join-Path $A 'models'
$videoDir = Join-Path $A 'videos'
New-Item -ItemType Directory -Force $modelDir, $videoDir | Out-Null

foreach ($m in $MODELS) {
    $f = Join-Path $modelDir "$m.dxnn"
    if (-not $Force -and (Test-Path $f) -and (Get-Item $f).Length -gt 0) { continue }
    Write-Host "model: $m"
    Get-Url "$MODEL_URL/$m.dxnn" $f
}

if ($Force -or -not (Get-ChildItem $videoDir -Exclude '*.part', '*.tar.gz')) {
    Write-Host "videos: $VIDEO_URL (about 1.1 GB)"
    $tgz = Join-Path $videoDir 'sample_videos.tar.gz'
    Get-Url $VIDEO_URL $tgz
    & "$env:SystemRoot\System32\tar.exe" -xzf $tgz -C $videoDir
    if ($LASTEXITCODE) { throw "cannot extract $tgz" }
    Remove-Item $tgz
}

Write-Host "assets ready in $A"
