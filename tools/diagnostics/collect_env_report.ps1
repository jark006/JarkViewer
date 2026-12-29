<#
.SYNOPSIS
    JarkViewer 系统软硬件环境信息收集脚本（用于排查 Win10/Win11 界面闪烁、显示与渲染问题）。
.DESCRIPTION
    只读收集操作系统、DWM/主题、显卡驱动、MPO/HAGS、多显示器分辨率/刷新率/DPI 缩放，
    以及常见图形叠加层/桌面美化工具信息，并输出到当前目录（或脚本所在目录）的文本报告中。
    使用 PowerShell 7+，无需管理员权限。
.EXAMPLE
    pwsh -ExecutionPolicy Bypass -File .\collect_env_report.ps1
#>

param(
    [string]$OutFile = ""
)

if ($PSVersionTable.PSEdition -ne 'Core') { throw '请使用 PowerShell 7 (pwsh) 运行本脚本。' }
$ErrorActionPreference = 'Stop'

$timestamp = Get-Date -Format "yyyyMMdd_HHmmss"
if ([string]::IsNullOrWhiteSpace($OutFile)) {
    $baseDir = if ($PSScriptRoot) { $PSScriptRoot } else { (Get-Location).Path }
    $OutFile = Join-Path $baseDir ("JarkViewer_EnvReport_{0}.txt" -f $timestamp)
}

$lines = New-Object System.Collections.Generic.List[string]

function Add-Line {
    param([string]$Text = "")
    $lines.Add($Text)
}

function Add-Section {
    param([string]$Title)
    Add-Line ""
    Add-Line ("=" * 72)
    Add-Line ("[{0}]" -f $Title)
    Add-Line ("=" * 72)
}

function Get-RegValue {
    param(
        [string]$Path,
        [string]$Name,
        [string]$Default = "<未设置>"
    )
    try {
        if (Test-Path -LiteralPath $Path) {
            $item = Get-ItemProperty -LiteralPath $Path -Name $Name -ErrorAction Stop
            $val = $item.$Name
            if ($null -ne $val) { return [string]$val }
        }
    } catch { }
    return $Default
}

Write-Host "正在收集系统软硬件环境信息，请稍候..." -ForegroundColor Cyan

Add-Line "JarkViewer 环境信息诊断报告"
Add-Line ("生成时间: {0}" -f (Get-Date -Format "yyyy-MM-dd HH:mm:ss zzz"))
Add-Line ("PowerShell: {0} ({1})" -f $PSVersionTable.PSVersion, $PSVersionTable.PSEdition)

# ----------------------------------------------------------------------
# 1. 操作系统与主题/DWM 设置
# ----------------------------------------------------------------------
Add-Section "1. 操作系统与界面设置"

$os = Get-CimInstance -ClassName Win32_OperatingSystem
$ntKey = "HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion"
$productName = Get-RegValue $ntKey "ProductName"
$displayVer = Get-RegValue $ntKey "DisplayVersion"
if ($displayVer -eq "<未设置>") {
    $displayVer = Get-RegValue $ntKey "ReleaseId"
}
$currentBuild = Get-RegValue $ntKey "CurrentBuild"
$ubr = Get-RegValue $ntKey "UBR"

Add-Line ("系统名称: {0}" -f $os.Caption)
Add-Line ("注册表 ProductName: {0}" -f $productName)
Add-Line ("功能版本 (DisplayVersion/ReleaseId): {0}" -f $displayVer)
Add-Line ("内部版本 (Build.UBR): {0}.{1}" -f $currentBuild, $ubr)
Add-Line ("系统架构: {0}" -f $os.OSArchitecture)
Add-Line ("系统语言/区域: UI={0}, Culture={1}" -f (Get-UICulture).Name, (Get-Culture).Name)

$personalizeKey = "HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Themes\Personalize"
$appsLight = Get-RegValue $personalizeKey "AppsUseLightTheme"
$sysLight = Get-RegValue $personalizeKey "SystemUsesLightTheme"
$transparency = Get-RegValue $personalizeKey "EnableTransparency"
$dwmKey = "HKCU:\SOFTWARE\Microsoft\Windows\DWM"
$colorPrevalence = Get-RegValue $dwmKey "ColorPrevalence"
$accentColor = Get-RegValue $dwmKey "AccentColor"

