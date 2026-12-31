<#
.SYNOPSIS
    用源码构建 JarkViewer 需要的 OpenCV 静态库（vcpkg 里没有它）。

.DESCRIPTION
    docs/build.md 说明了依赖来源；OpenCV 定制尺寸/预算检查及 Win32 光标行为。
    这个脚本把整件事串起来：
    拉源码 → 打补丁（tools/opencv-jarkviewer.patch）→ CMake 配置 → 编译 → 安装。

    关键配置（4.13.0 那版是怎么配的，这里就怎么配，逐项对齐）：
      * 静态库、/MT（BUILD_WITH_STATIC_CRT=ON）、只出 Release；
      * world + opencv_contrib + nonfree；
      * 自带 3rdparty：jpeg/png/tiff/webp/openjpeg/openexr/zlib；
      * IPP / IPP IW / ITT 一律关闭（见下）；
      * Windows 后端：DirectX(D3D9/10/11)、DirectShow、MSMF；OpenCL 打开；
      * 关掉：dnn/objdetect/datasets（连带 aruco、face、text、wechat_qrcode 等不参与编译）、
        CUDA、OpenGL、Vulkan、GDAL、GDCM、Jasper、AVIF、JPEG XL、FFmpeg、GStreamer；
      * CPU_BASELINE=SSE3、CPU_DISPATCH=SSE4_1;SSE4_2;AVX;FP16;AVX2;AVX512_SKX
        （不抬高基线，其余按运行时派发）。

    为什么关掉 IPP（Intel Integrated Performance Primitives）：
      * 体积：IPP 的静态 blob 一项就占 exe 约 25 MiB（ippicvmt.lib 单独 67 MB）。
      * 覆盖：4.14 里 IPP 早就不管看图软件的主路径了——resize / warpAffine / cvtColor /
        imdecode / imencode 的源码里一个 ippi* 调用都没有（ippiResize、ippiWarpAffine、
        ippiColorToGray 全为 0 处），imgcodecs 整个模块也是 0 处。Mat::convertTo 的 IPP
        调用被上游注释掉了（/* [TODO] Recover IPP calls */）。
      * 实测：用同一份 opencv_world 编基准、以 OPENCV_IPP=disabled 对拍 21 项操作
        （4000x3000、12 线程），显示主路径全部无差异；关掉 IPP 反而更快的有多项
        （copyTo 2.4 倍、moments 1.9 倍、morphologyEx 1.8 倍）；只有 bilateralFilter
        与 Sobel 是 IPP 真的更快，而本工程一次都没调用。
      * 另外：ippicv 是 Intel 的闭源预编译二进制（构建时从 opencv_3rdparty 下载），
        关掉之后整套 OpenCV 只依赖一个官方源码 tarball，构建可复现。
      改回开启只需把下面三行改回 ON 并重新构建，但先看一遍上面这段实测数据。

    用 -Install 时把产物复制进工程：静态库进 JarkViewer/lib/，
    头文件整目录替换 JarkViewer/include/opencv2/。

    PowerShell 7（pwsh）专用：下面的守卫会拒绝 Windows PowerShell 5.1 并提示怎么装 pwsh。
    本文件必须保留 UTF-8 BOM——5.1 把无 BOM 的脚本按 ANSI 解码，跑到守卫之前就已经报错。

.EXAMPLE
    pwsh tools/build-opencv.ps1                       # 只构建，产物留在构建目录
    pwsh tools/build-opencv.ps1 -Install              # 构建并替换工程里的库与头文件
    pwsh tools/build-opencv.ps1 -DependencyPrefix <匹配的外部依赖目录> -Install
