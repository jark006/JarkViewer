# 反向验证 check_source_invariants.ps1：逐项制造它该抓的错误，确认真会报错，
# 跑完按原字节还原（不用 git checkout——那会连未提交的改动一起抹掉）。
# 静态检查最危险的失效方式是"什么都抓不到"：正则写歪一个字符就照样打印 PASS，
# 所以每加一条检查，就在这个脚本里加一条对应的破坏。
# 只支持 PowerShell 7（pwsh）：下面的守卫会拒绝 Windows PowerShell 5.1，并提示怎么装 pwsh。
# 本文件必须保留 UTF-8 BOM——5.1 会把无 BOM 的 .ps1 按 ANSI 解码，脚本在跑到守卫之前就已经
# 乱码/语法报错，用户看到的是一句莫名其妙的报错，而不是这条提示。

param([string]$Root = (Split-Path -Parent $PSScriptRoot))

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

$ErrorActionPreference = "Stop"
$script:failed = $false
$script:breakCount = 0
$checkScript = Join-Path $PSScriptRoot "check_source_invariants.ps1"

function Test-Break([string]$name, [hashtable]$edits) {
    # $edits: 相对路径 -> @(old, new)；多文件各自替换
    $script:breakCount++
    $backup = @{}
    $checkerFailed = $false
    try {
        foreach ($path in $edits.Keys) {
            $full = Join-Path $Root $path
            $backup[$path] = [IO.File]::ReadAllBytes($full)

            if ($path -like "*.rc") {
                $text = [IO.File]::ReadAllText($full, [Text.Encoding]::Unicode)
                $encoding = [Text.Encoding]::Unicode
            }
            else {
                $text = [IO.File]::ReadAllText($full, [Text.Encoding]::UTF8)
                $encoding = New-Object Text.UTF8Encoding($true)
            }

            # 行尾自适应：片段统一按文件的实际情况换行（工作区里 CRLF / LF 都存在）
            $nl = if ($text.Contains("`r`n")) { "`r`n" } else { "`n" }
            $old = $edits[$path][0].Replace("`r`n", "`n").Replace("`n", $nl)
            $new = $edits[$path][1].Replace("`r`n", "`n").Replace("`n", $nl)
            if (-not $text.Contains($old)) { throw "找不到待破坏片段: $path ($($old.Substring(0, [Math]::Min(40, $old.Length))))" }
            [IO.File]::WriteAllText($full, $text.Replace($old, $new), $encoding)
        }

        & pwsh -NoProfile -File $checkScript *> $null
        $checkerFailed = ($LASTEXITCODE -ne 0)
    }
    finally {
        # 还原必须"尽力而为、逐个进行"：某一个文件被别的进程占着（最常见的是同时在跑
        # buildRelease/msbuild，或者编辑器开着）不能让其余文件留在破坏状态。占用通常是
        # 短暂的，先重试几次；实在还原不了就收集起来一起报，别静默留下半截破坏。
        $restoreFailed = @()
        foreach ($path in $backup.Keys) {
            $target = Join-Path $Root $path
            $restored = $false
            for ($attempt = 0; $attempt -lt 10 -and -not $restored; $attempt++) {
                try {
                    [IO.File]::WriteAllBytes($target, $backup[$path])
                    $restored = $true
                }
                catch {
                    Start-Sleep -Milliseconds 200
                }
            }
            if (-not $restored) { $restoreFailed += $path }
        }
        if ($restoreFailed.Count -gt 0) {
            throw ("文件还原失败（被占用？别在编译或编辑器打开时跑反向验证）：" + ($restoreFailed -join '、'))
        }
    }

    if ($checkerFailed) {
        Write-Host "  [ok] $name"
    }
    else {
        Write-Host "  [FAIL] $name —— 检查没抓到破坏" -ForegroundColor Red
        $script:failed = $true
    }
}

Write-Host "== 反向验证源码不变量检查 =="

Test-Break "窄表枚举 ID 重复" @{
    "JarkViewer/include/stringRes.h" = @("    Settings = 1,", "    Settings = 0,")
}

Test-Break "宽表枚举 ID 重复" @{
    "JarkViewer/include/stringRes.h" = @("    AssociationSuccessful = 2,", "    AssociationSuccessful = 0,")
}

Test-Break "窄表目录重复引用具名 ID" @{
    "JarkViewer/src/stringRes.cpp" = @('{UIStringId::Settings,', '{UIStringId::General,')
}

Test-Break "宽表目录重复引用具名 ID" @{
    "JarkViewer/src/stringRes.cpp" = @('{UIStringWideId::AssociationSuccessful,', '{UIStringWideId::Null,')
}

