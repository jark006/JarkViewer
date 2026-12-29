# PowerShell 7 (pwsh) only -- the guard below refuses Windows PowerShell 5.1 and says how to
# install pwsh. Keep the UTF-8 BOM on this file: 5.1 decodes BOM-less .ps1 as ANSI, which mangles
# the script before the guard can run (it dies with a syntax error instead of the hint).
# Build arguments go through the ProcessStartInfo.Arguments string (not ArgumentList):
# it behaves the same on every supported host and keeps the command line in one place.
#
# NOTE on parallelism: the /m below only parallelises ACROSS projects, and this solution has
# just two (the viewer plus the thumbnail provider). Parallelism inside a project comes from
# the compiler switch /MP, i.e. <MultiProcessorCompilation>true</MultiProcessorCompilation>
# in each .vcxproj -- do not remove it, or a full rebuild falls back to one core and nothing
# reports an error (tools/check_source_invariants.ps1 item 13 guards it).

# --- PowerShell 7 (pwsh) only -------------------------------------------------------------
# Windows PowerShell 5.1 is refused below: it reads BOM-less .ps1 files as ANSI (mojibake, and
# sometimes a syntax error that hides this guard) and quotes Start-Process arguments
# differently, which the UI test scripts depend on. Run everything with pwsh.
if ($PSVersionTable.PSEdition -ne 'Core') {
    Write-Host "This script requires PowerShell 7 (pwsh); Windows PowerShell $($PSVersionTable.PSVersion) is not supported." -ForegroundColor Red
    Write-Host "Re-run with:  pwsh -File `"$PSCommandPath`"" -ForegroundColor Yellow
    Write-Host "Install:      winget install --id Microsoft.PowerShell" -ForegroundColor Yellow
    exit 1
}
$ErrorActionPreference = 'Stop'
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
$msbuild = $null
if (Test-Path -LiteralPath $vswhere) {
    $msbuild = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'MSBuild\**\Bin\amd64\MSBuild.exe' | Select-Object -First 1
}
if (-not $msbuild) { $msbuild = (Get-Command MSBuild.exe -ErrorAction SilentlyContinue).Source }
if (-not $msbuild -or -not (Test-Path -LiteralPath $msbuild)) { throw '找不到 MSBuild，请安装 Visual Studio / Build Tools 的 C++ 工具链，或将 MSBuild 加入 PATH。' }
$solution = Join-Path $PSScriptRoot "JarkViewer.slnx"

$psi = [System.Diagnostics.ProcessStartInfo]::new($msbuild)
$psi.Arguments = '"' + $solution + '" /m /p:Configuration=Release /p:Platform=x64 /v:m'

$psi.WorkingDirectory = $PSScriptRoot
$psi.UseShellExecute = $false

$envItems = Get-ChildItem Env: | Sort-Object Name -Unique
$psi.Environment.Clear()
foreach ($item in $envItems) {
    if (-not $psi.Environment.ContainsKey($item.Name)) {
        $psi.Environment[$item.Name] = $item.Value
    }
}

if ($psi.Environment.ContainsKey("PATH")) {
    $pathValue = $psi.Environment["PATH"]
    [void]$psi.Environment.Remove("PATH")
    $psi.Environment["Path"] = $pathValue
}

$process = [System.Diagnostics.Process]::Start($psi)
$process.WaitForExit()
exit $process.ExitCode
