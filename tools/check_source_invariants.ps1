# 源码不变量检查：查一批"跑起来也看不出来、但一改就会悄悄坏"的约定。
# 只读源码，几秒钟出结果；提交前可单独跑。反向验证见 verify_source_invariant_checks.ps1
# （逐项制造错误确认真会报错——静态检查最危险的失效方式是写歪了正则照样 PASS）。
#
# 检查项：
#   1/2. 两张多语言目录的具名 ID 与稳定编号一一对应，目录顺序不参与编号
#   3.   默认关联列表（defaultExtList）都在 supportExt/supportRaw 里
#   4/5. 中文 README 的静态/RAW 格式清单与代码里的集合完全一致
#   6/6b. 视频/音频扩展名清单（代码 ↔ README）一致，且音频不得混进看图/视频清单
#   6c.  英文 README 的静态/RAW/视频/音频四张清单与代码一致（它曾落后中文一整轮）
#   7.   PSD 解码顺序是 psd_sdk 优先、stb 兜底（反了 16 位 RLE 会全透明且不报错）
#   8.   ImageDatabase 析构里先停图像缓存预读线程（不然退出时在途解码访问已释放成员）
#   9.   右键菜单加速键不重复（重复时只有先出现的那个能按）
#   10.  main.cpp / .rc 字符串版 / .rc 数字版 版本号一致（升级时最容易漏改 .rc 数字）
#   11.  VS 工程收齐了自有源码/头文件，且 .filters 与 .vcxproj 条目一一对应、路径都存在
#        （漏收录的文件在 VS 里根本看不到，重命名的旧条目会指向不存在的文件）
#   12.  所有 .ps1 带 UTF-8 BOM 且含 PowerShell 7 守卫（无 BOM 时 5.1 会在跑到守卫前就语法报错）
#   13.  两个工程的每个配置都开了多处理器编译 /MP（丢了它全量重编退回单核，且不会有任何报错）
#   14.  视频解码是"先试硬解（D3D11VA）、不行再回退软解"（硬解段被删掉只是静默变慢，不报错）
#   18.  新图像格式同步导航/嗅探/Shell 关联，两个工程编译同一套解码源码
#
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

function Read-Source([string]$relative) {
    return Get-Content -Raw -LiteralPath (Join-Path $Root $relative) -Encoding UTF8
}

function Report([bool]$ok, [string]$name) {
    if ($ok) { Write-Host "  [ok] $name" }
    else { Write-Host "  [FAIL] $name" -ForegroundColor Red; $script:failed = $true }
}

Write-Host "== 源码不变量检查 =="

# 1/2. 字符串目录具名 ID
$stringRes = Read-Source "JarkViewer/src/stringRes.cpp"
$stringResHeader = Read-Source "JarkViewer/include/stringRes.h"

function Test-StringCatalog([string]$enumName, [string]$entriesName) {
    $enumPattern = "enum class $([regex]::Escape($enumName))\s*:\s*std::uint32_t\s*\{(?<body>.*?)\};"
    $enumMatch = [regex]::Match($stringResHeader, $enumPattern, [System.Text.RegularExpressions.RegexOptions]::Singleline)
    $entryDeclaration = "constexpr LocalizedEntry<$enumName> $entriesName[] = {"
    $entryStart = $stringRes.IndexOf($entryDeclaration)
    $entryEnd = if ($entryStart -ge 0) { $stringRes.IndexOf("`n};", $entryStart) } else { -1 }
    if (-not $enumMatch.Success -or $entryStart -lt 0 -or $entryEnd -lt 0) {
        Report $false "$entriesName 找不到具名 ID 或目录"
        return
    }

    $enumMembers = [regex]::Matches($enumMatch.Groups["body"].Value, '(?m)^\s*(?<name>\w+)\s*=\s*(?<id>\d+),\s*$')
    $enumIds = @{}
    $enumValues = @{}
    foreach ($member in $enumMembers) {
        $name = $member.Groups["name"].Value
        $id = [int]$member.Groups["id"].Value
        if ($name -eq "Count") { $enumCount = $id; continue }
        if ($enumIds.ContainsKey($name) -or $enumValues.ContainsKey($id)) {
            $enumIds["__duplicate__"] = $true
        }
        $enumIds[$name] = $id
        $enumValues[$id] = $true
    }

    $entryBlock = $stringRes.Substring($entryStart, $entryEnd - $entryStart)
    $entryMatches = [regex]::Matches($entryBlock, "(?m)^\s*\{\s*$([regex]::Escape($enumName))::(?<name>\w+)\s*,\s*\{")
    $entryNames = @{}
    foreach ($entry in $entryMatches) {
        $name = $entry.Groups["name"].Value
        if ($entryNames.ContainsKey($name)) { $entryNames["__duplicate__"] = $true }
        $entryNames[$name] = $true
    }

    $valid = $enumCount -gt 0 -and $enumValues.Count -eq $enumCount -and
        $entryMatches.Count -eq $enumCount -and $entryNames.Count -eq $enumCount -and
        -not $enumIds.ContainsKey("__duplicate__") -and -not $entryNames.ContainsKey("__duplicate__")
    for ($id = 0; $id -lt $enumCount; $id++) {
        if (-not $enumValues.ContainsKey($id)) { $valid = $false }
    }
    foreach ($name in $entryNames.Keys) {
        if ($name -eq "__duplicate__") { continue }
        if (-not $enumIds.ContainsKey($name)) { $valid = $false }
    }
    foreach ($name in $enumIds.Keys) {
        if ($name -eq "__duplicate__") { continue }
        if (-not $entryNames.ContainsKey($name)) { $valid = $false }
    }
    Report $valid "$entriesName 的具名 ID 唯一且完整（$enumCount 项）"
}

