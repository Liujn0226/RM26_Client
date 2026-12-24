# Run in a fresh powershell.exe -File process. No changes to the client config.
[CmdletBinding()]
param(
    [ValidateRange(1,600)][int]$Seconds = 30,
    [ValidateSet('d3d11va','dxva2','software')][string]$Decoder = 'd3d11va',
    [ValidateSet('texture','raster')][string]$Renderer = 'texture',
    [ValidateRange(0,60)][double]$MinFps = 0,
    [string]$Sample = $env:RM_HEVC_SAMPLE,
    [switch]$VerboseVideo,
    [switch]$RenderLog,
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
$env:RM_VIDEO_BENCH_SECONDS = "$Seconds"
$env:RM_VIDEO_BENCH_MIN_FPS = $null
if ($MinFps -gt 0) { $env:RM_VIDEO_BENCH_MIN_FPS = $MinFps.ToString([cultureinfo]::InvariantCulture) }
$env:RM_HEVC_BACKEND = $Decoder
if ($PSBoundParameters.ContainsKey('Adapter')) {
    if ($Decoder -ne 'd3d11va') { throw '-Adapter requires -Decoder d3d11va.' }
    $env:RM_D3D11_ADAPTER = "$Adapter"
}
$env:RM_VIDEO_RENDERER = $Renderer
$env:RM_VERBOSE_VIDEO_LOG = if ($VerboseVideo) { '1' } else { $null }
$env:RM_VIDEO_RENDER_LOG = [string][int]$RenderLog.IsPresent
$env:RM_VIDEO_DATAGRAM_LOG = '0'
$env:QSG_RHI_BACKEND = 'd3d11'
$env:QT_QUICK_BACKEND = $null
$env:QTEST_FUNCTION_TIMEOUT = '720000'
$suffix = if ($VerboseVideo) { '-verbose' } elseif ($RenderLog) { '-renderlog' } else { '' }
$log = Join-Path $dir ("{0}-{1}-{2}-{3}s{4}.log" -f (Get-Date -Format 'yyyyMMdd-HHmmss-fff'), $Decoder, $Renderer, $Seconds, $suffix)
Write-Host "Full-screen test for $Seconds s, loopback UDP and private MQTT broker. Results follow after the window closes."
Write-Host "Log: $log"
Push-Location -LiteralPath $root
try {
    & $test pacedUdpVideo -maxwarnings 200000 -o "$log,txt"
    $rc = $LASTEXITCODE
} finally { Pop-Location }
if (!(Test-Path -LiteralPath $log)) {
    throw "The benchmark exited with code $rc before creating its log. Check the Qt and FFmpeg runtime paths."
}
# Avoid loading every per-frame trace into memory during verbose long runs.
$lines = @(Select-String -LiteralPath $log -Pattern 'VideoRender|RM26_RENDER_ACTUAL|hardware_active=| BENCH |FAIL!|Totals:|\[Video(Perf|Stats)\]' | ForEach-Object { $_.Line })
$lines | Where-Object { $_ -match 'VideoRender|RM26_RENDER_ACTUAL|hardware_active=|BENCH |FAIL!|Totals:|\[VideoStats\]' }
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
if (!($lines -match "renderer=$Renderer") -or ($lines -match 'texture unavailable') -or
    ($lines -match 'hardware_active=' | Where-Object { $_ -notmatch "backend=$Decoder device=" }) -or
    !($lines -match "backend=$Decoder device=")) {
    Write-Warning 'Actual renderer or decoder differs from the request. Inspect the log before comparing results.'
}
if (!$MinFps) { Write-Host 'Measurement only. Use -MinFps to check the average paint rate.' }
