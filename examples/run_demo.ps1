# Runs a DX-Stream demo from the menu, or one task on 1-16 channels. See README.md.
#   run_demo.ps1 [DEMO | TASK] [-n N] [-i INPUT[,INPUT...]] [-b BACKEND] [-Print] [-NoDisplay]
#   DEMO        menu number 0-8 (none: menu, 0 after 10 s)
#   TASK        cls depth seg det face pose inst
#   -n N        channels, 1-16 (default 1)
#   -i INPUT    video file, rtsp://... or cam:N (webcam N); comma separated for more.
#               Inputs go to the channels in turn. Default: the task's sample video.
#   -b BACKEND  dxinfer infer-backend: auto (default), dxrt, vnpu
#   -Print      print the gst-launch-1.0 command instead of running it
#   -NoDisplay  fakesink instead of a window
param(
    [string]$Task = '',
    [int]$n = 0,
    [string[]]$i = @(),
    [string]$b = 'auto',
    [switch]$Print,
    [switch]$NoDisplay
)
$ErrorActionPreference = 'Stop'
$OutW = 1280; $OutH = 720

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

function Die($msg) { [Console]::Error.WriteLine("run_demo.ps1: $msg"); exit 1 }

# task | channels (rtsp: one per URL) | title
$MENU = @(
    'det|1|Object Detection (SSD-MobileNetV2-Lite)'
    'face|1|Face Detection (ULFGFD-RFB)'
    'pose|1|Pose Estimation (CenterPose RepVGG-A0)'
    'inst|1|Instance Segmentation (YOLACT RegNetX-800MF)'
    'seg|1|Semantic Segmentation (DeepLabV3+ MobileNetV2)'
    'depth|1|Depth Estimation (FastDepth)'
    'cls|1|Classification (MobileNetV1)'
    'det|4|Multi-Channel Object Detection'
    'det|rtsp|Multi-Channel Object Detection (RTSP)'
)
$MULTI_VIDEOS = 'cctv-city-road.mov', 'blackbox-city-road.mp4', 'cctv-city-road2.mov', 'blackbox-city-road2.mov'

# model | postprocess library | postprocess-params | dxinfer properties | sample video
$CFG = @{
    cls   = 'mobilenetv1_224x224|libdxpp_cls_topk.so|labels=imagenet|keep-ratio=false|dogs.mp4'
    depth = 'fastdepth_224x224|libdxpp_depth_map.so||keep-ratio=false color-format=bgr|blackbox-city-road.mp4'
    seg   = 'deeplabv3plus_mobilenetv2_512x512|libdxpp_seg_map.so||keep-ratio=false|cctv-city-road.mov'
    det   = 'ssd-mobilenetv2-lite_300x300|libdxpp_det_rows.so|labels=voc|keep-ratio=false|cctv-city-road.mov'
    face  = 'ulfgfd-rfb_240x320|libdxpp_det_rows.so|labels=<face>,score_threshold=0.5,nms_threshold=0.3|keep-ratio=false color-format=bgr|dance-group.mov'
    pose  = 'centerpose_repvgg-a0_416x416|libdxpp_pose_center.so||pad-value=0|dance-group.mov'
    inst  = 'yolact_regnet-x800mf_512x512|libdxpp_inst_proto.so|labels=coco|pad-value=114|blackbox-city-road2.mov'
}

function Read-WithTimeout($prompt, $secs) {
    Write-Host -NoNewline $prompt
    $s = ''
    $end = (Get-Date).AddSeconds($secs)
    try {
        while ((Get-Date) -lt $end) {
            if (-not [Console]::KeyAvailable) { Start-Sleep -Milliseconds 50; continue }
            $k = [Console]::ReadKey($true)
            if ($k.Key -eq 'Enter') { break }
            $s += $k.KeyChar
            Write-Host -NoNewline $k.KeyChar
        }
    } catch { }  # no console (redirected input): take the default
    Write-Host
    return $s
}

$A = Get-AssetsDir
$MODELS = (Join-Path $A 'models') -replace '\\', '/'
$VIDEOS = (Join-Path $A 'videos') -replace '\\', '/'
# -File passes 'a,b' as one string; -Command passes an array
$inputs = @($i | ForEach-Object { $_ -split ',' } | Where-Object { $_ })

if (-not $Task) {
    for ($k = 0; $k -lt $MENU.Count; $k++) { Write-Host "${k}: $(($MENU[$k] -split '\|')[2])" }
    $Task = Read-WithTimeout 'which AI demo do you want to run:(timeout:10s, default:0) ' 10
    if (-not $Task) { $Task = '0' }
}