Test-StringCatalog "UIStringId" "UIStringEntries"
Test-StringCatalog "UIStringWideId" "UIStringWideEntries"

# 3. 默认关联列表
$jarkUtils = Read-Source "JarkViewer/include/jarkUtils.h"
$imageDbHeader = Read-Source "JarkViewer/include/ImageDatabase.h"

function Get-ExtSet([string]$text, [string]$marker) {
    $start = $text.IndexOf($marker)
    $end = $text.IndexOf("};", $start)
    $block = $text.Substring($start, $end - $start)
    $set = [System.Collections.Generic.HashSet[string]]::new()
    foreach ($match in [regex]::Matches($block, 'L"([a-z0-9]+)"')) {
        [void]$set.Add($match.Groups[1].Value)
    }
    return $set
}

$supportExt = Get-ExtSet $imageDbHeader "supportExt{"
$supportRaw = Get-ExtSet $imageDbHeader "supportRaw{"
$videoExt = Get-ExtSet $imageDbHeader "videoExt{"
$defaultList = [regex]::Match($jarkUtils, 'defaultExtList\{\s*"([^"]+)"').Groups[1].Value -split ','
$missingDefaults = @($defaultList | Where-Object { -not $supportExt.Contains($_) -and -not $supportRaw.Contains($_) })
Report ($missingDefaults.Count -eq 0) "默认关联列表全部在 supportExt/supportRaw 里"
$missingDefaults | ForEach-Object { Write-Host "    缺失: $_" }

# 4/5. 中文 README 格式清单
$readme = Read-Source "README.md"
function Get-ReadmeList([string]$pattern) {
    $value = [regex]::Match($readme, $pattern).Groups[1].Value
    $set = [System.Collections.Generic.HashSet[string]]::new()
    foreach ($item in ($value -split ' ')) { if ($item) { [void]$set.Add($item) } }
    return $set
}

$readmeStatic = Get-ReadmeList '- \*\*静态\*\*：`([^`]+)`'
$readmeRaw = Get-ReadmeList '- \*\*RAW\*\*：`([^`]+)`'

$staticDiff = @()
foreach ($ext in $supportExt) { if (-not $readmeStatic.Contains($ext)) { $staticDiff += "README 缺 $ext" } }
foreach ($ext in $readmeStatic) { if (-not $supportExt.Contains($ext)) { $staticDiff += "README 多 $ext" } }
Report ($staticDiff.Count -eq 0) "README 静态清单 == supportExt（$($supportExt.Count) 项）"
$staticDiff | Select-Object -First 6 | ForEach-Object { Write-Host "    $_" }

$rawDiff = @()
foreach ($ext in $supportRaw) { if (-not $readmeRaw.Contains($ext)) { $rawDiff += "README 缺 $ext" } }
foreach ($ext in $readmeRaw) { if (-not $supportRaw.Contains($ext)) { $rawDiff += "README 多 $ext" } }
Report ($rawDiff.Count -eq 0) "README RAW 清单 == supportRaw（$($supportRaw.Count) 项）"
$rawDiff | Select-Object -First 6 | ForEach-Object { Write-Host "    $_" }

# 6. 视频扩展名三处一致：ImageDatabase::videoExt、FormatSniffer 判为 Video 的扩展名表、README 视频清单。
#    这一条是"视频归独立播放器、图片走看图"的唯一判定（jark::isVideoFile 查 FormatSniffer 那张表），
#    三处一旦走偏就会出现"列表里点开却跳到播放器"或"进了播放器又说不是视频"。
$readmeVideo = Get-ReadmeList '- \*\*视频\*\*[^`]*`([^`]+)`'
$snifferCpp = Read-Source "JarkViewer/src/FormatSniffer.cpp"
$snifferVideo = [System.Collections.Generic.HashSet[string]]::new()
foreach ($match in [regex]::Matches($snifferCpp, 'L"([a-z0-9]+)",\s*FileFormat::Video')) {
    [void]$snifferVideo.Add($match.Groups[1].Value)
}
$videoDiff = @()
foreach ($ext in $videoExt) {
    if (-not $snifferVideo.Contains($ext)) { $videoDiff += "FormatSniffer 没把 $ext 判为 Video" }
    if (-not $readmeVideo.Contains($ext)) { $videoDiff += "README 缺 $ext" }
    if ($supportExt.Contains($ext)) { $videoDiff += "$ext 同时在 supportExt 里（看图列表会出现它）" }
}
foreach ($ext in $snifferVideo) { if (-not $videoExt.Contains($ext)) { $videoDiff += "videoExt 缺 $ext" } }
foreach ($ext in $readmeVideo) { if (-not $videoExt.Contains($ext)) { $videoDiff += "README 多 $ext" } }
Report ($videoDiff.Count -eq 0) "视频扩展名一致：videoExt == FormatSniffer[Video] == README（$($videoExt.Count) 项）"
$videoDiff | Select-Object -First 6 | ForEach-Object { Write-Host "    $_" }

