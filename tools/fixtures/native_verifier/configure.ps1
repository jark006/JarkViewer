param([string]$Verifier, [string]$Image, [switch]$Disable)

if ($PSVersionTable.PSEdition -ne 'Core') {
    Write-Error 'This script requires PowerShell 7 (pwsh).'
    exit 1
}
$ErrorActionPreference = 'Stop'
if ($Image -notmatch '^jv-(native|negative)-[a-f0-9]{32}\.exe$') {
    throw 'Refusing a non-isolated verifier image name.'
}
$cli = if ($Disable) { @('-disable', '*', '-for', $Image) }
    else { @('-enable', 'Heaps', 'Handles', 'Locks', 'Threadpool', '-for', $Image) }
# appverif has an auto-elevating manifest. ShellExecute is required even when HKLM is writable.
$process = Start-Process -FilePath $Verifier -ArgumentList $cli -WindowStyle Hidden -Wait -PassThru
exit $process.ExitCode