if ($Task -match '^[0-9]+$') {
    if ([int]$Task -ge $MENU.Count) { Die "unknown demo '$Task' (0-$($MENU.Count - 1))" }
    $demo = $Task
    $Task, $ch, $title = $MENU[[int]$demo] -split '\|'
    [Console]::Error.WriteLine("${demo}: $title")
    if ($ch -eq 'rtsp') {
        if (-not $inputs) { $inputs = @((Read-Host 'RTSP URLs (space separated)') -split '\s+' | Where-Object { $_ }) }
        if (-not $inputs) { Die "demo $demo needs RTSP URLs: -i rtsp://..." }
        foreach ($in in $inputs) { if ($in -notmatch '^rtsps?://.') { Die "$in is not an rtsp:// URL" } }
        if (-not $n) { $n = $inputs.Count }
    } elseif ($ch -ne '1') {
        if (-not $n) { $n = $ch }
        if (-not $inputs) { $inputs = @($MULTI_VIDEOS | ForEach-Object { "$VIDEOS/$_" }) }
    }
}
if (-not $n) { $n = 1 }
if ($n -lt 1 -or $n -gt 16) { Die '-n must be 1-16' }
if (-not $CFG.ContainsKey($Task)) { Die "unknown task '$Task' (tasks: cls depth seg det face pose inst)" }
$model, $lib, $params, $props, $video = $CFG[$Task] -split '\|'
if (-not $inputs) { $inputs = @("$VIDEOS/$video") }
$inputs = @($inputs | ForEach-Object { if ($_ -match '^(rtsps?|cam):') { $_ } else { $_ -replace '\\', '/' } })

if (-not $Print) {
    $ok = $false
    try { & gst-inspect-1.0 dxinfer *> $null; $ok = $LASTEXITCODE -eq 0 } catch { }
    if (-not $ok) { Die "GStreamer can't find dxinfer: install DX-Stream or set GST_PLUGIN_PATH" }
    function Test-Missing {
        $f = "$MODELS/$model.dxnn"
        if (-not (Test-Path $f) -or (Get-Item $f).Length -eq 0) { return $true }
        foreach ($in in $inputs) { if ($in.StartsWith("$VIDEOS/") -and -not (Test-Path $in)) { return $true } }
        return $false
    }
    if (Test-Missing) {
        [Console]::Error.WriteLine('models or sample videos missing: running setup.ps1')
        & (Join-Path $PSScriptRoot 'setup.ps1')
        if (Test-Missing) { Die 'assets still missing after setup.ps1' }
    }
    foreach ($in in $inputs) {
        if ($in -notmatch '^(rtsps?|cam):' -and -not (Test-Path $in)) { Die "$in not found" }
    }
}

# a camera can feed one channel only
$used = @{}
for ($k = 0; $k -lt $n; $k++) {
    $in = $inputs[$k % $inputs.Count]
    if ($in -match '^cam:') {
        if ($used[$in]) { Die "$in would feed two channels: give one -i per channel" }
        $used[$in] = 1
    }
}

$P = New-Object System.Collections.Generic.List[string]
function Add-Src($in) {
    if ($in -match '^rtsps?://') { $P.AddRange([string[]]@('uridecodebin', "uri=$in")) }
    elseif ($in -match '^cam:([0-9]+)$') { $P.AddRange([string[]]@('mfvideosrc', "device-index=$($Matches[1])", '!', 'decodebin')) }
    elseif ($in -match '^cam:') { Die "${in}: use cam:N (webcam index)" }
    else { $P.AddRange([string[]]@('filesrc', "location=$in", '!', 'decodebin')) }
    $P.AddRange([string[]]@('!', 'videoconvert', '!', 'video/x-raw,format=NV12'))
}

$infer = @('dxinfer', "model-path=$MODELS/$model.dxnn", "library-file-path=$lib") + ($props -split ' ')
if ($b -ne 'auto') { $infer += "infer-backend=$b" }
if ($params) { $infer += "postprocess-params=$params" }
$sink = if ($NoDisplay) { @('fakesink', 'sync=false') } else { @('fpsdisplaysink', 'sync=false') }

if ($n -eq 1) {
    Add-Src $inputs[0]
    $P.AddRange([string[]](@('!') + $infer + @('!', 'dxosd', '!', 'videoconvert', '!') + $sink))
} else {
    $cols = 1
    while ($cols * $cols -lt $n) { $cols++ }
    $rows = [math]::Floor(($n + $cols - 1) / $cols)
    $w = [math]::Floor($OutW / $cols / 2) * 2
    $h = [math]::Floor($OutH / $rows / 2) * 2
    $P.AddRange([string[]](@('dxinputselector', 'name=in', '!') + $infer + @('!', 'dxoutputselector', 'name=out')))
    $P.AddRange([string[]]@('compositor', 'name=mix', 'background=black'))
    for ($k = 0; $k -lt $n; $k++) {
        $P.Add("sink_${k}::xpos=$($k % $cols * $w)")
        $P.Add("sink_${k}::ypos=$([math]::Floor($k / $cols) * $h)")
    }
    $P.AddRange([string[]](@('!', "video/x-raw,width=$OutW,height=$OutH", '!', 'videoconvert', '!') + $sink))
    # one selector thread feeds every channel: a full queue would block it while compositor waits on another
    for ($k = 0; $k -lt $n; $k++) {
        Add-Src $inputs[$k % $inputs.Count]
        $P.AddRange([string[]]@('!', "in.sink_$k", "out.src_$k", '!', 'queue', 'max-size-buffers=0',
                'max-size-bytes=0', 'max-size-time=0', '!', 'dxscale', "width=$w", "height=$h", '!', 'dxosd', '!', "mix.sink_$k"))
    }
}

if ($Print) {
    $line = 'gst-launch-1.0'
    foreach ($t in $P) {
        if ($t -match '^[A-Za-z0-9_./:=+@%!-]+$') { $line += " $t" }
        else { $line += " '" + ($t -replace "'", "''") + "'" }
    }
    Write-Output $line
    exit 0
}

[Console]::Error.WriteLine("${Task}: $model + $lib, $n channel(s)")
& gst-launch-1.0 @P
exit $LASTEXITCODE