Add-Line ("应用主题 (AppsUseLightTheme, 0=深色 1=浅色): {0}" -f $appsLight)
Add-Line ("系统主题 (SystemUsesLightTheme, 0=深色 1=浅色): {0}" -f $sysLight)
Add-Line ("透明效果 (EnableTransparency): {0}" -f $transparency)
Add-Line ("标题栏强调色 (DWM ColorPrevalence): {0} (AccentColor={1})" -f $colorPrevalence, $accentColor)

# ----------------------------------------------------------------------
# 2. CPU 与内存
# ----------------------------------------------------------------------
Add-Section "2. 硬件概况 (CPU / 内存)"

$cpus = @(Get-CimInstance -ClassName Win32_Processor)
foreach ($cpu in $cpus) {
    Add-Line ("CPU: {0} ({1} 核 / {2} 线程)" -f $cpu.Name.Trim(), $cpu.NumberOfCores, $cpu.NumberOfLogicalProcessors)
}
$cs = Get-CimInstance -ClassName Win32_ComputerSystem
$ramGB = [math]::Round($cs.TotalPhysicalMemory / 1GB, 2)
Add-Line ("物理内存: {0} GB" -f $ramGB)
Add-Line ("设备型号: {0} / {1}" -f $cs.Manufacturer, $cs.Model)

# ----------------------------------------------------------------------
# 3. 显卡、驱动与图形系统设置 (MPO / HAGS)
# ----------------------------------------------------------------------
Add-Section "3. 显卡、驱动与图形设置"

$gpus = @(Get-CimInstance -ClassName Win32_VideoController)
Add-Line ("检测到显卡数量: {0}" -f $gpus.Count)
$gpuIndex = 0
foreach ($gpu in $gpus) {
    $gpuIndex++
    $vramMB = if ($gpu.AdapterRAM -gt 0) { [math]::Round($gpu.AdapterRAM / 1MB, 0) } else { "未知" }
    $driverDate = if ($gpu.DriverDate) { $gpu.DriverDate.ToString("yyyy-MM-dd") } else { "未知" }
    Add-Line ("  [GPU #{0}] {1}" -f $gpuIndex, $gpu.Name)
    Add-Line ("    驱动版本: {0}  |  驱动日期: {1}" -f $gpu.DriverVersion, $driverDate)
    Add-Line ("    状态: {0}  |  PNPDeviceID: {1}" -f $gpu.Status, $gpu.PNPDeviceID)
    Add-Line ("    AdapterRAM(32位上限): {0} MB  |  当前模式: {1}x{2} @ {3}Hz" -f $vramMB, $gpu.CurrentHorizontalResolution, $gpu.CurrentVerticalResolution, $gpu.CurrentRefreshRate)
}

$gfxDriversKey = "HKLM:\SYSTEM\CurrentControlSet\Control\GraphicsDrivers"
$hwSchMode = Get-RegValue $gfxDriversKey "HwSchMode"
$dwmMachineKey = "HKLM:\SOFTWARE\Microsoft\Windows\Dwm"
$overlayTestMode = Get-RegValue $dwmMachineKey "OverlayTestMode"

Add-Line ""
Add-Line ("硬件加速 GPU 计划 (HwSchMode, 2=开启 1=关闭): {0}" -f $hwSchMode)
Add-Line ("DWM MPO 禁用标志 (OverlayTestMode, 5=已禁用MPO): {0}" -f $overlayTestMode)

# ----------------------------------------------------------------------
# 4. 多显示器、刷新率与 Per-Monitor DPI 缩放
# ----------------------------------------------------------------------
Add-Section "4. 显示器布局、刷新率与 DPI 缩放"

$monitorCode = @"
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;