# 6b. 音频扩展名两处一致：FormatSniffer 判为 Audio 的扩展名表、README 音频清单。
#     音频没有 ImageDatabase 侧的集合（播放器只按扩展名判定 jark::isAudioFile），
#     所以是两处而不是三处；两份名单走偏的表现是"README 说支持、实际打不开"
#     或"能打开却不在宣传清单里"。音频扩展名**不能**进 supportExt/videoExt：
#     进了 supportExt 就会出现在看图翻页列表里（点开却跳到播放器，规则就不唯一了）。
$readmeAudio = Get-ReadmeList '- \*\*音频\*\*[^`]*`([^`]+)`'
$snifferAudio = [System.Collections.Generic.HashSet[string]]::new()
foreach ($match in [regex]::Matches($snifferCpp, 'L"([a-z0-9]+)",\s*FileFormat::Audio')) {
    [void]$snifferAudio.Add($match.Groups[1].Value)
}
$audioDiff = @()
foreach ($ext in $snifferAudio) {
    if (-not $readmeAudio.Contains($ext)) { $audioDiff += "README 缺 $ext" }
    if ($supportExt.Contains($ext)) { $audioDiff += "$ext 同时在 supportExt 里（看图列表会出现它）" }
    if ($videoExt.Contains($ext)) { $audioDiff += "$ext 同时在 videoExt 里（该按音频还是视频判？）" }
}
foreach ($ext in $readmeAudio) { if (-not $snifferAudio.Contains($ext)) { $audioDiff += "FormatSniffer 没把 $ext 判为 Audio" } }
Report ($audioDiff.Count -eq 0) "音频扩展名一致：FormatSniffer[Audio] == README（$($snifferAudio.Count) 项）"
$audioDiff | Select-Object -First 6 | ForEach-Object { Write-Host "    $_" }

# 6c. 英文 README 的四张格式清单：静态/RAW 对 supportExt/supportRaw，视频/音频对
#     FormatSniffer 的表（视频还与 videoExt 相同）。英文那份**曾经落后中文一整轮**——
#     加了独立播放器与音频支持却没同步，所以单独查一遍，两处清单必须逐项相同。
function Compare-ExtList([string]$text, [string]$pattern, $expected, [string]$label) {
    $diffs = @()
    $found = [System.Collections.Generic.HashSet[string]]::new()
    foreach ($item in ([regex]::Match($text, $pattern).Groups[1].Value -split ' ')) {
        if ($item) { [void]$found.Add($item) }
    }
    if ($found.Count -eq 0) { return @("$label 清单读不出来（正则没匹配上）") }
    foreach ($ext in $expected) { if (-not $found.Contains($ext)) { $diffs += "$label 缺 $ext" } }
    foreach ($ext in $found) { if (-not $expected.Contains($ext)) { $diffs += "$label 多 $ext" } }
    return $diffs
}

$readmeEn = Read-Source "README_EN.md"
$enDiff = @()
$enDiff += Compare-ExtList $readmeEn '- +\*\*Static\*\*[^`]*`([^`]+)`' $supportExt "静态"
$enDiff += Compare-ExtList $readmeEn '- +\*\*RAW\*\*[^`]*`([^`]+)`' $supportRaw "RAW"
$enDiff += Compare-ExtList $readmeEn '- +\*\*Video\*\*[^`]*`([^`]+)`' $videoExt "视频"
$enDiff += Compare-ExtList $readmeEn '- +\*\*Audio\*\*[^`]*`([^`]+)`' $snifferAudio "音频"
Report ($enDiff.Count -eq 0) `
    "README_EN 四张格式清单与代码一致（静态 $($supportExt.Count) / RAW $($supportRaw.Count) / 视频 $($videoExt.Count) / 音频 $($snifferAudio.Count) 项）"
$enDiff | Select-Object -First 6 | ForEach-Object { Write-Host "    $_" }

# 7. PSD 解码顺序
$imageDbCpp = Read-Source "JarkViewer/src/ImageDatabase.cpp"
$psdCaseIndex = $imageDbCpp.IndexOf("case jark::FileFormat::Psd:")
if ($psdCaseIndex -ge 0) {
    $psdBlock = $imageDbCpp.Substring($psdCaseIndex, [Math]::Min(800, $imageDbCpp.Length - $psdCaseIndex))
    $psdFirst = $psdBlock.IndexOf("loadPSD(")
    $stbFallback = $psdBlock.IndexOf("loadSTB(")
    Report ($psdFirst -ge 0 -and $stbFallback -ge 0 -and $psdFirst -lt $stbFallback) `
        "PSD 解码顺序 psd_sdk 优先、stb 兜底"
}
else {
    Report $false "找不到 PSD 解码分支"
}

