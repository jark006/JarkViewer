# 主界面导航冒烟：动态计算 DPI/客户区坐标，拖鸟瞰、悬停预览带、点击换图、滚轮与隐藏。
# 使用至少 5 张带编号的同目录图片；截图供像素比较及人工查看，不改文件关联或系统缓存。
# 只支持 PowerShell 7（pwsh）：下面的守卫会拒绝 Windows PowerShell 5.1，并提示怎么装 pwsh。
# 本文件必须保留 UTF-8 BOM——5.1 会把无 BOM 的 .ps1 按 ANSI 解码，脚本在跑到守卫之前就已经
# 乱码/语法报错，用户看到的是一句莫名其妙的报错，而不是这条提示。

param(
    [Parameter(Mandatory=$true)][string]$Exe,
    [Parameter(Mandatory=$true)][string]$Image,
    [Parameter(Mandatory=$true)][string]$OutDirectory,
    [switch]$CheckSettings
)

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
if ($CheckSettings -and -not ([IO.Path]::GetFullPath($Exe).StartsWith([IO.Path]::GetFullPath($env:TEMP), [StringComparison]::OrdinalIgnoreCase))) {
    throw 'CheckSettings requires an isolated executable copy under TEMP'
}
Add-Type -AssemblyName System.Drawing, System.Windows.Forms
Add-Type @"
using System; using System.Text; using System.Runtime.InteropServices;
public class NavigationCheck {
    [StructLayout(LayoutKind.Sequential)] public struct POINT { public int X, Y; }
    [StructLayout(LayoutKind.Sequential)] public struct RECT { public int Left, Top, Right, Bottom; }
    [DllImport("user32.dll")] public static extern bool SetProcessDPIAware();
    [DllImport("user32.dll")] public static extern bool GetClientRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern bool GetWindowRect(IntPtr h, out RECT r);
    [DllImport("user32.dll")] public static extern uint GetDpiForWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern bool ClientToScreen(IntPtr h, ref POINT p);
    [DllImport("user32.dll")] public static extern bool ScreenToClient(IntPtr h, ref POINT p);
    [DllImport("user32.dll")] public static extern bool SetCursorPos(int x, int y);
    [DllImport("user32.dll")] public static extern void mouse_event(uint f, int x, int y, uint data, UIntPtr e);
    [DllImport("user32.dll")] public static extern bool PrintWindow(IntPtr h, IntPtr dc, uint flags);
    [DllImport("user32.dll")] public static extern bool SetForegroundWindow(IntPtr h);
    [DllImport("user32.dll")] public static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] public static extern IntPtr GetWindow(IntPtr h, uint command);
    [DllImport("user32.dll")] public static extern bool BringWindowToTop(IntPtr h);
    [DllImport("user32.dll")] public static extern bool ShowWindow(IntPtr h, int c);
    [DllImport("user32.dll")] public static extern bool AttachThreadInput(uint a, uint b, bool f);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr h, out uint p);
    [DllImport("kernel32.dll")] public static extern uint GetCurrentThreadId();
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] public static extern int GetWindowText(IntPtr h, StringBuilder s, int n);
    public static string Title(IntPtr h) { var b = new StringBuilder(32768); GetWindowText(h,b,b.Capacity); return b.ToString(); }
    public static void Move(IntPtr h, int x, int y) { var p = new POINT {X=x,Y=y}; ClientToScreen(h, ref p); SetCursorPos(p.X,p.Y); }
    public static bool Focus(IntPtr h) {
        uint pid; uint current = GetCurrentThreadId();
        uint target = GetWindowThreadProcessId(h, out pid);
        uint fg = GetWindowThreadProcessId(GetForegroundWindow(), out pid);
        bool a = fg != current && AttachThreadInput(current,fg,true);
        bool b = target != current && AttachThreadInput(current,target,true);
        ShowWindow(h,3); BringWindowToTop(h); SetForegroundWindow(h);
        if(b) AttachThreadInput(current,target,false);
        if(a) AttachThreadInput(current,fg,false);
        return GetForegroundWindow() == h;
    }
}
"@
[void][NavigationCheck]::SetProcessDPIAware()
New-Item -ItemType Directory -Force $OutDirectory | Out-Null
function Start-TestProcess {
    $savedTestDirectory=$env:JARKVIEWER_UPDATE_TEST_DIR
    try {
        if($CheckSettings){ $env:JARKVIEWER_UPDATE_TEST_DIR=Split-Path ([IO.Path]::GetFullPath($Exe)) }
        Start-Process -FilePath $Exe -ArgumentList ('"'+$Image+'"') -PassThru
    }
    finally { $env:JARKVIEWER_UPDATE_TEST_DIR=$savedTestDirectory }
}
$proc = Start-TestProcess
try {
    $deadline=[DateTime]::UtcNow.AddSeconds(15)
    $focused=$false
    do {
        Start-Sleep -Milliseconds 250
        $proc.Refresh()
        if($proc.HasExited){ throw "App exited before creating a window: $($proc.ExitCode)" }
        $hwnd=$proc.MainWindowHandle
        if($hwnd -ne [IntPtr]::Zero){ $focused=[NavigationCheck]::Focus($hwnd) }
    } while(-not $focused -and [DateTime]::UtcNow -lt $deadline)
    if(-not $focused){ throw 'Cannot focus app window' }
    Start-Sleep -Milliseconds 1000
    $client = New-Object NavigationCheck+RECT
    [void][NavigationCheck]::GetClientRect($hwnd,[ref]$client)
    $w=$client.Right; $h=$client.Bottom; $s=[NavigationCheck]::GetDpiForWindow($hwnd)/96.0
    function Move-To($x,$y) {
        if([NavigationCheck]::GetForegroundWindow() -ne $hwnd){ throw 'Test window lost foreground' }
        [NavigationCheck]::Move($hwnd,[int]$x,[int]$y); Start-Sleep -Milliseconds 160
    }
    function Click-At($x,$y) {
        Move-To $x $y
        [NavigationCheck]::mouse_event(2,0,0,0,[UIntPtr]::Zero)
        Start-Sleep -Milliseconds 100
        [NavigationCheck]::mouse_event(4,0,0,0,[UIntPtr]::Zero)
        Start-Sleep -Milliseconds 800
    }
    function Read-NavigationState {
        $path=Join-Path (Split-Path $Exe) 'navigation-controls.txt'
        if(-not (Test-Path -LiteralPath $path)){ return @{} }
        $state=@{}
        foreach($line in [IO.File]::ReadAllLines($path)) {
            $pair=$line.Split('=',2)
            if($pair.Count -eq 2){ $state[$pair[0]]=$pair[1] }
        }
        return $state
    }
    function Click-Control($rect) {
        $values=@($rect.Split(' ') | ForEach-Object { [double]::Parse($_,[Globalization.CultureInfo]::InvariantCulture) })
        if($values.Count -ne 5 -or $values[4] -ne 1){ throw 'Target control is not visible' }
        $point=New-Object NavigationCheck+POINT
        $point.X=[int](($values[0]+$values[2])/2); $point.Y=[int](($values[1]+$values[3])/2)
        if(-not [NavigationCheck]::ScreenToClient($hwnd,[ref]$point)){ throw 'ScreenToClient failed' }
        Click-At $point.X $point.Y
    }
    function Save-Shot($name) {
        $r=New-Object NavigationCheck+RECT
        [void][NavigationCheck]::GetWindowRect($hwnd,[ref]$r)
        $b=New-Object System.Drawing.Bitmap(($r.Right-$r.Left),($r.Bottom-$r.Top))
        $g=[System.Drawing.Graphics]::FromImage($b)
        try {
            if([NavigationCheck]::GetWindow($hwnd,4) -ne [IntPtr]::Zero) {
                if([NavigationCheck]::GetForegroundWindow() -ne $hwnd){ throw 'Settings lost foreground' }
                $g.CopyFromScreen($r.Left,$r.Top,0,0,$b.Size)
            }
            else {
                $dc=$g.GetHdc()
                try { if(-not [NavigationCheck]::PrintWindow($hwnd,$dc,2)){ throw 'PrintWindow failed' } }
                finally { $g.ReleaseHdc($dc) }
            }
        }
        finally { $g.Dispose() }
        $path=Join-Path $OutDirectory ($name+'.png')
        $b.Save($path,[System.Drawing.Imaging.ImageFormat]::Png); $b.Dispose()
        Write-Output "captured=$path title=$([NavigationCheck]::Title($hwnd))"
    }
    Move-To ($w/2) ($h/2)
    [System.Windows.Forms.SendKeys]::SendWait('{UP 7}')
    Start-Sleep -Milliseconds 900
    Save-Shot '01-zoom'
    $edge=if($w -ge 500*$s){50*$s}else{$w/4}
    $bandWidth=$w-2*$edge-10*$s; $left=($w-$bandWidth)/2
    $panelWidth=[Math]::Min(200*$s,$bandWidth)
    $panelX=$left+$bandWidth-$panelWidth; $panelY=$h-154*$s
    Move-To ($panelX+$panelWidth*.5) ($panelY+72*$s)
    [NavigationCheck]::mouse_event(2,0,0,0,[UIntPtr]::Zero)
    Start-Sleep -Milliseconds 120
    for($n=1;$n -le 8;$n++){ Move-To ($panelX+$panelWidth*(.5-.03*$n)) ($panelY+(72-3*$n)*$s) }
    [NavigationCheck]::mouse_event(4,0,0,0,[UIntPtr]::Zero)
    Start-Sleep -Milliseconds 400
    Save-Shot '02-pan'
    Move-To ($panelX+$panelWidth*.5) ($panelY+72*$s)
    [NavigationCheck]::mouse_event(2,0,0,0,[UIntPtr]::Zero)
    Move-To -20 100
    [NavigationCheck]::mouse_event(4,0,0,0,[UIntPtr]::Zero)
    Move-To ($w/2) ($h/2)
    Save-Shot '03-outside-release'
    Move-To ($w/2) ($h-8*$s)
    Start-Sleep -Seconds 3
    Save-Shot '04-strip'
    $capacity=[Math]::Clamp([int][Math]::Floor(($bandWidth-52*$s)/(100*$s)),1,64)
    if($capacity -gt 1 -and $capacity % 2 -eq 0){ $capacity-- } # 与 NavigationOverlay 的奇数格一致
    $cellWidth=($bandWidth-52*$s)/$capacity
    $cellY=$h-61*$s
    $before=[NavigationCheck]::Title($hwnd)
    Click-At ($w/2+$cellWidth) $cellY # 点当前图右侧相邻格；宽窗口两侧可能留空
    $after=[NavigationCheck]::Title($hwnd)
    if($before -eq $after){ throw 'Thumbnail click did not change image' }
    Save-Shot '05-selected'
    [NavigationCheck]::mouse_event(0x0800,0,0,4294967176,[UIntPtr]::Zero)
    Start-Sleep -Seconds 2
    if([NavigationCheck]::Title($hwnd) -ne $after){ throw 'Strip wheel leaked to the main image' }
    Save-Shot '06-scrolled'
    Move-To ($w/2) ($h/2)
    Start-Sleep -Milliseconds 400
    Save-Shot '07-hidden'
    [System.Windows.Forms.SendKeys]::SendWait('{F1}')
    Start-Sleep -Milliseconds 800
    $owner=$hwnd
    $hwnd=[NavigationCheck]::GetForegroundWindow()
    if($hwnd -eq $owner -or [NavigationCheck]::GetWindow($hwnd,4) -ne $owner){ throw 'Native settings window missing' }
    Click-At (30*$s) (18*$s) # F1 打开帮助；切回常规页再验证缓存与鸟瞰设置。
    Save-Shot '08-settings'
    if($CheckSettings) {
        $stateDeadline=[DateTime]::UtcNow.AddSeconds(5)
        do {
            $state=Read-NavigationState
            if($state.ContainsKey('navigator')){ break }
            Start-Sleep -Milliseconds 100
        } while([DateTime]::UtcNow -lt $stateDeadline)
        if($state['navigator-enabled'] -ne '1'){ throw 'Navigator must initially be enabled' }
        # 先关闭导航带，避免当前目录缩略图在清理事务结束后立即重新写入缓存。
        Click-Control $state['navigator']
        $state=Read-NavigationState
        if($state['navigator-enabled'] -ne '0'){ throw 'Navigator checkbox did not change its value' }
        $settingsClient=New-Object NavigationCheck+RECT
        [void][NavigationCheck]::GetClientRect($hwnd,[ref]$settingsClient)
        # 常规页正文可独立滚动；先把真实的清理按钮滚入可见区域。
        for($attempt=0;$attempt -lt 8;$attempt++) {
            $state=Read-NavigationState
            if($state.ContainsKey('clear') -and $state['clear'].EndsWith(' 1')){ break }
            Move-To ($settingsClient.Right*.7) ($settingsClient.Bottom*.7)
            [NavigationCheck]::mouse_event(0x0800,0,0,4294966096,[UIntPtr]::Zero) # -1200，向下十格
            Start-Sleep -Milliseconds 250
        }
        $previousClearVersion=[uint64]$state['clear-version']
        Click-Control $state['clear']
        Save-Shot '09-cache-cleared'
        # 清理在缓存线程异步完成：空索引 = 64 字节文件头 + 1000*64 字节索引槽
        $cache=Join-Path (Split-Path $Exe) 'JarkViewer.thumbnail'
        $cacheDeadline=[DateTime]::UtcNow.AddSeconds(5)
        do {
            $state=Read-NavigationState
            if((Get-Item $cache).Length -eq 64064 -and $state['clear-done'] -eq '1' -and
               [uint64]$state['clear-version'] -gt $previousClearVersion){ break }
            Start-Sleep -Milliseconds 200
        } while([DateTime]::UtcNow -lt $cacheDeadline)
        if((Get-Item $cache).Length -ne 64064 -or $state['clear-done'] -ne '1' -or
           [uint64]$state['clear-version'] -le $previousClearVersion){ throw 'Cache clear did not publish a completed empty index' }
    }
    [System.Windows.Forms.SendKeys]::SendWait('{ESC}')
    Start-Sleep -Milliseconds 300
    $hwnd=$owner
    if([NavigationCheck]::GetForegroundWindow() -ne $hwnd){ throw 'Settings close did not restore main window' }
    if($CheckSettings){ Save-Shot '10-navigator-disabled' }
    Click-At ($w/2) ($h/2)
    Write-Output 'PASS: navigator drag, outside release, hover strip, direct selection, wheel isolation, hide, settings round trip'
}
finally {
    if(-not $proc.HasExited) {
        [void]$proc.CloseMainWindow()
        if(-not $proc.WaitForExit(4000)){ $proc.Kill() }
    }
}
if($CheckSettings) {
    $settings=Join-Path (Split-Path $Exe) 'JarkViewer.db'
    [xml]$config=Get-Content -LiteralPath $settings -Raw -Encoding utf8
    if($config.JarkViewerSettings.showNavigator.GetAttribute('value') -ne 'false'){ throw 'Navigator preference was not persisted' }
    $proc=Start-TestProcess
    try {
        Start-Sleep -Seconds 3
        $hwnd=$proc.MainWindowHandle
        if(-not [NavigationCheck]::Focus($hwnd)){ throw 'Cannot focus restarted app' }
        Start-Sleep -Milliseconds 400
        Save-Shot '11-disabled-after-restart'
        Write-Output 'PASS: cache cleared and navigator setting persisted across restart'
    }
    finally {
        if(-not $proc.HasExited) {
            [void]$proc.CloseMainWindow()
            if(-not $proc.WaitForExit(4000)){ $proc.Kill() }
        }
    }
}