public static class JarkMonitorProbe {
    [StructLayout(LayoutKind.Sequential)]
    public struct RECT { public int Left, Top, Right, Bottom; }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct MONITORINFOEX {
        public int cbSize;
        public RECT rcMonitor;
        public RECT rcWork;
        public uint dwFlags;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
        public string szDevice;
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct DEVMODE {
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
        public string dmDeviceName;
        public short dmSpecVersion;
        public short dmDriverVersion;
        public short dmSize;
        public short dmDriverExtra;
        public int dmFields;
        public int dmPositionX;
        public int dmPositionY;
        public int dmDisplayOrientation;
        public int dmDisplayFixedOutput;
        public short dmColor;
        public short dmDuplex;
        public short dmYResolution;
        public short dmTTOption;
        public short dmCollate;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)]
        public string dmFormName;
        public short dmLogPixels;
        public int dmBitsPerPel;
        public int dmPelsWidth;
        public int dmPelsHeight;
        public int dmDisplayFlags;
        public int dmDisplayFrequency;
        public int dmICMMethod;
        public int dmICMIntent;
        public int dmMediaType;
        public int dmDitherType;
        public int dmReserved1;
        public int dmReserved2;
        public int dmPanningWidth;
        public int dmPanningHeight;
    }

    private delegate bool MonitorEnumProc(IntPtr hMonitor, IntPtr hdc, ref RECT lprcMonitor, IntPtr dwData);

    [DllImport("user32.dll")]
    private static extern bool EnumDisplayMonitors(IntPtr hdc, IntPtr lprcClip, MonitorEnumProc lpfnEnum, IntPtr dwData);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern bool GetMonitorInfo(IntPtr hMonitor, ref MONITORINFOEX lpmi);

    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern bool EnumDisplaySettings(string lpszDeviceName, int iModeNum, ref DEVMODE lpDevMode);

    [DllImport("shcore.dll")]
    private static extern int GetDpiForMonitor(IntPtr hmonitor, int dpiType, out uint dpiX, out uint dpiY);

    [DllImport("user32.dll")]
    private static extern IntPtr SetThreadDpiAwarenessContext(IntPtr dpiContext);

    public static List<string> Probe() {
        var result = new List<string>();
        IntPtr previousDpi = IntPtr.Zero;
        try {
            // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 = -4
            previousDpi = SetThreadDpiAwarenessContext(new IntPtr(-4));
        } catch { }

        try {
        var dpiSet = new HashSet<uint>();
        int idx = 0;
        EnumDisplayMonitors(IntPtr.Zero, IntPtr.Zero, delegate(IntPtr hMon, IntPtr hdc, ref RECT rect, IntPtr data) {
            idx++;
            var mi = new MONITORINFOEX();
            mi.cbSize = Marshal.SizeOf(typeof(MONITORINFOEX));
            GetMonitorInfo(hMon, ref mi);

            uint dpiX = 96, dpiY = 96;
            try { GetDpiForMonitor(hMon, 0, out dpiX, out dpiY); } catch { }
            dpiSet.Add(dpiX);

            var dm = new DEVMODE();
            dm.dmSize = (short)Marshal.SizeOf(typeof(DEVMODE));
            bool hasMode = EnumDisplaySettings(mi.szDevice, -1, ref dm); // ENUM_CURRENT_SETTINGS = -1

            bool isPrimary = (mi.dwFlags & 1) != 0;
            int scalePct = (int)Math.Round(dpiX * 100.0 / 96.0);
            result.Add(string.Format(
                "  [显示器 #{0}] {1}{2}",
                idx, mi.szDevice, isPrimary ? " (主显示器)" : ""));
            result.Add(string.Format(
                "    逻辑/桌面区域: ({0},{1}) - ({2},{3})  尺寸: {4}x{5}",
                mi.rcMonitor.Left, mi.rcMonitor.Top, mi.rcMonitor.Right, mi.rcMonitor.Bottom,
                mi.rcMonitor.Right - mi.rcMonitor.Left, mi.rcMonitor.Bottom - mi.rcMonitor.Top));
            result.Add(string.Format(
                "    工作区: ({0},{1}) - ({2},{3})",
                mi.rcWork.Left, mi.rcWork.Top, mi.rcWork.Right, mi.rcWork.Bottom));
            if (hasMode) {
                result.Add(string.Format(
                    "    当前模式: {0}x{1} @ {2}Hz ({3} bpp, 旋转={4})",
                    dm.dmPelsWidth, dm.dmPelsHeight, dm.dmDisplayFrequency, dm.dmBitsPerPel, dm.dmDisplayOrientation * 90));
            }
            result.Add(string.Format(
                "    DPI: {0}x{1} (缩放约 {2}%)",
                dpiX, dpiY, scalePct));
            return true;
        }, IntPtr.Zero);

        result.Insert(0, string.Format("显示器数量: {0}  |  是否多屏异 DPI: {1}", idx, dpiSet.Count > 1 ? "是" : "否"));
        return result;
        } finally {
            if (previousDpi != IntPtr.Zero) SetThreadDpiAwarenessContext(previousDpi);
        }
    }
}
"@

try {
    Add-Type -TypeDefinition $monitorCode -Language CSharp -ErrorAction Stop
    foreach ($mLine in [JarkMonitorProbe]::Probe()) {
        Add-Line $mLine
    }
} catch {
    Add-Line ("显示器精确探测失败: {0}" -f $_.Exception.Message)
}