Test-Break "默认关联列表混入不支持的扩展名" @{
    "JarkViewer/include/jarkUtils.h" = @('tiff,webp" };', 'tiff,webp,fakeext" };')
}

Test-Break "README 静态清单缺一个格式" @{
    "README.md" = @("lep livp", "livp")
}

Test-Break "README RAW 清单多一个格式" @{
    "README.md" = @("srw x3f", "srw x3f x9z")
}

Test-Break "videoExt 少了 webm（三处视频清单不一致）" @{
    "JarkViewer/include/ImageDatabase.h" = @('L"ts", L"mxf", L"webm",', 'L"ts", L"mxf",')
}

Test-Break "README 音频清单缺一个格式" @{
    "README.md" = @("flac m4a m4b mka", "m4a m4b mka")
}

Test-Break "FormatSniffer 把音频扩展名判成视频（音频清单两处不一致）" @{
    "JarkViewer/src/FormatSniffer.cpp" = @('{ L"flac", FileFormat::Audio },', '{ L"flac", FileFormat::Video },')
}

Test-Break "英文 README 静态清单缺一个格式" @{
    "README_EN.md" = @("vtf wdp webp wmf", "vtf wdp wmf")
}

Test-Break "英文 README 音频清单缺一个格式" @{
    "README_EN.md" = @("flac m4a m4b mka", "m4a m4b mka")
}

Test-Break "PSD 解码顺序颠倒" @{
    "JarkViewer/src/ImageDatabase.cpp" = @(
        "        auto img = loadPSD(path, buf);`r`n        if (img.empty())`r`n            img = loadSTB(path, buf);",
        "        auto img = loadSTB(path, buf);`r`n        if (img.empty())`r`n            img = loadPSD(path, buf);")
}

Test-Break "ImageDatabase 析构删除 stopPreloadWorker" @{
    "JarkViewer/include/ImageDatabase.h" = @("        stopPreloadWorker();`r`n", "")
}

Test-Break "ImGui 右键菜单绘制函数被删除" @{
    "JarkViewer/src/D3D11App.cpp" = @("void D3D11App::drawContextMenu()", "void D3D11App::drawContextMenuBroken()")
}

Test-Break "应用层重新调用旧式系统弹窗" @{
    "JarkViewer/src/main.cpp" = @(
        "jark::ui::DialogService::instance().notice(UIStringWideId::NoImagesToBatch);",
        'MessageBoxW(nullptr, L"legacy", L"legacy", MB_OK);')
}

$resourceSource = Get-Content -LiteralPath (Join-Path $PSScriptRoot '../JarkViewer/JarkViewer.rc') -Raw -Encoding Unicode
$numericVersion = [regex]::Match($resourceSource, 'FILEVERSION\s+\d+,\d+,\d+,\d+').Value
Test-Break "版本号数字版与字符串版不一致" @{
    "JarkViewer/JarkViewer.rc" = @($numericVersion, "FILEVERSION 0,0,0,0")
}

$mainSource = Get-Content -LiteralPath (Join-Path $PSScriptRoot '../JarkViewer/src/main.cpp') -Raw -Encoding UTF8
$versionCode = [regex]::Match($mainSource, 'appVersionCode = \d+').Value
$lastLanguageBlock = [regex]::Match($resourceSource, '(?s)BLOCK "043904b0"\s+BEGIN.*?END').Value
foreach ($field in @('FileVersion', 'ProductVersion')) {
    Test-Break "版本号检查覆盖最后语言块 $field" @{
        "JarkViewer/JarkViewer.rc" = @($lastLanguageBlock,
            $lastLanguageBlock.Replace(('VALUE "' + $field + '", "2.1.0.0"'), ('VALUE "' + $field + '", "2.1.0.1"')))
    }
}
Test-Break "缩略图 DLL 版本号不一致" @{
    "JarkThumbnailProvider/JarkThumbnailProvider.rc" = @('FILEVERSION 2,1,0,0', 'FILEVERSION 2,1,0,1')
}
Test-Break ".filters 多余条目" @{
    "JarkViewer/JarkViewer.vcxproj.filters" = @('</Project>', '<ItemGroup><ClInclude Include="include\obsolete.h" /></ItemGroup></Project>')
}
Test-Break "递归诊断脚本缺 PowerShell 7 守卫" @{
    "tools/diagnostics/collect_env_report.ps1" = @("`$PSVersionTable.PSEdition -ne 'Core'", '$false')
}

Test-Break "更新比较用的版本码与资源版本不一致" @{
    "JarkViewer/src/main.cpp" = @($versionCode, "appVersionCode = 20900")
}

