param([Parameter(Mandatory)][string]$SourceDir)
if ($PSVersionTable.PSEdition -ne 'Core') { throw 'This script requires PowerShell 7 (pwsh).' }
$ErrorActionPreference = 'Stop'
$savedRustFlags = $env:RUSTFLAGS
Push-Location -LiteralPath $SourceDir
try {
    $env:RUSTFLAGS = '-C target-feature=+crt-static -C control-flow-guard=checks'
    & cargo build --locked --release --target x86_64-pc-windows-msvc
    if ($LASTEXITCODE -ne 0) { throw 'Lepton build failed.' }
    Get-FileHash -LiteralPath 'target/x86_64-pc-windows-msvc/release/liblepton.lib'
}
finally { $env:RUSTFLAGS = $savedRustFlags; Pop-Location }
