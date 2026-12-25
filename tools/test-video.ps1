# Run in a fresh powershell.exe -File process. No changes to the client config.
[CmdletBinding()]
param(
    [ValidateRange(1,600)][int]$Seconds = 30,
    [ValidateSet('d3d11va','dxva2','software')][string]$Decoder = 'd3d11va',
    [ValidateSet('texture','quick','raster')][string]$Renderer = 'texture',
    [ValidateSet('d3d11','opengl')][string]$QuickBackend = 'd3d11',
    [ValidateSet('Intel','NVIDIA')][string]$ExpectGpu,
    [string]$ExpectDecodeDevice,
    [ValidateRange(0,60)][double]$MinFps = 0,
    [string]$Sample = $env:RM_HEVC_SAMPLE,
    [switch]$VerboseVideo,
    [switch]$RenderLog,
    [switch]$DemoData,
    [ValidateRange(0,2147483647)][int]$Adapter
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$build = Join-Path $root 'build\release'
$test = Join-Path $build 'tests\Release\test_video_background_widget.exe'
if (!(Test-Path -LiteralPath $test)) { throw 'Build the release preset with tests enabled first.' }
$cache = Get-Content -LiteralPath "$build\CMakeCache.txt"
function Read-VideoCacheEntry([string]$Name) {
    $entry = $cache | Where-Object { $_.StartsWith($Name + ':') } | Select-Object -First 1
    if (!$entry) { throw "Missing $Name in CMakeCache.txt" }
    return $entry.Split('=', 2)[1]
}
$qt = [IO.Path]::GetFullPath((Join-Path (Read-VideoCacheEntry 'Qt6_DIR') '..\..\..\bin'))
$pkg = Join-Path (Read-VideoCacheEntry 'VCPKG_INSTALLED_DIR') (Read-VideoCacheEntry 'VCPKG_TARGET_TRIPLET')
$env:PATH = "$qt;$pkg\bin;$build\Release;$env:PATH"
$dir = Join-Path $build 'video-bench'
$null = New-Item -Type Directory -Force -Path $dir
if (!$Sample) {
    $Sample = Join-Path $dir 'testsrc2-1080p60.hevc'
    if (!(Test-Path -LiteralPath $Sample)) {
        $ffmpeg = Join-Path $pkg 'tools\ffmpeg\ffmpeg.exe'
        if (!(Test-Path -LiteralPath $ffmpeg)) { $ffmpeg = (Get-Command ffmpeg.exe).Source }
        $tmp = Join-Path $dir "sample-$PID.hevc"
        Write-Host 'Generating 120 frames of 1080p60 HEVC test video...'
        & $ffmpeg -nostdin -hide_banner -loglevel error -f lavfi -i 'testsrc2=size=1920x1080:rate=60' -frames:v 120 -pix_fmt yuv420p -c:v libx265 -preset ultrafast -tune zerolatency -x265-params 'aud=1:repeat-headers=1:keyint=30:min-keyint=30:scenecut=0:bframes=0:log-level=error' -f hevc $tmp
        if ($LASTEXITCODE) { throw 'Could not generate the HEVC fixture.' }
        Move-Item -LiteralPath $tmp -Destination $Sample
    }
}
$env:RM_HEVC_SAMPLE = (Resolve-Path -LiteralPath $Sample).Path
$env:RM_VIDEO_BENCH_HUD = '1'
$env:RM_VIDEO_BENCH_SERVICES = '1'
$env:RM_VIDEO_BENCH_PYTHON = $null
$workDir = $root
if ($DemoData) {
    $env:RM_VIDEO_BENCH_PYTHON = (Resolve-Path -LiteralPath "$root\sim\.venv\Scripts\python.exe").Path
    $env:RM_VIDEO_BENCH_SCRIPT = (Resolve-Path -LiteralPath "$root\sim\manual_freshness.py").Path
    $env:RM_CLIENT_ROBOT_ID = '3'
    # Use the same config.json and working directory as the release client.
    $workDir = Split-Path -Parent (Resolve-Path -LiteralPath "$build\Release\config.json").Path
    $env:QT_QPA_PLATFORM_PLUGIN_PATH = (Resolve-Path -LiteralPath "$qt\..\plugins\platforms").Path
    $env:QML_IMPORT_PATH = (Resolve-Path -LiteralPath "$qt\..\qml").Path
    Write-Host 'Demo load: changing GameStatus, RobotPosition, GlobalUnitStatus and RadarInfoToClient for R3.'
}
$env:RM_VIDEO_BENCH_SECONDS = "$Seconds"
$env:RM_VIDEO_BENCH_MIN_FPS = $null
if ($MinFps -gt 0) { $env:RM_VIDEO_BENCH_MIN_FPS = $MinFps.ToString([cultureinfo]::InvariantCulture) }
$env:RM_HEVC_BACKEND = $Decoder
$env:RM_D3D11_ADAPTER = $null
if ($PSBoundParameters.ContainsKey('Adapter')) {
    if ($Decoder -ne 'd3d11va') { throw '-Adapter requires -Decoder d3d11va.' }
    $env:RM_D3D11_ADAPTER = "$Adapter"
}
$env:RM_VERBOSE_VIDEO_LOG = if ($VerboseVideo) { '1' } else { $null }
$env:RM_VIDEO_RENDER_LOG = [string][int]$RenderLog.IsPresent
$env:RM_VIDEO_DATAGRAM_LOG = '0'
# QTEST_MAIN does not execute the client's configureQuickGraphicsApi().
$QuickBackend = $QuickBackend.ToLowerInvariant()
$Renderer = $Renderer.ToLowerInvariant()
$env:RM_VIDEO_RENDERER = $Renderer
$env:QSG_RHI_BACKEND = $QuickBackend
$env:QT_QUICK_BACKEND = $null
$env:QTEST_FUNCTION_TIMEOUT = '720000'
$suffix = if ($VerboseVideo) { '-verbose' } elseif ($RenderLog) { '-renderlog' } else { '' }
if ($DemoData) { $suffix = "-demo$suffix" }
$target = if ($ExpectGpu) { $ExpectGpu } else { 'any' }
$adapterId = if ($env:RM_D3D11_ADAPTER) { $env:RM_D3D11_ADAPTER } else { 'auto' }
$log = Join-Path $dir ("{0}-{1}-expect{2}-{3}-adapter{4}-{5}-{6}s{7}.log" -f (Get-Date -Format 'yyyyMMdd-HHmmss-fff'), $QuickBackend, $target, $Decoder, $adapterId, $Renderer, $Seconds, $suffix)
Write-Host "Requested Qt=$QuickBackend renderer=$Renderer decoder=$Decoder adapter=$adapterId. Expected render GPU=$target (verification only)."
if ($ExpectGpu -and $Renderer -eq 'raster') { throw 'A raster video path cannot verify GPU rendering.' }
Write-Host "Full-screen test for $Seconds s, loopback UDP and private MQTT broker. Results follow after the window closes."
Write-Host "Log: $log"
Push-Location -LiteralPath $workDir
try {
    & $test pacedUdpVideo -maxwarnings 200000 -o "$log,txt"
    $rc = $LASTEXITCODE
} finally { Pop-Location }
if (!(Test-Path -LiteralPath $log)) {
    throw "The benchmark exited with code $rc before creating its log. Check the Qt and FFmpeg runtime paths."
}
# Avoid loading every per-frame trace into memory during verbose long runs.
$lines = @(Select-String -LiteralPath $log -Pattern 'VideoRender|RM26_RENDER_(ACTUAL|DEVICE|ERROR)|hardware_active=| BENCH |FAIL!|Totals:|\[Video(Perf|Stats)\]' | ForEach-Object { $_.Line })
$lines | Where-Object { $_ -match 'VideoRender|RM26_RENDER_(ACTUAL|DEVICE|ERROR)|hardware_active=|BENCH |FAIL!|Totals:|\[VideoStats\]' }
$full = @($lines -match '\[VideoStats\].* partial=0 ')
$passed = @($full -match ' latency=PASS\b').Count
Write-Host "Full latency windows passed (AVG and P95 <= 40 ms): $passed/$($full.Count)"
if (!$full.Count -or $passed -ne $full.Count) {
    Write-Warning 'No complete windows or some windows did not pass. Check [VideoStats] before accepting this run.'
}
if ($RenderLog -and $rc -eq 0 -and (Get-Command python.exe -ErrorAction SilentlyContinue)) {
    & python.exe "$PSScriptRoot\report-video.py" $log
    if ($LASTEXITCODE) { Write-Warning 'Per-frame latency report unavailable. Check the log and Python installation.' }
}
$fps = @($lines | ForEach-Object {
    if ($_ -match '\[VideoPerf\].* paint_fps=([0-9.]+)') {
        [double]::Parse($Matches[1], [cultureinfo]::InvariantCulture)
    }
})
if ($fps.Count) {
    $gaps = @($lines | ForEach-Object {
        if ($_ -match '\[VideoPerf\].* max_paint_gap_ms=(\d+)') { [int]$Matches[1] }
    })
    if ($gaps.Count) { Write-Host "Largest sampled gap between new frames: $(($gaps | Measure-Object -Maximum).Maximum) ms" }
    $low = @($fps | Where-Object { $_ -lt 55 }).Count
    Write-Host ("Samples: {0}, minimum paint FPS: {1:F2}, samples below 55: {2}" -f $fps.Count, ($fps | Measure-Object -Minimum).Minimum, $low)
}
if ($rc -ne 0 -or !($lines -match ' BENCH seconds=')) { throw "Benchmark failed. See $log" }
# Keep device identity separate from FPS, latency and visual inspection.
$errorsFound = @()
$path = if ($Renderer -eq 'raster') { 'raster' } elseif ($Renderer -eq 'quick' -or $QuickBackend -eq 'opengl') { 'quick' } else { 'rhi' }
if ($lines -match 'texture unavailable|RM26_RENDER_ERROR') { $errorsFound += 'render failure or fallback' }
if ($Renderer -eq 'raster' -and !($lines -match 'renderer=raster')) { $errorsFound += 'missing raster path' }
$active = if ($Decoder -eq 'software') { 'false' } else { 'true' }
$decodes = @($lines -match '\[VideoDecoder\].*hardware_active=')
if (!$decodes.Count) { $errorsFound += 'no decoded frame' }
foreach ($line in $decodes) {
    if ($line -notmatch " backend=$Decoder device=(.+) hardware_active=$active\b") {
        $errorsFound += 'decoder mismatch'
    } elseif ($ExpectDecodeDevice -and $Matches[1] -notmatch [regex]::Escape($ExpectDecodeDevice)) {
        $errorsFound += 'decode device mismatch'
    }
}
$surfaces = @('hud')
if ($Renderer -ne 'raster') { $surfaces += 'video' }
foreach ($surface in $surfaces) {
    $expectedPath = if ($surface -eq 'hud') { 'quick' } else { $path }
    $records = @($lines -match "RM26_RENDER_DEVICE surface=$surface ")
    if (!$records.Count) { $errorsFound += "$surface missing"; continue }
    foreach ($line in $records) {
        if ($line -notmatch " path=$expectedPath api=$QuickBackend pid=\d+ cpu_flag=0 device=(.+)$") {
            $errorsFound += "$surface API, path or CPU fallback"
            continue
        }
        $name = $Matches[1].Trim()
        if ($name -match '^(unknown|CPU)$|Microsoft Basic|GDI Generic|WARP|llvmpipe|softpipe|SwiftShader|software') {
            $errorsFound += "$surface unknown or software"
        } elseif ($ExpectGpu -and $name -notmatch "\b$ExpectGpu\b") {
            $errorsFound += "$surface GPU mismatch"
        }
    }
}
if ($errorsFound.Count) {
    $detail = ($errorsFound | Sort-Object -Unique) -join ', '
    if ($ExpectGpu -or $ExpectDecodeDevice) { throw "Device check failed: $detail. See $log" }
    Write-Warning "Device check incomplete: $detail. See $log"
} elseif ($ExpectGpu) {
    Write-Host "Render device check matched $ExpectGpu on $QuickBackend ($path). Verify the model, GPU usage and image separately."
}
if (!$MinFps) { Write-Host 'Measurement only. Use -MinFps to check the average paint rate.' }