#>
param(
    [string]$Version = "5.1.0",
    [string]$DependencyPrefix = "",
    [string]$BuildList = "core,imgproc,imgcodecs,highgui,photo,world",
    [string]$WorkDir = (Join-Path $env:TEMP "jarkviewer-opencv"),
    [string]$ExpectedOpenCvCommit = "",
    [string]$ExpectedContribCommit = "",
    [switch]$AllowUnpinnedVersion,
    [switch]$Install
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

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
$appRoot = Join-Path $repoRoot "JarkViewer"
$patch = Join-Path $PSScriptRoot "opencv-jarkviewer.patch"

$srcDir = Join-Path $WorkDir "opencv-$Version"
$contribDir = Join-Path $WorkDir "opencv_contrib-$Version"
$buildDir = Join-Path $WorkDir ("opencv-" + $Version + "_build")
$installDir = Join-Path $buildDir "install"

$cmake = (Get-Command cmake.exe -ErrorAction SilentlyContinue).Source
if (-not $cmake) { $cmake = Join-Path $env:ProgramFiles "CMake/bin/cmake.exe" }
if (-not (Test-Path -LiteralPath $cmake)) {
    $cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
    if (-not $cmake) { throw "找不到 cmake.exe，请安装 CMake（或改脚本里的路径）" }
}

$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
if (-not (Test-Path -LiteralPath $vswhere)) { throw '找不到 vswhere.exe，请安装 Visual Studio / Build Tools。' }
$vsMajor = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationVersion
if ($LASTEXITCODE -ne 0 -or -not $vsMajor) { throw '找不到 Visual Studio C++ 工具链。' }
$generator = switch (($vsMajor -split '\.')[0]) {
    '18' { 'Visual Studio 18 2026' }
    '17' { 'Visual Studio 17 2022' }
    default { throw "未支持的 Visual Studio 版本：$vsMajor，请使用 2022 或 2026。" }
}

if (-not (Test-Path -LiteralPath $patch)) { throw "找不到补丁 $patch" }

# 已知版本的官方提交哈希锁定，防止可变 Git 标签篡改。
$pinnedCommits = @{
    "5.1.0" = @{
        OpenCv = "e4f78fbcf1a773fbed69e14500e8b734963eb585"
        Contrib = "b67a855188a3d683813731010f6d39ac614733a4"
    }
    "4.14.0" = @{
        OpenCv  = "0654a42e19215ef25b1d367d822f3c630447e7c7"
        Contrib = "a8e9acd62cabd30419dba83007f2ac0d07de5e2c"
    }
}
if (-not $ExpectedOpenCvCommit -and $pinnedCommits.ContainsKey($Version)) {
    $ExpectedOpenCvCommit = $pinnedCommits[$Version].OpenCv
}
if (-not $ExpectedContribCommit -and $pinnedCommits.ContainsKey($Version)) {
    $ExpectedContribCommit = $pinnedCommits[$Version].Contrib
}
if (-not $AllowUnpinnedVersion -and ((-not $ExpectedOpenCvCommit) -or (-not $ExpectedContribCommit))) {
    throw "OpenCV $Version 缺少固定 commit hash 校验；请传入 -ExpectedOpenCvCommit / -ExpectedContribCommit，或显式指定 -AllowUnpinnedVersion"
}

# 1. 源码
# 判存在用的标记不同：opencv 根目录有 CMakeLists.txt，opencv_contrib 只有 modules/
foreach ($item in @(@{ Dir = $srcDir; Repo = "https://github.com/opencv/opencv.git"; Marker = "CMakeLists.txt"; Expected = $ExpectedOpenCvCommit },
                    @{ Dir = $contribDir; Repo = "https://github.com/opencv/opencv_contrib.git"; Marker = "modules"; Expected = $ExpectedContribCommit })) {
    $freshClone = $false
    if (-not (Test-Path -LiteralPath (Join-Path $item.Dir $item.Marker))) {
        Write-Host "克隆 $($item.Repo) (tag $Version) ..." -ForegroundColor Cyan
        & git clone --depth 1 --branch $Version $item.Repo $item.Dir
        if ($LASTEXITCODE -ne 0) { throw "克隆失败：$($item.Repo)" }
        $freshClone = $true
    }
    if ($item.Expected) {
        $actualCommit = (& git -C $item.Dir rev-parse HEAD).Trim()
        if ($LASTEXITCODE -ne 0 -or $actualCommit -ine $item.Expected) {
            if ($freshClone -and (Test-Path -LiteralPath $item.Dir)) {
                Remove-Item -Recurse -Force -LiteralPath $item.Dir
            }
            throw "$($item.Repo) commit 校验失败：期望 $($item.Expected)，实际 $actualCommit"
        }
    }
}

# 2. 补丁（幂等：已经打过就跳过）
$loadsave = Join-Path $srcDir "modules\imgcodecs\src\loadsave.cpp"
$loadsaveText = Get-Content -LiteralPath $loadsave -Raw
if ($loadsaveText -match 'validateJarkDecodeAllocation') {
    & git -C $srcDir apply --reverse --check $patch 2>$null
    if ($LASTEXITCODE -ne 0) { throw '该 WorkDir 的 OpenCV 补丁与当前版本不一致；请使用新的 TEMP WorkDir。' }
    Write-Host "补丁已应用，跳过"
}
else {
    if ($loadsaveText -match 'CV_IO_MAX_IMAGE_PIXELS = LLONG_MAX') {
        throw '该 WorkDir 含旧版取消尺寸限制的补丁；请使用新的 TEMP WorkDir，避免覆盖已有源码。'
    }
    Write-Host "应用 $patch ..." -ForegroundColor Cyan
    Push-Location $srcDir
    try {
        & git apply -p1 --verbose $patch
        if ($LASTEXITCODE -ne 0) { throw "补丁没有干净应用（源码版本对不上？）" }
    }
    finally { Pop-Location }
}

# 3. 配置
#    下载缓存放在源码目录的 .cache 下（ade、xfeatures2d 的测试数据），
#    换版本时若缓存里的版本对不上，CMake 会自己重新下载。
$options = @(
    "-DCMAKE_INSTALL_PREFIX=$installDir",
    "-DCMAKE_CONFIGURATION_TYPES=Release",
    '-DCMAKE_C_FLAGS_RELEASE=/O2 /DNDEBUG /guard:cf',
    '-DCMAKE_CXX_FLAGS_RELEASE=/O2 /DNDEBUG /guard:cf',
    '-DCMAKE_EXE_LINKER_FLAGS_RELEASE=/guard:cf',
    '-DCMAKE_SHARED_LINKER_FLAGS_RELEASE=/guard:cf',
    "-DBUILD_SHARED_LIBS=OFF", "-DBUILD_WITH_STATIC_CRT=ON",
    "-DBUILD_opencv_world=ON",
    "-DOPENCV_EXTRA_MODULES_PATH=$contribDir/modules",
    "-DOPENCV_ENABLE_NONFREE=ON",
    "-DOPENCV_ENABLE_ALLOCATOR_STATS=ON", "-DOPENCV_ENABLE_ATOMIC_LONG_LONG=ON",
    "-DOPENCV_ENABLE_MEMALIGN=ON",
    "-DOPENCV_GENERATE_SETUPVARS=ON", "-DOPENCV_MSVC_PARALLEL=ON",
    "-DOPENCV_DOWNLOAD_PATH=$srcDir/.cache",

    "-DWITH_IPP=OFF", "-DBUILD_IPP_IW=OFF",
    "-DWITH_ADE=OFF", "-DBUILD_opencv_gapi=OFF",
    "-DWITH_HARFBUZZ=ON", "-DBUILD_HARFBUZZ=ON",
    "-DWITH_ITT=OFF", "-DBUILD_ITT=OFF",
    "-DWITH_DIRECTX=ON", "-DWITH_DIRECTML=OFF",
    "-DWITH_MSMF=ON", "-DWITH_DSHOW=ON", "-DWITH_OBSENSOR=OFF",
    "-DWITH_OPENCL=ON",

    "-DWITH_OPENEXR=ON", "-DBUILD_OPENEXR=ON",
    "-DWITH_OPENJPEG=ON", "-DBUILD_OPENJPEG=ON",
    "-DWITH_JPEG=ON", "-DBUILD_JPEG=ON",
    "-DWITH_PNG=ON", "-DBUILD_PNG=ON",
    "-DWITH_TIFF=ON", "-DBUILD_TIFF=ON",
    "-DWITH_WEBP=ON", "-DBUILD_WEBP=ON",
    "-DWITH_ZLIB=ON", "-DBUILD_ZLIB=ON",
    "-DWITH_JASPER=OFF", "-DBUILD_JASPER=OFF",

    "-DWITH_FFMPEG=OFF", "-DWITH_GSTREAMER=OFF",
    "-DWITH_OPENGL=OFF", "-DWITH_VULKAN=OFF", "-DWITH_GDAL=OFF", "-DWITH_GDCM=OFF",
    "-DWITH_EIGEN=OFF", "-DWITH_LAPACK=OFF", "-DWITH_TBB=OFF", "-DWITH_OPENMP=OFF",
    "-DWITH_JPEGXL=OFF", "-DWITH_AVIF=OFF", "-DWITH_OPENVX=OFF",

    "-DBUILD_opencv_dnn=OFF", "-DBUILD_opencv_objdetect=OFF", "-DBUILD_opencv_datasets=OFF",
    "-DBUILD_opencv_dnn_objdetect=OFF", "-DBUILD_opencv_dnn_superres=OFF", "-DBUILD_opencv_ts=OFF",
    "-DBUILD_opencv_apps=OFF", "-DBUILD_opencv_python3=OFF", "-DBUILD_JAVA=OFF",
    "-DBUILD_TESTS=OFF", "-DBUILD_PERF_TESTS=OFF", "-DBUILD_EXAMPLES=OFF", "-DBUILD_DOCS=OFF",

    "-DCPU_BASELINE=SSE3",
    "-DCPU_DISPATCH=SSE4_1;SSE4_2;AVX;FP16;AVX2;AVX512_SKX",
    "-DENABLE_PIC=ON",

    "-S", $srcDir, "-B", $buildDir
)

if ($BuildList) { $options += "-DBUILD_LIST=$BuildList" }
if ($DependencyPrefix) {
    $options += "-DCMAKE_PREFIX_PATH=$DependencyPrefix"
    $zlibLibrary = @('libzs.lib', 'zlib.lib', 'zlibstatic.lib') |
        ForEach-Object { Join-Path $DependencyPrefix "lib/$_" } |
        Where-Object { Test-Path -LiteralPath $_ } | Select-Object -First 1
    if (-not $zlibLibrary) { throw 'DependencyPrefix 缺少匹配的静态 zlib 库。' }
    $zlibLibrary = $zlibLibrary.Replace('\', '/')
    $options += "-DZLIB_LIBRARY=$zlibLibrary", "-DZLIB_LIBRARY_RELEASE=$zlibLibrary", "-DZLIB_LIBRARY_DEBUG=$zlibLibrary",
        "-DZLIB_INCLUDE_DIR=$DependencyPrefix/include"
    foreach ($codec in @('OPENEXR', 'OPENJPEG', 'JPEG', 'PNG', 'TIFF', 'WEBP', 'ZLIB')) {
        $options = @($options | ForEach-Object { if ($_ -eq "-DBUILD_$codec=ON") { "-DBUILD_$codec=OFF" } else { $_ } })
    }
}

Write-Host "=== 配置 OpenCV $Version ===" -ForegroundColor Cyan
& $cmake "-G" $generator "-A" "x64" @options
if ($LASTEXITCODE -ne 0) { throw "配置失败" }

Write-Host "=== 编译 ===" -ForegroundColor Cyan
& $cmake --build $buildDir --config Release --parallel
if ($LASTEXITCODE -ne 0) { throw "编译失败" }

Write-Host "=== 安装 ===" -ForegroundColor Cyan
& $cmake --build $buildDir --config Release --target INSTALL
if ($LASTEXITCODE -ne 0) { throw "安装失败" }

$staticLib = Join-Path $installDir "x64\vc18\staticlib"
$worldLib = Get-ChildItem -LiteralPath $staticLib -Filter "opencv_world*.lib" | Select-Object -First 1
if (-not $worldLib) { throw "没有生成 opencv_world*.lib" }
Write-Host ""
Write-Host ("产物 {0}  {1:N0} MB" -f $worldLib.Name, ($worldLib.Length / 1MB))

if (-not $Install) {
    Write-Host "未安装到工程。加 -Install 可替换 JarkViewer/lib 与 include/opencv2 中的 OpenCV 产物。" -ForegroundColor Yellow
    return
}

# 4. 先完整暂存校验，再替换工程文件，避免中途失败留下半套缺失的库或头文件。
#    只搬工程真正链接的那些（与 ImageDatabase.h 的 #pragma 清单对应）：
#    world 本体 + 它自带的 3rdparty。ade / libprotobuf / opencv_img_hash 用不到，不搬；
#    ipphal / ippicvmt / ippiw / ittnotify 随 WITH_IPP / WITH_ITT 关闭而不再产生。
$libNames = if ($DependencyPrefix) { @($worldLib.BaseName, "libharfbuzz") } else {
    @("IlmImf", "libjpeg-turbo", "libopenjp2", "libpng", "libtiff", "libwebp", "zlib", "libharfbuzz", $worldLib.BaseName)
}
$stageDir = Join-Path $buildDir "stage-install"
$stageLibDir = Join-Path $stageDir "lib"
$stageIncludeDir = Join-Path $stageDir "opencv2"
if (Test-Path -LiteralPath $stageDir) { Remove-Item -Recurse -Force -LiteralPath $stageDir }
New-Item -ItemType Directory -Force -Path $stageLibDir | Out-Null

foreach ($name in $libNames) {
    $from = Join-Path $staticLib "$name.lib"
    if (-not (Test-Path -LiteralPath $from)) { throw "缺库文件 $name.lib" }
    Copy-Item -LiteralPath $from -Destination (Join-Path $stageLibDir "$name.lib") -Force
}
$installedInclude = Join-Path $installDir "include\opencv2"
if (-not (Test-Path -LiteralPath (Join-Path $installedInclude "opencv.hpp"))) {
    throw "安装产物缺少 include\opencv2\opencv.hpp"
}
Copy-Item -Recurse -LiteralPath $installedInclude -Destination $stageIncludeDir

$targetLibDir = Join-Path $appRoot "lib"
New-Item -ItemType Directory -Force -Path $targetLibDir | Out-Null
foreach ($name in $libNames) {
    Copy-Item -LiteralPath (Join-Path $stageLibDir "$name.lib") -Destination (Join-Path $targetLibDir "$name.lib") -Force
    Write-Host "  库 $name.lib"
}
# 清掉上一版的 opencv_world<旧版本号>.lib，留着只会让链接器找到两套符号
Get-ChildItem -LiteralPath $targetLibDir -Filter "opencv_world*.lib" |
    Where-Object { $_.Name -ne "$($worldLib.BaseName).lib" } |
    ForEach-Object {
        Write-Host "  删除旧库 $($_.Name)" -ForegroundColor Yellow
        Remove-Item -LiteralPath $_.FullName
    }

$targetInclude = Join-Path $appRoot "include\opencv2"
$backupInclude = Join-Path $appRoot ("include\opencv2.bak." + $PID)
if (Test-Path -LiteralPath $backupInclude) { Remove-Item -Recurse -Force -LiteralPath $backupInclude }
$movedOldInclude = $false
try {
    if (Test-Path -LiteralPath $targetInclude) {
        Move-Item -LiteralPath $targetInclude -Destination $backupInclude
        $movedOldInclude = $true
    }
    Copy-Item -Recurse -LiteralPath $stageIncludeDir -Destination $targetInclude
    if ($movedOldInclude -and (Test-Path -LiteralPath $backupInclude)) {
        Remove-Item -Recurse -Force -LiteralPath $backupInclude
    }
}
catch {
    if ($movedOldInclude -and (Test-Path -LiteralPath $backupInclude) -and -not (Test-Path -LiteralPath $targetInclude)) {
        Move-Item -LiteralPath $backupInclude -Destination $targetInclude
    }
    throw
}
finally {
    if (Test-Path -LiteralPath $stageDir) { Remove-Item -Recurse -Force -LiteralPath $stageDir }
}
Write-Host "  头文件 include\opencv2\"

Write-Host ""
Write-Host "装好了。接着做：" -ForegroundColor Green
Write-Host "  1. 确认 dependencies.props 里的 opencv_world<版本号>.lib 与 $($worldLib.BaseName).lib 一致"
Write-Host "  2. 外部依赖保持与 DependencyPrefix 相同版本；升级整套库使用 install_dependency_bundle.py"
Write-Host "  3. pwsh ./buildRelease.ps1"