# 8. 图像缓存预读线程在派生类析构里先停
$dtorIndex = $imageDbHeader.IndexOf("~ImageDatabase()")
if ($dtorIndex -ge 0) {
    $dtorBlock = $imageDbHeader.Substring($dtorIndex, [Math]::Min(400, $imageDbHeader.Length - $dtorIndex))
    Report ($dtorBlock.Contains("stopPreloadWorker")) "ImageDatabase 析构先停预读线程"
}
else {
    Report $false "找不到 ~ImageDatabase"
}

# 9. ImGui 右键菜单的命令项唯一且完整（系统 HMENU 已统一迁移到主题化 ImGui Popup）
$d3dCpp = Read-Source "JarkViewer/src/D3D11App.cpp"
$menuStart = $d3dCpp.IndexOf("void D3D11App::drawContextMenu()")
$menuEnd = $d3dCpp.Length
if ($menuStart -ge 0 -and $menuEnd -gt $menuStart) {
    $menuBlock = $d3dCpp.Substring($menuStart, $menuEnd - $menuStart)
    $commands = @([regex]::Matches($menuBlock, 'ContextMenu::(\w+)') | ForEach-Object { $_.Groups[1].Value })
    $duplicates = @($commands | Group-Object | Where-Object { $_.Count -gt 1 })
    Report ($commands.Count -ge 25 -and $duplicates.Count -eq 0) `
        "ImGui 右键菜单命令唯一且完整（$($commands.Count) 项）"
    $duplicates | ForEach-Object { Write-Host "    重复命令: $($_.Name) x $($_.Count)" }
}
else {
    Report $false "找不到 ImGui 右键菜单绘制函数"
}

# 9b. 应用层禁止重新引入旧式系统弹窗/菜单/文件选择器；DialogService 的启动失败兜底
#      是唯一允许保留 MessageBoxW 的位置，打印驱动对话框属于独立的系统能力。
$legacyApiPattern = 'MessageBoxW|CreatePopupMenu|TrackPopupMenu|AppendMenuW|GetOpenFileNameW|GetSaveFileNameW|SHBrowseForFolderW'
$legacyCalls = @()
foreach ($file in @(Get-ChildItem -LiteralPath (Join-Path $Root "JarkViewer/src") -File -Filter *.cpp) +
    @(Get-ChildItem -LiteralPath (Join-Path $Root "JarkViewer/include") -File -Filter *.h)) {
    if ($file.Name -in @("DialogService.cpp", "stringRes.h")) { continue }
    $legacyCalls += @(Select-String -LiteralPath $file.FullName -Pattern $legacyApiPattern)
}
Report ($legacyCalls.Count -eq 0) "应用层不再直接调用旧式系统弹窗、菜单和文件选择 API"
$legacyCalls | Select-Object -First 6 | ForEach-Object { Write-Host "    $($_.Path):$($_.LineNumber)" }

# 10. 版本号一致
$mainCpp = Read-Source "JarkViewer/src/main.cpp"
$rc = Get-Content -Raw -LiteralPath (Join-Path $Root "JarkViewer/JarkViewer.rc") -Encoding Unicode
$appVersion = [regex]::Match($mainCpp, 'appVersion = L"v([0-9]+\.[0-9]+)').Groups[1].Value
$appVersionCode = [regex]::Match($mainCpp, 'appVersionCode\s*=\s*([0-9]+)').Groups[1].Value
$versionProblems = @()
foreach ($resource in @('JarkViewer/JarkViewer.rc', 'JarkThumbnailProvider/JarkThumbnailProvider.rc')) {
    $resourceText = Get-Content -Raw -LiteralPath (Join-Path $Root $resource) -Encoding Unicode
    $fileVersion = [regex]::Match($resourceText, 'FILEVERSION\s+([0-9,]+)').Groups[1].Value
    $productVersion = [regex]::Match($resourceText, 'PRODUCTVERSION\s+([0-9,]+)').Groups[1].Value
    $numberParts = $fileVersion -split ','
    $rcCode = if ($numberParts.Count -eq 4) { [int]$numberParts[0] * 10000 + [int]$numberParts[1] * 100 + [int]$numberParts[2] } else { -1 }
    $strings = @([regex]::Matches($resourceText, 'VALUE "(?:FileVersion|ProductVersion)", "([0-9.]+)"'))
    $blocks = [regex]::Matches($resourceText, 'BLOCK "[0-9a-fA-F]{8}"').Count
    $badStrings = @($strings | Where-Object { $_.Groups[1].Value -ne ($numberParts -join '.') })
    foreach ($block in [regex]::Matches($resourceText, '(?s)BLOCK "[0-9a-fA-F]{8}"\s+BEGIN(.*?)END')) {
        foreach ($field in @('FileVersion', 'ProductVersion')) {
            $values = [regex]::Matches($block.Groups[1].Value, ('VALUE "' + $field + '", "([0-9.]+)"'))
            if ($values.Count -ne 1 -or $values[0].Groups[1].Value -ne ($numberParts -join '.')) { $badStrings += $block }
        }
    }
    if ($appVersion -eq '' -or ($numberParts[0..1] -join '.') -ne $appVersion -or
        $appVersionCode -eq '' -or [int]$appVersionCode -ne $rcCode -or
        $fileVersion -ne $productVersion -or $blocks -eq 0 -or $strings.Count -ne 2 * $blocks -or $badStrings.Count) {
        $versionProblems += $resource
    }
}
Report ($versionProblems.Count -eq 0) "版本号一致（main 展示 v$appVersion / code $appVersionCode / 两个资源全部语言块 FileVersion、ProductVersion）"
$versionProblems | ForEach-Object { Write-Host "    版本不一致: $_" }

# 11. VS 工程文件列表（漏收录的文件在 VS 里看不到、IntelliSense 也跳不过去；改文件名后
#     .filters 里的旧条目会指向不存在的路径）。两个工程都查。
$itemPattern = '<(?:ClCompile|ClInclude|ResourceCompile|Image|None) Include="([^"]+)"'
foreach ($project in @(@{Name = "JarkViewer"; Dir = "JarkViewer" },
                       @{Name = "JarkThumbnailProvider"; Dir = "JarkThumbnailProvider" })) {
    $base = "$($project.Dir)/$($project.Name)"
    $projectItems = [System.Collections.Generic.HashSet[string]]::new()
    foreach ($m in [regex]::Matches((Read-Source "$base.vcxproj"), $itemPattern)) {
        [void]$projectItems.Add($m.Groups[1].Value)
    }
    $filterItems = [System.Collections.Generic.HashSet[string]]::new()
    foreach ($m in [regex]::Matches((Read-Source "$base.vcxproj.filters"), $itemPattern)) {
        [void]$filterItems.Add($m.Groups[1].Value)
    }

    $ownMissing = @()
    foreach ($dir in @("src", "include")) {
        $fullDir = Join-Path $Root "$($project.Dir)/$dir"
        if (-not (Test-Path -LiteralPath $fullDir)) { continue }
        foreach ($file in Get-ChildItem -LiteralPath $fullDir -File) {
            if ($file.Extension -notin @(".cpp", ".h")) { continue }
            # include 根目录下的第三方单文件头也要收录（归到"第三方"）；库目录里的头不查
            $relative = "$dir\$($file.Name)"
            if (-not $projectItems.Contains($relative)) { $ownMissing += $relative }
        }
    }

    $staleInProject = @($projectItems | Where-Object {
            -not (Test-Path -LiteralPath (Join-Path $Root "$($project.Dir)/$_")) })
    $filtersMismatch = @($projectItems | Where-Object { -not $filterItems.Contains($_) }) +
        @($filterItems | Where-Object { -not $projectItems.Contains($_) })

    Report ($ownMissing.Count -eq 0) "$($project.Name)：工程收录了所有自有源码/头文件（漏收 $($ownMissing.Count)）"
    Report ($staleInProject.Count -eq 0) "$($project.Name)：工程条目都指向存在的文件（失效 $($staleInProject.Count)）"
    Report ($filtersMismatch.Count -eq 0) "$($project.Name)：.vcxproj 与 .filters 条目一一对应（缺 $($filtersMismatch.Count)）"
    $ownMissing | Select-Object -First 5 | ForEach-Object { Write-Host "    漏收录: $_" }
    $staleInProject | Select-Object -First 5 | ForEach-Object { Write-Host "    失效条目: $_" }
    $filtersMismatch | Select-Object -First 3 | ForEach-Object { Write-Host "    缺筛选器条目: $_" }
}

# 12. 所有 .ps1 都带 UTF-8 BOM，且有 PowerShell 7 守卫。
#     BOM 不是洁癖：5.1 把无 BOM 的 .ps1 按 ANSI 解码，中文注释会先把它自己解析崩，
#     用户看到的是"表达式或语句中的 '.' 后缺少表达式"这种莫名其妙的报错，而不是守卫
#     那句"请改用 pwsh"。守卫被删/被改则等于放 5.1 进来跑（buildRelease 会静默退化成
#     Debug 构建）。这两个都是"改了看不出来、只有在 5.1 上跑才炸"的约定。
$psScripts = @(Get-ChildItem -LiteralPath $Root -Filter *.ps1 -File) +
    @(Get-ChildItem -LiteralPath (Join-Path $Root "tools") -Filter *.ps1 -File -Recurse)
$psGuard = '$PSVersionTable.PSEdition -ne ' + "'Core'"
$psProblems = @()
foreach ($script in $psScripts) {
    $bytes = [IO.File]::ReadAllBytes($script.FullName)
    if ($bytes.Length -lt 3 -or $bytes[0] -ne 0xEF -or $bytes[1] -ne 0xBB -or $bytes[2] -ne 0xBF) {
        $psProblems += "$($script.Name) 缺 UTF-8 BOM"
    }
    if (-not (Get-Content -Raw -LiteralPath $script.FullName -Encoding UTF8).Contains($psGuard)) {
        $psProblems += "$($script.Name) 缺 PowerShell 7 守卫"
    }
}
Report ($psProblems.Count -eq 0) "所有 .ps1 带 UTF-8 BOM 且有 PowerShell 7 守卫（$($psScripts.Count) 个）"
$psProblems | Select-Object -First 6 | ForEach-Object { Write-Host "    $_" }

# 13. 两个工程都要开多处理器编译（/MP = `<MultiProcessorCompilation>true</...>`）。
#     MSBuild 的 /m 只在**工程之间**并行，本解决方案就两个工程、看图独占大头；工程内部的
#     .cpp 是靠 /MP 才并行的。这个开关掉了不会有任何报错，只是全量重编退回单核（实测 8 个
#     源文件：关着 max cl=1 / 36s，开着 max cl=9 / 14s），所以专门盯一下。
$mpMissing = @()
foreach ($project in @("JarkViewer/JarkViewer.vcxproj", "JarkThumbnailProvider/JarkThumbnailProvider.vcxproj")) {
    $text = Read-Source $project
    $configs = ([regex]::Matches($text, '<ItemDefinitionGroup')).Count
    $enabled = ([regex]::Matches($text, '<MultiProcessorCompilation>true</MultiProcessorCompilation>')).Count
    if ($enabled -lt $configs) { $mpMissing += "$($project) 只有 $enabled/$configs 个配置开了 /MP" }
}
Report ($mpMissing.Count -eq 0) "两个工程的每个配置都开了多处理器编译 /MP"
$mpMissing | ForEach-Object { Write-Host "    $_" }

# 14. MediaDecoder 的视频解码必须是"先试硬解（D3D11VA）、不行再回退软解"。
#     硬解那一段被删掉、被绕过、或者顺序反过来（先软解就 return 了），运行时不会有任何报错，
#     只是 CPU 占用悄悄涨回去、4K/HEVC 又开始卡——跟第 13 项的 /MP 同一类失效方式，所以钉住：
#     三件套（挑硬解档 / 建设备 / 挂到解码上下文上）+ 运行期回退 + 软解兜底都在，且硬解排在前面。
$decoderCpp = Read-Source "JarkViewer/src/MediaDecoder.cpp"
$hwConfigAnchor = $decoderCpp.IndexOf("AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX")
$hwDeviceAnchor = $decoderCpp.IndexOf("av_hwdevice_ctx_create")
$hwAttachAnchor = $decoderCpp.IndexOf("context->hw_device_ctx = av_buffer_ref")
$hwFormatAnchor = $decoderCpp.IndexOf("context->get_format = &")
$hwFallbackAnchor = $decoderCpp.IndexOf("switchVideoToSoftwareDecode")
$softOpenAnchor = $decoderCpp.IndexOf("avcodec_alloc_context3(softwareCodec)")
Report (($hwConfigAnchor -ge 0) -and ($hwDeviceAnchor -ge 0) -and ($hwAttachAnchor -ge 0) -and
        ($hwFormatAnchor -ge 0) -and ($hwFallbackAnchor -ge 0) -and ($softOpenAnchor -ge 0)) `
    "视频解码保留硬解三件套 + 运行期回退 + 软解兜底"
Report (($hwAttachAnchor -ge 0) -and ($softOpenAnchor -ge 0) -and ($hwAttachAnchor -lt $softOpenAnchor)) `
    "硬解排在软解之前（软解是回退，不是主路）"

Report ($decoderCpp -match 'context->thread_count = isVideoStream\s*\?\s*static_cast<int>\(std::clamp\(std::thread::hardware_concurrency\(\), 1u, 8u\)\) : 1;') `
    "软解视频线程按 CPU 核数限制在 1..8，音频使用单线程"

# 15. 缓存退出与批处理线程必须完成回收，缓存停止通知要与 wait 共用锁。
$cacheHeader = Read-Source "JarkViewer/include/ImageAssetCache.h"
$stopBody = [regex]::Match($cacheHeader, '(?s)void stopPreloadWorker\(\).*?(?=// 禁用拷贝)').Value
Report ($stopBody -match '(?s)lock\(preload_mutex\).*?stop_preload = true.*?notify_all.*?join\(') `
    "缓存停止持有 wait 的同一把锁，通知后 join"
$batchHeader = Read-Source "JarkViewer/include/BatchWindow.h"
Report (($batchHeader -notmatch '\.detach\(') -and ($batchHeader -match 'worker_\.join\(') -and
    ($batchHeader -match 'previewThread_\.join\(') -and
    ((Read-Source "JarkViewer/src/main.cpp") -match 'BatchWindow::instance\(\)\.shutdown\(\)')) `
    "批处理工作线程与预览线程在看图窗口析构前回收"
Report ((Read-Source "JarkViewer/src/BatchProcessor.cpp") -match 'thread_local ImageDatabase database\(false\)') `
    "批处理 TLS 同步解码器不创建子线程（避免 loader lock 下 join）"

# 16. 缓存命中状态在 move 前记录，不能检查已经移空的 loadedAsset。
$mainCpp = Read-Source "JarkViewer/src/main.cpp"
Report (($mainCpp -match 'const bool loaded = loadedAsset != nullptr') -and
    ($mainCpp -match 'animationMode = \(!loaded \|\| !transitionPrepared\)')) `
    "切图动画使用 move 前记录的缓存命中状态"

# 17. 自检必须尊重脚本的重定向，不能把第三方海量 stderr 诊断强制刷回控制台。
$probeCpp = Read-Source "JarkViewer/src/DecodeProbe.cpp"
$probeConsole = [regex]::Match($probeCpp, '(?s)int runDecodeProbe\(.*?installCrashDumpHandler\(\);').Value
Report ($probeConsole -match '(?s)if \(!outputRedirected\).*?freopen_s\([^\r\n]*stdout') `
    "自检仅在 stdout 未重定向时连接控制台"
Report ($probeConsole -notmatch 'freopen_s\([^\r\n]*CONOUT\$[^\r\n]*stderr') `
    "自检不把 stderr 重定向覆盖成 CONOUT$（避免诊断输出污染计时）"

# 18. 新格式必须同步导航、嗅探、Shell 关联，并由两个工程编译同一套实现。
$thumbnailRegistrar = Read-Source "JarkViewer/include/ThumbnailRegistrar.h"
$thumbnailExtensions = [regex]::Match($thumbnailRegistrar, '(?s)kThumbnailEligibleExtensions\s*=.*?\}\);').Value
$additionalExtensions = @('icns', 'svgz', 'kra', 'ora', 'wdp', 'hdp', 'hif', 'xcf', 'aseprite', 'ase', 'ktx', 'vtf', 'wmf', 'emf', 'emz', 'wmz')
$additionalMissing = @($additionalExtensions | Where-Object {
    -not $supportExt.Contains($_) -or $snifferCpp -notmatch ('L"' + $_ + '",\s*FileFormat::') -or
    $thumbnailExtensions -notmatch ('L"' + $_ + '"')
})
Report ($additionalMissing.Count -eq 0) "新增图像格式同步导航、嗅探和缩略图关联"
Report ($thumbnailExtensions -notmatch 'L"(?:ico|icon|cur|ani)"') "Windows 图标和光标扩展名不注册 JarkViewer 缩略图处理器"
$viewerProject = Read-Source "JarkViewer/JarkViewer.vcxproj"
$thumbnailProject = Read-Source "JarkThumbnailProvider/JarkThumbnailProvider.vcxproj"
$dependencyTriplet = Read-Source "tools/dependencies/triplets/x64-jarkviewer.cmake"
$compileBlocks = @(
    [regex]::Matches($viewerProject, '(?s)<ClCompile>.*?</ClCompile>') |
        ForEach-Object { $_.Value }
    [regex]::Matches($thumbnailProject, '(?s)<ClCompile>.*?</ClCompile>') |
        ForEach-Object { $_.Value }
)
$linkBlocks = @(
    [regex]::Matches($viewerProject, '(?s)<Link>.*?</Link>') |
        ForEach-Object { $_.Value }
    [regex]::Matches($thumbnailProject, '(?s)<Link>.*?</Link>') |
        ForEach-Object { $_.Value }
)
$sharedMissing = @(@('AdditionalImageFormats', 'TextureContainers', 'XcfDecoder', 'AsepriteDecoder') | Where-Object {
    $viewerProject -notmatch ('ClCompile Include="src\\' + $_ + '\.cpp"') -or
    $thumbnailProject -notmatch ('ClCompile Include="\.\.\\JarkViewer\\src\\' + $_ + '\.cpp"')
})
Report ($sharedMissing.Count -eq 0) "查看器与缩略图工程共用新增格式解码源码"

# 19. 原生模态窗口按状态变更更新 DWM 标题栏属性、仅在主题首填/缩放时擦除客户区背景，且静止态不持续空刷。
$uiHostCpp = Read-Source "JarkViewer/src/UiHost.cpp"
$updateModalBody = [regex]::Match($uiHostCpp, '(?ms)void UiHost::updateModalWindows\(\).*?^\}').Value
Report ($updateModalBody -match '(?s)if \(!window\.appliedDark\.has_value\(\) \|\| \*window\.appliedDark != dark_\).*?DwmSetWindowAttribute') `
    "原生模态窗口仅在主题变化时调用 DwmSetWindowAttribute"
$eraseBody = [regex]::Match($uiHostCpp, '(?s)if \(msg == WM_ERASEBKGND\).*?if \(msg == WM_PAINT\)').Value
Report ($eraseBody -match 'if \(!found->second\.sizing && !needsThemePrime\)\s*return 1;') `
    "原生模态窗口静止态跳过 WM_ERASEBKGND 的 GDI 擦除"
$videoPlayerCpp = Read-Source "JarkViewer/src/VideoPlayerApp.cpp"
$viewerFrameWait = [regex]::Match($mainCpp, '(?ms)DWORD frameWaitMilliseconds\(\) const override \{.*?^\s{4}\}').Value
$playerFrameWait = [regex]::Match($videoPlayerCpp, '(?ms)DWORD VideoPlayerApp::frameWaitMilliseconds\(\) const \{.*?^\}').Value
Report (($viewerFrameWait -ne '') -and ($playerFrameWait -ne '') -and ($viewerFrameWait -notmatch 'anyWindowVisible\(\)') -and ($playerFrameWait -notmatch 'hasVisibleWindows\(\)')) `
    "静止模态窗口不强制看图/播放器主循环以显示刷新率持续空刷"

# 20. 安全加固基线（H-01 / H-02 / H-07 / H-36 / H-40 / M-39）：栈保护 /GS、CFG/CET/SDL、禁用 /fp:fast、完整应用清单、FFmpeg 禁网、缩略图解包无预读线程、主窗禁 detach。
Report (($viewerProject -notmatch '<BufferSecurityCheck>false</BufferSecurityCheck>') -and
    ($thumbnailProject -notmatch '<BufferSecurityCheck>false</BufferSecurityCheck>')) `
    "两个工程均未关闭缓冲区安全检查 /GS"
Report (($compileBlocks.Count -eq 4) -and
    (@($compileBlocks | Where-Object {
        ($_ -match '<SDLCheck>true</SDLCheck>') -and
        ($_ -match '/guard:cf') -and
        ($_ -notmatch '(?i)Qspectre')
    }).Count -eq 4)) `
    "两个工程均启用 /sdl 安全编译检查"
Report (($linkBlocks.Count -eq 4) -and
    (@($linkBlocks | Where-Object {
        ($_ -match '/guard:cf') -and ($_ -match '/CETCOMPAT') -and ($_ -notmatch '(?i)Qspectre')
    }).Count -eq 4)) `
    "两个工程链接阶段启用 CFG 和 CETCOMPAT"
Report (($dependencyTriplet -match 'VCPKG_C_FLAGS_RELEASE\s+"/guard:cf"') -and
    ($dependencyTriplet -match 'VCPKG_CXX_FLAGS_RELEASE\s+"/guard:cf"') -and
    ($dependencyTriplet -match 'VCPKG_LINKER_FLAGS_RELEASE\s+"/guard:cf"')) `
    "vcpkg Release triplet 为第三方静态库编译和链接启用 CFG"
Report (($viewerProject -notmatch '<FloatingPointModel>Fast</FloatingPointModel>') -and
    ($thumbnailProject -notmatch '<FloatingPointModel>Fast</FloatingPointModel>')) `
    "两个工程均不使用 /fp:fast（保证 std::isfinite 等 IEEE 754 安全门禁语义）"
$manifestPath = Join-Path $Root "JarkViewer/JarkViewer.manifest"
$manifestXml = if (Test-Path -LiteralPath $manifestPath) { Get-Content -Raw -LiteralPath $manifestPath -Encoding UTF8 } else { "" }
Report (($viewerProject -match 'JarkViewer\.manifest') -and
    ($manifestXml -match 'level="asInvoker"') -and
    ($manifestXml -match 'PerMonitorV2') -and
    ($manifestXml -match '<longPathAware[^>]*>true</longPathAware>') -and
    ($manifestXml -match '\{8e0f7a12-bfb3-4fe8-b9a5-48fd50a15a9a\}')) `
    "JarkViewer 应用清单完整配置 asInvoker / PerMonitorV2 / longPathAware / Win10-11 supportedOS"
Report (($decoderCpp -notmatch 'avformat_network_init') -and ($decoderCpp -match 'rawContext->io_open\s*=')) `
    "MediaDecoder 不初始化 FFmpeg 网络层并绑定 io_open 拦截回调"
$thumbServiceCpp = Read-Source "JarkViewer/src/ThumbnailService.cpp"
Report ($thumbServiceCpp -match 'ImageDatabase\s+database\(false\)') `
    "ThumbnailService 后台解码线程构造 ImageDatabase(false) 不启闲置预读线程"
Report ($mainCpp -notmatch '\.detach\(\)') `
    "main.cpp 不创建未受管的 detached 后台线程"

# 21. H-03 / H-27：尺寸与预算在解码前检查，透明缩小不建立整幅浮点副本。
$opencvPatch = Read-Source "tools/opencv-jarkviewer.patch"
$decodeBudgetCpp = Read-Source "JarkViewer/src/ImageDecodeBudget.cpp"
$resamplerCpp = Read-Source "JarkViewer/src/ImageResampler.cpp"
Report (($opencvPatch -match '(?m)^\+\s*CV_Assert\(pixels <= jarkDecodeLimits.maxPixels\);') -and
    ([regex]::Matches($opencvPatch, '(?m)^\+\s*validateJarkDecodeAllocation\(Size\(').Count -eq 7) -and
    ($opencvPatch -match 'static thread_local JarkDecodeLimits') -and
    ([regex]::Matches((Read-Source "JarkViewer/src/ImageDatabase.cpp"), 'ImageDecodeScope decodeScope;').Count -eq 2) -and
    ($decodeBudgetCpp -match 'state->heavy.lock\(\)') -and
    ($thumbnailProject -match 'ClCompile Include="\.\.\\JarkViewer\\src\\ImageDecodeBudget.cpp"')) `
    "OpenCV 全部输出入口保留尺寸/线程预算检查，主程序与 Shell 共用解码预算实现"
Report (($resamplerCpp -match 'level = resizeStraightAlphaArea\(current, size\);') -and
    ($resamplerCpp -match 'scaled = resizeStraightAlphaArea\(crop, scaledSize\);')) `
    "透明图显示层级与 CPU 缩小共用不复制源图的预乘面积采样"
Report (($opencvPatch -match '(?m)^\+static void PNGAPI jarkPngLongjmp\(') -and
    ([regex]::Matches($opencvPatch, '(?m)^\+.*setjmp\(\s*JARK_PNG_JMPBUF').Count -eq 6)) `
    "OpenCV PNG 错误跳转使用 CFG 可调用的函数入口"

Write-Host ""
if ($script:failed) {
    Write-Host "源码不变量检查存在失败项" -ForegroundColor Red
    exit 1
}
Write-Host "源码不变量检查全部通过" -ForegroundColor Green
exit 0
