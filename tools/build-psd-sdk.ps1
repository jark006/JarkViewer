param(
    [Parameter(Mandatory)][string]$SourceDir,
    [string]$WorkDir = (Join-Path $env:TEMP ('jarkviewer-psd-' + [guid]::NewGuid().ToString('N')))
)
if ($PSVersionTable.PSEdition -ne 'Core') { throw 'This script requires PowerShell 7 (pwsh).' }
$ErrorActionPreference = 'Stop'
& cmake -S $SourceDir -B $WorkDir -G 'Visual Studio 18 2026' -A x64 `
    '-DCMAKE_POLICY_VERSION_MINIMUM=3.5' -DCMAKE_POLICY_DEFAULT_CMP0091=NEW `
    -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded -DBUILD_SHARED_LIBS=OFF `
    '-DCMAKE_CXX_FLAGS_RELEASE=/O2 /DNDEBUG /Gy /Gw /MP4 /guard:cf' `
    '-DCMAKE_EXE_LINKER_FLAGS_RELEASE=/guard:cf' `
    '-DCMAKE_SHARED_LINKER_FLAGS_RELEASE=/guard:cf'
if ($LASTEXITCODE -ne 0) { throw 'PSD SDK configure failed.' }
& cmake --build $WorkDir --config Release --target Psd --parallel 4
if ($LASTEXITCODE -ne 0) { throw 'PSD SDK build failed.' }
Get-ChildItem -LiteralPath $WorkDir -Recurse -File -Filter Psd.lib | Get-FileHash