# ----------------------------------------------------------------------
# 5. 常见图形叠加层 / 桌面美化 / 录屏 / 远程控制进程检测
# ----------------------------------------------------------------------
Add-Section "5. 常见可能影响 DWM / 窗口绘制的第三方工具检测"

$watchList = @(
    @{ Pattern = "RTSS|MSIAfterburner"; Label = "RivaTuner / MSI Afterburner (叠加层)" },
    @{ Pattern = "NVIDIA Share|nvcontainer|NVDisplay\.Container|GeForce"; Label = "NVIDIA Overlay / 驱动服务" },
    @{ Pattern = "RadeonSoftware|AMDRSServ|atiesrxx"; Label = "AMD Adrenalin / Overlay" },
    @{ Pattern = "GameBar|XboxGameBar"; Label = "Xbox Game Bar" },
    @{ Pattern = "obs64|obs32|Bandicam|Action|Fraps"; Label = "录屏软件" },
    @{ Pattern = "TranslucentTB|StartAllBack|StartIsBack|ExplorerPatcher|MicaForEveryone|DWMBlurGlass|WindowBlinds|Rainmeter|wallpaper32|wallpaper64|Lively"; Label = "桌面/窗口美化工具" },
    @{ Pattern = "ToDesk|SunloginClient|AnyDesk|TeamViewer|parsecd|RustDesk"; Label = "远程控制软件" },
    @{ Pattern = "Snipaste|PixPin|ShareX|FastStone|WeChat|QQ|DingTalk"; Label = "截图/常用驻留工具" },
    @{ Pattern = "f\.lux|Twinkle Tray|Monitorian|DisplayFusion|PowerToys|MacType|gdipp"; Label = "显示/字体渲染/窗口增强工具" }
)

$runningProcs = @(Get-Process | Select-Object -ExpandProperty ProcessName -Unique)
$matchedAny = $false
foreach ($item in $watchList) {
    $hits = @($runningProcs | Where-Object { $_ -match $item.Pattern } | Sort-Object)
    if ($hits.Count -gt 0) {
        $matchedAny = $true
        Add-Line ("  - {0}: {1}" -f $item.Label, ($hits -join ", "))
    }
}
if (-not $matchedAny) {
    Add-Line "  未检测到列表中的常见叠加层/桌面美化/远程控制进程。"
}

# ----------------------------------------------------------------------
# 6. JarkViewer 程序信息（如果同目录或上级目录存在）
# ----------------------------------------------------------------------
Add-Section "6. JarkViewer 程序信息（如可定位）"

$searchDirs = @()
if ($PSScriptRoot) {
    $searchDirs += $PSScriptRoot
    $parent1 = Split-Path -Parent $PSScriptRoot
    if ($parent1) { $searchDirs += $parent1 }
}
$searchDirs += (Get-Location).Path
$searchDirs = @($searchDirs | Select-Object -Unique)

$foundExe = $null
foreach ($dir in $searchDirs) {
    $candidate = Join-Path $dir "JarkViewer.exe"
    if (Test-Path -LiteralPath $candidate) {
        $foundExe = Get-Item -LiteralPath $candidate
        break
    }
}

if ($foundExe) {
    $verInfo = $foundExe.VersionInfo
    Add-Line ("路径: {0}" -f $foundExe.FullName)
    Add-Line ("文件版本: {0}  |  产品版本: {1}" -f $verInfo.FileVersion, $verInfo.ProductVersion)
    Add-Line ("大小: {0} 字节  |  修改时间: {1}" -f $foundExe.Length, $foundExe.LastWriteTime.ToString("yyyy-MM-dd HH:mm:ss"))
    $dbPath = Join-Path $foundExe.DirectoryName "JarkViewer.db"
    Add-Line ("同目录 JarkViewer.db: {0}" -f (Test-Path -LiteralPath $dbPath))
} else {
    Add-Line "当前目录及脚本目录未找到 JarkViewer.exe（可将脚本放到 JarkViewer.exe 同目录运行以附带版本信息）。"
}

# ----------------------------------------------------------------------
# 保存报告（UTF-8 with BOM）
# ----------------------------------------------------------------------
$utf8Bom = New-Object System.Text.UTF8Encoding($true)
[System.IO.File]::WriteAllLines($OutFile, $lines, $utf8Bom)

Write-Host ""
Write-Host ("环境报告已生成: {0}" -f $OutFile) -ForegroundColor Green
