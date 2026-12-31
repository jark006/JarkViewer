# 构建与依赖

[文档导航](README.md) · [验证指南](testing.md)

开发环境准备与分层验证入口见 [开发流程](development.md)。`python -I tools/validate.py --profile release` 先执行静态检查，再调用本页的 Release 构建入口。

## Release 构建

需要 Windows x64、支持 MSVC v145 的 Visual Studio / Build Tools、Windows SDK 和 PowerShell 7。项目使用 C++23 与静态 CRT（`/MT`），解决方案为 `JarkViewer.slnx`，包含查看器与 `JarkThumbnailProvider` 两个工程。

```powershell
pwsh ./buildRelease.ps1
./x64/Release/JarkViewer.exe
```

`buildRelease.ps1` 优先通过 `vswhere.exe` 查找带 C++ 工具链的 Visual Studio / Build Tools，再尝试 PATH 中的 `MSBuild.exe`；未找到时明确失败。Release 主程序在 `x64/Release/JarkViewer.exe`，查看器中间文件在 `JarkViewer/x64/<Configuration>`。

### 发布安全编译加固

两个工程的 Debug/Release 配置均启用 `/sdl`，自有源码编译阶段和最终链接阶段均启用 `/guard:cf`，链接阶段同时标记 `/CETCOMPAT`。Release 产物应使用 `dumpbin /headers /loadconfig` 核对 Control Flow Guard、CET compatible、Security Cookie 和编译特征中的 `/sdl` 记录。

当前发布策略排除 `/Qspectre`，Spectre 推测执行缓解不计入 H-02 的完成范围。`x64-jarkviewer.cmake` 为 vcpkg 的 Release C/C++ 编译和链接注入 `/guard:cf`。OpenCV、FFmpeg、WP2、PSD SDK 和 Lepton 的重建脚本也显式加入 CFG 选项。最终二进制的 CFG/CET 标记与静态库目标文件的 CFG 段分别核对。

设置桌面/锁屏背景模块使用 Windows SDK 自带的 C++/WinRT 头文件和 `windowsapp.lib`，不增加第三方运行库、应用包身份或 UWP 工程。调用 WinRT 异步接口的工作线程初始化为 MTA，查看器主 UI 继续沿用 STA。

检查更新使用同一套 SDK 的 Windows.Data.Json（`windowsapp.lib`）和 `winhttp.lib`；不增加第三方 JSON/网络依赖。网络与 JSON 解析均在 MTA 工作线程运行。

构建期间不要改源码，也不要运行会原地修改文件的反向验证。等待自己启动的构建进程退出；不要等全部 `MSBuild.exe` 消失，节点复用进程可能长期驻留。

## 第三方静态库