Test-Break "VS 工程漏收录一个源文件" @{
    "JarkViewer/JarkViewer.vcxproj" = @(
        ('    <ClCompile Include="src\InfoScreen.cpp" />' + "`n"), "")
}

Test-Break "VS 工程条目指向不存在的文件" @{
    "JarkViewer/JarkViewer.vcxproj" = @('<ClCompile Include="src\InfoScreen.cpp" />',
        '<ClCompile Include="src\InfoScreen2.cpp" />')
}

Test-Break ".filters 缺条目（与 vcxproj 不一一对应）" @{
    "JarkViewer/JarkViewer.vcxproj.filters" = @(
        ('    <ClCompile Include="src\InfoScreen.cpp">' + "`n"), "")
}

Test-Break ".ps1 缺 PowerShell 7 守卫" @{
    "tools/list_windows.ps1" = @("`$PSVersionTable.PSEdition -ne 'Core'", '$false')
}

Test-Break "工程关了多处理器编译 /MP" @{
    "JarkViewer/JarkViewer.vcxproj" = @('<MultiProcessorCompilation>true</MultiProcessorCompilation>',
        '<MultiProcessorCompilation>false</MultiProcessorCompilation>')
}

Test-Break "视频硬解段被删（只把 hw config 那一步拆掉）" @{
    "JarkViewer/src/MediaDecoder.cpp" = @("AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX",
        "AV_CODEC_HW_CONFIG_METHOD_HW_FRAMES_CTX")
}

Test-Break "软解排到硬解前面（硬解段被挪到软解之后）" @{
    "JarkViewer/src/MediaDecoder.cpp" = @("    // 1) 硬件优先。",
        "    auto early = avcodec_alloc_context3(softwareCodec);`r`n    // 1) 硬件优先。")
}

Write-Host ""
# 全部还原后再跑一遍完整检查，确认真文件恢复了
Test-Break "音频误用视频线程预算" @{
    "JarkViewer/src/MediaDecoder.cpp" = @('std::thread::hardware_concurrency(), 1u, 8u)) : 1;',
        'std::thread::hardware_concurrency(), 1u, 8u)) : 8;')
}
Test-Break "缓存停止丢失 wait 同步锁" @{
    "JarkViewer/include/ImageAssetCache.h" = @("std::lock_guard lock(preload_mutex);", "// removed stop lock")
}
Test-Break "批处理预览线程未 join" @{
    "JarkViewer/include/BatchWindow.h" = @("previewThread_.join();", "// removed preview join")
}
Test-Break "批处理 TLS 解码器错误创建预读子线程" @{
    "JarkViewer/src/BatchProcessor.cpp" = @("thread_local ImageDatabase database(false);", "thread_local ImageDatabase database(true);")
}
Test-Break "切图动画误查 move 后的指针" @{
    "JarkViewer/src/main.cpp" = @("animationMode = (!loaded || !transitionPrepared)", "animationMode = (!loadedAsset || !transitionPrepared)")
}
Test-Break "自检 stdout 忽略重定向" @{
    "JarkViewer/src/DecodeProbe.cpp" = @("if (!outputRedirected)", "if (true)")
}
Test-Break "自检 stderr 被强制接到控制台" @{
    "JarkViewer/src/DecodeProbe.cpp" = @('freopen_s(&stream, "CONOUT$", "w", stdout);',
        ('freopen_s(&stream, "CONOUT$", "w", stdout);' + "`n" + '            freopen_s(&stream, "CONOUT$", "w", stderr);'))
}

