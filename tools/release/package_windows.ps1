param(
    [Parameter(Mandatory)] [string]$QtRoot,
    [Parameter(Mandatory)] [string]$VcpkgRoot,
    [Parameter(Mandatory)] [string]$CrtRedistDir
)

$ErrorActionPreference = 'Stop'

function Invoke-Checked([string]$Program, [string[]]$Arguments) {
    & $Program @Arguments
    if ($LASTEXITCODE -ne 0) {
        throw "$Program failed with exit code $LASTEXITCODE"
    }
}

$repo = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$vcpkgBin = Join-Path $VcpkgRoot 'installed\x64-windows\bin'
$deployer = Join-Path $QtRoot 'bin\windeployqt.exe'
$oldPath = $env:Path
$oldVcpkgRoot = $env:VCPKG_ROOT

Push-Location $repo
try {
    $env:Path = "$QtRoot\bin;$vcpkgBin;$oldPath"
    $env:VCPKG_ROOT = $VcpkgRoot

    Invoke-Checked 'py' @(
        '-3.11', '.\tools\release\check_example_config.py', '.\config.example.json'
    )
    Invoke-Checked 'cmake' @(
        '--preset', 'release', '-G', 'Visual Studio 17 2022', '-A', 'x64',
        "-DCMAKE_PREFIX_PATH=$QtRoot",
        "-DCMAKE_TOOLCHAIN_FILE=$VcpkgRoot\scripts\buildsystems\vcpkg.cmake",
        '-DVCPKG_TARGET_TRIPLET=x64-windows', '-DRM_WITH_FFMPEG=ON'
    )
    Invoke-Checked 'cmake' @('--build', '--preset', 'release')
    Invoke-Checked 'ctest' @(
        '--preset', 'release', '--output-on-failure', '--no-tests=error'
    )

    $packageRoot = Join-Path $repo 'build\package'
    New-Item -ItemType Directory -Path $packageRoot -Force | Out-Null

    $package = Join-Path $packageRoot ("RM26-" + (Get-Date -Format 'yyyyMMdd-HHmmss-fff'))
    New-Item -ItemType Directory -Path $package | Out-Null
    New-Item -ItemType Directory -Path "$package\resources\images" | Out-Null

    $stagedExe = Join-Path $package 'RoboMasterClient2025.exe'
    Copy-Item -LiteralPath '.\build\release\Release\RoboMasterClient2025.exe' -Destination $stagedExe
    Copy-Item -LiteralPath '.\config.example.json' -Destination "$package\config.json"
    Copy-Item -LiteralPath '.\resources\sounds' -Destination "$package\resources" -Recurse
    Copy-Item -LiteralPath '.\resources\images\resultpanel' -Destination "$package\resources\images" -Recurse

    Invoke-Checked $deployer @(
        '--release',
        '--qmldir', "$repo\src\qml",
        '--no-compiler-runtime',
        '--no-ffmpeg',
        '--exclude-plugins', 'ffmpegmediaplugin',
        '--include-plugins', 'windowsmediaplugin',
        $stagedExe
    )

    foreach ($dll in (Get-ChildItem -LiteralPath $vcpkgBin, $CrtRedistDir -Filter '*.dll' -File)) {
        $destination = Join-Path $package $dll.Name
        if (Test-Path -LiteralPath $destination) {
            if ((Get-FileHash -LiteralPath $destination).Hash -ne
                (Get-FileHash -LiteralPath $dll.FullName).Hash) {
                throw "Conflicting DLL: $($dll.Name) from $($dll.DirectoryName)"
            }
            continue
        }
        Copy-Item -LiteralPath $dll.FullName -Destination $destination
    }

    $requiredPaths = @(
        'RoboMasterClient2025.exe',
        'config.json',
        'platforms\qwindows.dll',
        'qml\QtQuick\Controls\qmldir',
        'multimedia\windowsmediaplugin.dll',
        'libprotobuf.dll',
        'paho-mqtt3c.dll',
        'vcruntime140.dll',
        'resources\sounds',
        'resources\images\resultpanel'
    )

    foreach ($relativePath in $requiredPaths) {
        if (-not (Test-Path -LiteralPath (Join-Path $package $relativePath))) {
            throw "Missing package file or directory: $relativePath"
        }
    }

    $templateHash = (Get-FileHash -LiteralPath '.\config.example.json').Hash
    $packageConfigHash = (Get-FileHash -LiteralPath "$package\config.json").Hash
    if ($templateHash -ne $packageConfigHash) {
        throw 'Packaged config.json differs from config.example.json'
    }

    Write-Host "Release directory: $package"
}
finally {
    $env:Path = $oldPath
    $env:VCPKG_ROOT = $oldVcpkgRoot
    Pop-Location
}