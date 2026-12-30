param(
    [Parameter(Mandatory)][string]$SourceDir,
    [string]$WorkDir = (Join-Path $env:TEMP ('jarkviewer-webp2-' + [guid]::NewGuid().ToString('N'))),
    [switch]$Install
)

if ($PSVersionTable.PSEdition -ne 'Core') {
    throw 'This script requires PowerShell 7 (pwsh).'
}
$ErrorActionPreference = 'Stop'
$repoRoot = Split-Path -Parent $PSScriptRoot
$sourceRoot = (Resolve-Path -LiteralPath $SourceDir).Path
foreach ($header in @('base.h', 'decode.h', 'encode.h', 'format_constants.h')) {
    $source = Join-Path $sourceRoot "src/wp2/$header"
    $installed = Join-Path $repoRoot "JarkViewer/include/libwebp2/src/wp2/$header"
    $sourceText = ((Get-Content -Raw -Encoding UTF8 -LiteralPath $source) -split '\r?\n' | ForEach-Object { $_.TrimEnd() }) -join "`n"
    $installedText = ((Get-Content -Raw -Encoding UTF8 -LiteralPath $installed) -split '\r?\n' | ForEach-Object { $_.TrimEnd() }) -join "`n"
    if ($sourceText -ne $installedText) {
        throw "WP2 源码与工程头文件不匹配：$header"
    }
}
Push-Location -LiteralPath $sourceRoot
try {
    & cmake -S $sourceRoot -B $WorkDir -G 'Visual Studio 18 2026' -A x64 `
        -DCMAKE_POLICY_DEFAULT_CMP0091=NEW -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded `
        '-DCMAKE_C_FLAGS_RELEASE=/O2 /DNDEBUG /Gy /Gw /MP4 /guard:cf' `
        '-DCMAKE_CXX_FLAGS_RELEASE=/O2 /DNDEBUG /Gy /Gw /MP4 /guard:cf' `
        '-DCMAKE_EXE_LINKER_FLAGS_RELEASE=/guard:cf' `
        '-DCMAKE_SHARED_LINKER_FLAGS_RELEASE=/guard:cf' `
        -DWP2_ENABLE_TRACE=OFF -DWP2_ENABLE_BITTRACE=OFF -DWP2_BUILD_EXAMPLES=OFF `
        -DWP2_BUILD_TESTS=OFF -DWP2_ENABLE_TESTS=OFF
    if ($LASTEXITCODE -ne 0) { throw 'WP2 configure failed.' }
    & cmake --build $WorkDir --config Release --target webp2 --parallel 4
    if ($LASTEXITCODE -ne 0) { throw 'WP2 build failed.' }
}
finally { Pop-Location }
$library = Join-Path $WorkDir 'Release/webp2.lib'
if (-not (Test-Path -LiteralPath $library)) { throw "缺少 $library" }
Get-FileHash -LiteralPath $library
if ($Install) {
    $target = Join-Path $repoRoot 'JarkViewer/lib/webp2.lib'
    if (Test-Path -LiteralPath $target) {
        Copy-Item -LiteralPath $target -Destination (Join-Path $WorkDir 'previous-webp2.lib')
    }
    Copy-Item -LiteralPath $library -Destination $target -Force
}