Test-Break "新增图像格式遗漏扩展名路由" @{
    "JarkViewer/src/FormatSniffer.cpp" = @('{ L"vtf", FileFormat::Vtf },', '{ L"vtf2", FileFormat::Vtf },')
}
Test-Break "缩略图扩展错误接管 Windows 光标" @{
    "JarkViewer/include/ThumbnailRegistrar.h" = @('L"tga", L"wp2", L"x3f",', 'L"tga", L"wp2", L"x3f", L"cur",')
}
Test-Break "缩略图工程遗漏共享 Aseprite 解码源" @{
    "JarkThumbnailProvider/JarkThumbnailProvider.vcxproj" = @('ClCompile Include="..\JarkViewer\src\AsepriteDecoder.cpp"', 'None Include="..\JarkViewer\src\AsepriteDecoder.cpp"')
}
Test-Break "原生模态窗口每帧无条件调用 DwmSetWindowAttribute" @{
    "JarkViewer/src/UiHost.cpp" = @('if (!window.appliedDark.has_value() || *window.appliedDark != dark_)', 'if (true)')
}
Test-Break "原生模态窗口静止态恢复无条件 GDI 背景擦除" @{
    "JarkViewer/src/UiHost.cpp" = @('if (!found->second.sizing && !needsThemePrime)', 'if (false)')
}
Test-Break "看图静止模态窗口退回持续 0ms 空刷" @{
    "JarkViewer/src/main.cpp" = @('return needsUiFrame() ? 0 : 50;', 'return anyWindowVisible() ? 0 : 50;')
}
Test-Break "工程重新关闭栈保护 /GS" @{
    "JarkViewer/JarkViewer.vcxproj" = @('<BufferSecurityCheck>true</BufferSecurityCheck>', '<BufferSecurityCheck>false</BufferSecurityCheck>')
}
Test-Break "工程重新关闭 /sdl 安全编译检查" @{
    "JarkViewer/JarkViewer.vcxproj" = @('<SDLCheck>true</SDLCheck>', '<SDLCheck>false</SDLCheck>')
}
Test-Break "工程移除 CFG 编译选项" @{
    "JarkViewer/JarkViewer.vcxproj" = @('/guard:cf /utf-8 /Zc:__cplusplus', '/utf-8 /Zc:__cplusplus')
}
Test-Break "工程移除 CET 链接选项" @{
    "JarkViewer/JarkViewer.vcxproj" = @('/guard:cf /CETCOMPAT /PDBALTPATH:%_PDB%', '/guard:cf /PDBALTPATH:%_PDB%')
}
Test-Break "vcpkg triplet 移除第三方 CFG 编译选项" @{
    "tools/dependencies/triplets/x64-jarkviewer.cmake" = @('set(VCPKG_CXX_FLAGS_RELEASE "/guard:cf")', 'set(VCPKG_CXX_FLAGS_RELEASE "")')
}
Test-Break "工程重新启用 /fp:fast" @{
    "JarkViewer/JarkViewer.vcxproj" = @('<FloatingPointModel>Precise</FloatingPointModel>', '<FloatingPointModel>Fast</FloatingPointModel>')
}
Test-Break "应用清单缺失 longPathAware" @{
    "JarkViewer/JarkViewer.manifest" = @('<longPathAware xmlns="http://schemas.microsoft.com/SMI/2016/WindowsSettings">true</longPathAware>', '')
}
Test-Break "MediaDecoder 重新启用 FFmpeg 网络层" @{
    "JarkViewer/src/MediaDecoder.cpp" = @('rawContext->io_open = denyExternalIoOpen;', 'avformat_network_init();')
}
Test-Break "ThumbnailService 后台解码错误启用预读线程" @{
    "JarkViewer/src/ThumbnailService.cpp" = @('ImageDatabase database(false);', 'ImageDatabase database;')
}
Test-Break "main.cpp 重新引入 detached 线程" @{
    "JarkViewer/src/main.cpp" = @('frameExportThread_.join();', 'frameExportThread_.detach();')
}

Test-Break "OpenCV 移除解码尺寸检查" @{
    "tools/opencv-jarkviewer.patch" = @('+    CV_Assert(pixels <= jarkDecodeLimits.maxPixels);', '+    // removed pixel limit')
}
Test-Break "主程序丢失覆盖后处理的解码预算" @{
    "JarkViewer/src/ImageDatabase.cpp" = @('jark::ImageDecodeScope decodeScope;', '// removed decode scope')
}
Test-Break "透明显示层级退回普通 resize" @{
    "JarkViewer/src/ImageResampler.cpp" = @('level = resizeStraightAlphaArea(current, size);', 'cv::resize(current, level, size);')
}
Test-Break "透明 CPU 缩小退回整块浮点采样" @{
    "JarkViewer/src/ImageResampler.cpp" = @('scaled = resizeStraightAlphaArea(crop, scaledSize);', 'cv::resize(crop, scaled, scaledSize);')
}
Test-Break "PNG 错误跳转重新保存 MSVC intrinsic 地址" @{
    "tools/opencv-jarkviewer.patch" = @('+    if (setjmp(JARK_PNG_JMPBUF(m_png_ptr)))', '+    if (setjmp(png_jmpbuf(m_png_ptr)))')
}

& pwsh -NoProfile -File $checkScript *> $null
$restored = ($LASTEXITCODE -eq 0)

if ($script:failed -or -not $restored) {
    Write-Host "反向验证存在失败项（或还原后检查未通过）" -ForegroundColor Red
    exit 1
}
Write-Host "反向验证全部通过：$($script:breakCount) 项破坏全被抓到，文件已按原字节还原" -ForegroundColor Green
exit 0