`.lib` 不随 Git 分发。使用与当前头文件和 `tools/dependencies/binaries.json` 匹配的库包，或按下文固定依赖集重建；历史 [static_lib Release](https://github.com/jark006/JarkViewer/releases/tag/static_lib) 中的旧包需要先核对版本。当前库统一放入 `JarkViewer/lib`，头文件放入 `JarkViewer/include`。两个工程默认 `VcpkgEnabled=false`，不会自动为本机恢复依赖。头文件和静态库必须来自相同版本，不能只换头文件。

依赖使用 `tools/dependencies/vcpkg.json` 中固定的功能与提交，以及 `x64-jarkviewer` Release 静态 CRT triplet。恢复与升级入口见“固定的最新依赖集”，不再使用旧的 `ffmpeg[all]` 网络/编码功能集合。不要提交机器专属的绝对库路径。

HEIF 相关库至少保留此前修复版本：libheif ≥ 1.22.0、libde265 ≥ 1.0.17。升级时还需核对上游后续修复；这些最低版本不代表长期安全保证。

## 定制库的重建入口

优先使用仓库脚本；默认版本、工具路径、CMake/configure 参数以脚本为准。OpenCV 默认工作目录在 TEMP，通过 PATH/标准安装目录探测 CMake，并用 vswhere 选择 VS 2022/2026 生成器；5.1.0 与 contrib 提交已固定。使用 -DependencyPrefix 读取同一套最新外部图像库，默认仅构建查看器使用的 core/imgproc/imgcodecs/highgui/photo/world。FFmpeg 的 vcpkg 根目录按 `-VcpkgRoot`、`VCPKG_ROOT`、PATH 中的 `vcpkg.exe` 依次确定。`-Install` 会替换工程使用的库，操作前检查工作区改动。

```powershell
pwsh tools/build-opencv.ps1 -DependencyPrefix <匹配的外部依赖目录>
pwsh tools/build-ffmpeg-noenc.ps1 -NoNetwork -InstalledRoot <安装目录> -Triplet x64-jarkviewer
```

### OpenCV 与压缩库

入口是 [build-opencv.ps1](../tools/build-opencv.ps1) 和 [opencv-jarkviewer.patch](../tools/opencv-jarkviewer.patch)。保留以下项目行为：

- 静态 world + contrib + nonfree、Release、`/MT`；项目使用独立 FFmpeg，OpenCV 自带 FFmpeg/GStreamer 关闭。
- 补丁保留 imgcodecs 的有限宽高/总像素检查，并在七个输出分配前入口应用线程独立的 `JarkDecodeLimits`；Win32 HighGUI 光标由 `IDC_CROSS` 改为 `IDC_ARROW`。旧 WorkDir 含取消硬上限的补丁时使用新的 TEMP 目录，避免覆盖已有源码。
- libpng 的六个错误跳转位置使用正常函数入口包装 MSVC `longjmp`，保持 CFG 下损坏 PNG 的拒绝路径。外部 zlib 显式选择匹配的静态库；关闭未使用的 ADE/G-API，保留 HarfBuzz 文字能力并同步 `libharfbuzz.lib`。
- IPP / IPP-IW / ITT 当前关闭，以减小静态产物；不要依据旧版本印象改变性能配置，应针对当前实际调用做基准。
- 可用 `-Version`、`-WorkDir` 指定版本和构建目录；其它裁剪参数的理由见脚本，不在文档复制整份配置。

[build-zlib-ng.ps1](../tools/build-zlib-ng.ps1) 是历史可选 compat 定制入口。本轮统一链接固定依赖集的 zlib 1.4，旧 `libopencv/zlib.lib` 不在当前库路径中。`zlib.h`、`zconf.h`、`zlib_name_mangling.h` 必须一起匹配，库备份与回退时也要配套恢复。

### FFmpeg

[build-ffmpeg-noenc.ps1](../tools/build-ffmpeg-noenc.ps1) 基于 vcpkg 已打补丁的源码构建，支持 `-VcpkgRoot`、`-Msys2Root`、`-WorkDir`。先在对应 vcpkg 环境安装 FFmpeg，让 `buildtrees/ffmpeg/src` 留下补丁源码；脚本使用 MSVC、MSYS2 bash/make、nasm、pkg-config 与 `ar-lib`。

当前构建以解码为主，关闭编码器但保留 `opus` / `adpcm_g722`：它们的解码路径共用挂在编码开关下的 x86 asm 对象，全部禁用会链接失败。保留解复用器、解码器和 D3D11VA 支持；用 `--probe --hw-test` 验证实际硬解，不能仅凭头文件存在断言可用。

修改脚本时注意：MSVC 的 bin 必须优先于 MSYS2 的同名 `link.exe`；不要禁用 MSYS2 路径转换；configure 路径用 `D:/...`；更改配置后清理旧对象再构建。这些处理已由脚本集中维护，无需手动复刻一套环境。

### 升级后的链接核对

两个工程通过 `JarkViewer/dependencies.props` 引入同一份第三方库清单，库目录使用解决方案内的 `JarkViewer/lib`。Windows SDK 库仍保留在各自源码/工程中。曾发生过的版本变化可作为排错线索：

| 依赖变化 | 链接影响 |
| --- | --- |
| FFmpeg QSV 使用 oneVPL | `vpl.lib`，不要同时链带重复对象的旧 `libmfx.lib` |
| libssh 使用 Windows CNG | `ncrypt.lib` |
| FFmpeg 引入 SVT-AV1 / TwoLAME | `SvtAv1Enc.lib`、`twolame.lib`，前者还依赖 fastfeat |
| libheif 使用 Brotli | 缩略图工程也需要 `brotlienc.lib` |
| minizip 静态库改名 | 两个工程统一使用对应版本的 `minizips.lib` |
| Abseil 合并目标 | 删除已不存在的旧库名，按实际符号依赖更新 |

这些是排错记录，不是所有未来版本都必须照搬的库清单。

## 工程文件与编译并行

新增、移动或删除查看器源码后运行：

```powershell
python -I tools/gen_vs_project_files.py
python -I tools/gen_vs_project_files.py --check
pwsh tools/check_source_invariants.ps1
```

生成器维护两个工程的 `.vcxproj` 与 `.filters` 文件列表，保留缩略图工程显式引用的共享源码和工程条目元数据；XML 解析后同目录临时写入并原子替换。新增查看器模块可能需要更新生成器的分类。源码不变量检查双向核对两个工程的条目。第三方库通常只列头文件，vendored ImGui 源码参与编译，平台无关性差的外部头由生成器排除。

`/m` 只控制工程之间的并行；同一工程内部依赖每个 Debug/Release 配置的 `MultiProcessorCompilation=true`（`/MP`）。不要删除该配置。MSBuild 的 `/p:MultiProcessorCompilation=false` 不能可靠覆盖工程中的条目元数据，做对照实验须确认实际编译命令。

`.ps1` 必须保留 PowerShell 7 守卫和 UTF-8 BOM；无 BOM 时 Windows PowerShell 5.1 可能在执行守卫前就因中文解码失败。不要提交 `.vcxproj.user`、`.vs/`、构建产物或本机配置。

## 固定的最新依赖集

`tools/dependencies/vcpkg.json` 固定 vcpkg 提交与使用的功能，`sources.json` 固定 OpenCV/contrib、FFmpeg、ImGui docking、tinyxml2、stb、qoi、WP2、PSD SDK 和 Lepton 的上游提交。LittleCMS 2.20 使用本地 overlay port 与官方源码 SHA-512，避免落后于仓库默认的 2.19.1。`x64-jarkviewer` triplet 只构建 Release 静态 CRT/静态库。

在独立安装目录构建，以免更新其它项目共用的 vcpkg 安装树；Windows 下安装前缀应足够短，GNU libtool 的 DESTDIR 与 prefix 会拼接，超长路径会被 MSVC 当作命令选项。构建日志与验证报告仍保留在 TEMP。

```powershell
# 使用固定提交的 vcpkg 源码；安装目录请自行选择新的短路径。
& "$env:VCPKG_ROOT/vcpkg.exe" install --triplet x64-jarkviewer --x-manifest-root=tools/dependencies --x-install-root=<独立短安装目录>
pwsh tools/build-opencv.ps1 -DependencyPrefix <安装目录/x64-jarkviewer> -WorkDir <TEMP构建目录>
pwsh tools/build-ffmpeg-noenc.ps1 -NoNetwork -VcpkgRoot <vcpkg源码目录> -InstalledRoot <安装目录> -Triplet x64-jarkviewer -SourceDir <已应用 vcpkg 补丁的 FFmpeg 源码目录> -WorkDir <TEMP构建目录>
pwsh tools/build-webp2.ps1 -SourceDir <WP2源码目录> -WorkDir <TEMP构建目录>
pwsh tools/build-psd-sdk.ps1 -SourceDir <PSD SDK源码目录> -WorkDir <TEMP构建目录>
pwsh tools/build-lepton.ps1 -SourceDir <Lepton源码目录>
python -I tools/install_dependency_bundle.py --prefix <安装目录/x64-jarkviewer> --opencv <OpenCV安装目录> --ffmpeg <FFmpeg构建目录> --webp2 <webp2.lib> --psd <Psd.lib> --lepton <liblepton.lib>
```

FFmpeg 的 NoNetwork 构建关闭网络层、全部协议、avdevice/avfilter、SDL2 及无用编码依赖，仅输出 avcodec/avformat/avutil/swresample/swscale；解码仍通过已有内存 AVIO，保留 D3D11VA 和音视频解码能力。WP2 关闭 TRACE/BITTRACE；两者均保留静态 CRT。PSD SDK 和 Rust Lepton 的头文件与库同步，Rust 构建使用 crt-static。

构建完成后使用 `python -I tools/install_dependency_bundle.py --prefix <安装目录/x64-jarkviewer> --opencv <OpenCV安装目录> --ffmpeg <FFmpeg构建目录> --webp2 <webp2.lib> --psd <Psd.lib> --lepton <liblepton.lib>` 暂存并校验整套库，再更新头文件、`dependencies.props` 和 `binaries.json`，旧库及 OpenCV/FFmpeg 头文件备份到 TEMP。各构建脚本的 `-Install` 只适用于已有匹配依赖和头文件的单组件重建；升级版本应使用整套入口，并重新生成工程文件列表。

Lepton 在独立的 `liblepton` 仓库构建，Cargo.toml 使用 lepton_jpeg 0.5.9。主仓库的 `tools/dependencies/lepton-Cargo.lock` 保存本轮锁文件，恢复固定依赖集时将其复制为该仓库的 Cargo.lock；构建脚本使用 `--locked` 与静态 CRT，避免编译时隐式升级依赖。

ImGui 使用 1.93.1 docking，与 `tools/imgui-jarkviewer.patch` 配套，保留关闭按钮悬停样式、视口和 DX11 资源生命周期改动。tinyxml2 11.0.0 通过命名空间别名保留调用方接口，解析预算仍为 128 层，并隔离 OpenCV 内置解析器的 ABI。第三方升级需继续保留 OpenCV 有限尺寸检查及 `JarkDecodeLimits` 的七个分配前入口，源码、`imgcodecs.hpp` 与静态库必须匹配。CPU 透明图显示层级沿用直通 alpha 的有界面积降采样。
