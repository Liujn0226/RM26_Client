# Follow the latest client runtime, including a client restart.
param([switch]$Once, [string]$Root = (Split-Path $PSScriptRoot -Parent))
$folders = @("$Root\tmp", "$Root\build\release\Release\tmp")
$current = ''
$reader = $null
$last = Get-Date
Write-Host 'Waiting for the client log. Press Ctrl+C to stop.'
try {
    do {
        $log = Get-ChildItem -Path ($folders | ForEach-Object { "$_\runtime_*\runtime.log" }) -File -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
        if ($log -and $log.FullName -ne $current) {
            if ($reader) { $reader.Dispose(); $reader = $null }
            $current = ''
            try {
                $file = [IO.File]::Open($log.FullName, 'Open', 'Read', 'ReadWrite, Delete')
            } catch {
                Write-Warning $_.Exception.Message
                if ($Once) { break }
                Start-Sleep -Seconds 1
                continue
            }
            $current = $log.FullName
            Write-Host "Reading $current"
            if (((Get-Date).ToUniversalTime() - $log.LastWriteTimeUtc).TotalSeconds -gt 10) {
                Write-Warning 'This log is more than 10 seconds old. The lines below may be from a previous session.'
            }
            if ($file.Length -gt 65536) { $file.Position = $file.Length - 65536 }
            $reader = [IO.StreamReader]::new($file, [Text.Encoding]::UTF8)
            if ($file.Position) { $null = $reader.ReadLine() }
            $last = Get-Date
        }
        if ($reader) {
            while ($null -ne ($line = $reader.ReadLine())) {
                if ($line -match '\[(VideoStats|VideoPerf|VideoDecoder|VideoRender|VideoLog)\]|RM26_RENDER_(REQUEST|ACTUAL|DEVICE|ERROR)') {
                    Write-Output $line
                    $last = Get-Date
                }
            }
        }
        if ($Once) { break }
        if (((Get-Date) - $last).TotalSeconds -ge 5) {
            if ($reader) { Write-Host 'No new video stats. Check the running build, video source and UDP port.' }
            else { Write-Host "No runtime.log under $folders" }
            $last = Get-Date
        }
        Start-Sleep -Milliseconds 750
    } while ($true)
} finally {
    if ($reader) { $reader.Dispose() }
}
