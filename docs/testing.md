# 验证指南

[文档导航](README.md) · [构建与依赖](build.md) · [调试与排障](debugging.md)

日常验证统一使用 `python -I tools/validate.py`，编译加 `--profile release`，隔离的常用无界面自检加 `--profile smoke`。层级覆盖、Python 环境、报告及 CI 边界见 [开发流程](development.md)，工具分类见 [工具导航](../tools/README.md)。本页维护按改动范围选择的专项回归。

## 按改动范围选择

代码、资源、工程和构建变更的底线是 Release 构建与源码不变量检查通过，再运行下表对应项。纯文档/注释变更检查链接、命令与差异，并跑源码不变量检查即可。不要把旧报告中的断言总数当成本轮结果。

| 改动 | 对应验证 |
| --- | --- |
| 解码路由、格式、EXIF、方向 | 生成语料的 `--probe --full`；EXIF 编码另跑 `--exif-test`；实开相关格式确认原图接管 |
| 查看器旋转应用到文件 | `--probe --rotation-save-test --out <TEMP报告>`；`test_rotation_save.py` 覆盖 YES/NO/CANCEL、关闭和 JPEG/PNG/WebP/HEIC/HEIF EXIF 与像素保持 |
| 几何、旋转、缩放 | `--navigation-test`、`--resample-test`；平滑阈值用 `test_gpu_rendering.py --sampling-only`（GPU 与 CPU/WARP 实际窗口像素，100%、150%、接近 200% 及 200%/250%） |
| 多图对比布局、适配与同步视图 | `JarkViewer.exe --probe --compare-test --out <TEMP报告.txt>`；GUI 实机仍需检查多选、替换/移除、鼠标同步、HDR、CPU/WARP 和返回普通视图 |
| WASD 平移、反向设置、方向键缩放锚点 | `test_wasd_pan.py` |
| 看图快捷键、功能键映射 | `test_viewer_shortcuts.py`（硬件/WARP；加减键中心缩放、方括号翻页、F1 帮助、F2 重命名、F3/F4 无动作），帮助页另跑 `test_help_page.py` |
| 设置桌面壁纸 / 锁屏背景 | `test_background.py`；`--background-test --out-dir <TEMP新目录>` 自检，均不改系统背景。实际个性化策略、多屏桌面和锁屏外观需人工验收 |
| 关于页检查更新、网络回退 | `--update-test`；`test_updates.py --gui --out <TEMP新目录>`；实际三来源用 `--update-check` 与 `--update-source 0/1/2` 分别验证 |
| 图像缓存、预读、内存 | `--cache-test`、`test_cache_budget.ps1` |
| 重命名与浏览顺序 | `--cache-test`、`test_rename_order.py`；改动导航时再跑 `--navigation-test`、`test_navigation.ps1` |
| 超大不透明位图、JXL 显示层级及压缩缓存 | `--resample-test`、`--packed-image-test`、`--cache-test`、`--thumbnail-test`、`test_large_image.py`、`test_jxl_decode.py`；对照原图接管、缩放耗时、平移像素、窗口像素和工作集，核验 RGB/灰度/alpha |
| ICC、HDR、SVG、文件排序 | 分别跑 `--color-test`、`--hdr-test`（可附真实增益图 JPEG、PQ、线性 HDR 样本）、`--svg-test`、`--sort-test` |
| HDR 浮层对比度 | `python -I tools/test_hdr_ui_overlay.py --exe x64/Release/JarkViewer.exe`，覆盖边缘按钮、EXIF、鸟瞰图和预览带 |
| 缩略图服务、Shell 链路 | `--thumbnail-test`、`--shell-thumbnail`、导航 GUI 回归 |
| MediaPlayer / MediaDecoder / VideoPlayback / AudioOutput | `--video-test`（含纯音频）、`--playback-test`、`--audio-test`、`--hw-test` |
| SRT / ASS / SSA 字幕文本解析 | `python -I tools/check_subtitle_text.py --exe x64/Release/JarkViewer.exe --folder <媒体目录> --out <TEMP报告.txt>`；输出实际解析后的每条显示文字，并检查空字幕、时间轴、ASS 字段泄漏和同名配对 |
| 非零时间轴、共同前导空段 | `--timeline-test`、`test_player_timeline.py`（零/正起点、单流、音画先后、跳转和 EOF，Matroska/WebM 用包时间戳核对终点，并在硬件/WARP 下实测 MKV 连播。`--real-media` 只读验证真实文件） |
| 音频频谱 | `--spectrum-test`，实开音频确认按播放位置显示 |
| 播放器列表、右键菜单、切片、播放模式 | `test_player_playlist.py`（硬件/WARP、播放器右键播放/暂停、可拖动滚动条、顺序/逆序边界、循环回绕、随机续播、坏文件、刷新、焦点与布局） |
| 播放器绘制、条带 | `test_player_resize.ps1`、`test_player_scaling.ps1`，硬解相关变更也用硬解语料验证 |
| GPU 画布、采样、硬解帧传递、刷新节拍 | `test_gpu_rendering.py`：实际窗口像素、透明棋盘、超宽图、4K60 播放/暂停 CPU；核对 GPU 帧命中及 `hw_readbacks=0` |
| 窗口几何、全屏、交接 | `test_placement_memory.ps1` |
| 导航浮层 | `--navigation-test`、`test_navigation.ps1` |
| 设置持久化与迁移 | `test_settings_storage.py`、`test_language_override.ps1`、`test_placement_memory.ps1`、`test_navigation.ps1 -CheckSettings`；涉及开关再跑相应的 GPU、WASD、帮助页和主题回归 |
| 边缘按钮、暂停动图控制条、悬停显隐 | `test_edge_hover.py`：GPU/WARP、大/小窗口、图标像素变化、移开隐藏、翻页点击及预览带 |
| EXIF显隐、面板滚轮、静止图操作刷新 | `test_exif_refresh.py`：GPU/WARP、60/320Hz模拟、TAB/I/中键独立刷新及滚轮隔离 |
| 显示刷新节拍、跨屏时序、高频输入 | `test_frame_pacer.py` 时序自检；`test_display_pacing.py` + PresentMon 实际拖动捕获 |
| 编辑与标注 | `--annotate`、`test_editor_text.ps1`；JPEG 保存质量另跑 `test_jpeg_quality.py` |
| 批处理、文件写入、任务生命周期 | `--batch-test`、`test_batch_lifecycle.py`；质量控件跑 `test_jpeg_quality.py`；实况视频导出跑 `test_batch_video_export.py --gui`；涉及颜色/深度另跑 `--color-test` |
| 打印、抖动、预览滑块 | `--print-test`、`test_print_preview.py` |
| 主题、帮助页 | 分别跑 `test_theme_controls.py`、`test_help_page.py` |
| 应用内弹窗、右键菜单、文件/目录选择 | `test_rotation_save.py --ui-mode 1` / `--ui-mode 2` 覆盖两套主题下的确认与错误弹窗；配合 `test_theme_controls.py`、`test_native_modal_windows.py`，并人工检查 ImGui Popup 的焦点/ESC 与 `IFileDialog` 的长路径、覆盖确认和目录选择 |
| 子窗口、原生标题栏与模态输入 | `test_native_modal_windows.py`，再跑受影响窗口的专项回归 |
| 子窗口缩放黑帧与拉伸 | `test_native_modal_windows.py --geometry-only`，在硬件与 WARP 下连续采样实际桌面像素。用测试节拍拉长重绘间隔，检查设置页固定控件像素和松手前的布局 |
| 子窗口缩小时的内边缘色块 | `test_native_modal_windows.py --resize-edges`，在硬件与 WARP 下分别用深浅主题拖动设置窗口的左、右、下边框，采样右侧与底部内边缘 |
| 文件名泰文字体回退 | `test_player_filename_fonts.py`（硬件/WARP、列表/音频画布字形和完整名称提示；可用 `--media` 只读验证真实文件） |
| 命令行语言覆盖、多语言 | `test_language_override.ps1`（验证最高新编号印地语临时覆盖不落盘）、`--lang-test`（含占位符、EXIF 和天城文字体回退），文案改动检查对应界面 |
| Low 审计的 PFM/PCX/SVG/DDS、音频尾部与 PE 资源 | `python -I tools/test_low_audit.py`；使用 TEMP 副本，逐像素核对两端解码、精确比较 44.1→48 kHz 尾部样本数、检查十一语言版本资源和 PE 中的 PDB 文件名 |
| 字符串表、格式清单、工程列表、不变量检查 | `check_source_invariants.ps1`；修改检查逻辑时再跑 `verify_source_invariant_checks.ps1` |
| 探针控制台/重定向、WP2 计时 | `test_probe_redirection.py` |

## 隔离与结果判定

检查更新专项：`python -I tools/test_updates.py --exe x64/Release/JarkViewer.exe --gui --out <TEMP新目录>`。脚本复制 exe，启动仅监听 127.0.0.1 的本地 HTTP 服务，验证真实 WinHTTP 的三来源次序、网络断开、非 200/限流、损坏/超大响应、拒绝重定向、同版/本地领先与超时回退。GUI 串行覆盖十一种语言、深浅主题、硬件/WARP、最小窗口、实际按钮、重复点击、官方具体发布页地址、取消、关闭重开结果及检查中退出；报告 `report.json`，截图和状态保留在各副本目录。浏览器跳转记录到文件，不打开浏览器或下载 exe。

纯逻辑：`JarkViewer.exe --probe --update-test --out <TEMP报告.txt>`。真实网络：`JarkViewer.exe --probe --update-check --out <TEMP报告.txt>`，可追加 `--update-source 0`（GitHub）、`1`（gh-proxy.com）或 `2`（gh-proxy.org）只请求指定来源。指定来源不回退，便于区分代理本身是否可用；未指定则走完整回退。必须同时核对退出码和报告。真实网络可用性是当次结果，不作为代理持续可用的保证。

- PowerShell 用 `pwsh`，Python 脚本用 `python -I`。Python 回归通常需要 Pillow / numpy，媒体语料生成需要命令行 ffmpeg / ffprobe；这与应用内的静态 FFmpeg 是两回事。
- 生成语料、设置、缩略图缓存、导出、截图与报告使用独立 TEMP 目录。真实语料 `D:/Downloads/test` 只读；测试前后核对原文件哈希和修改时间。
- 会触碰设置/缓存的 GUI 验证必须使用独立 exe 副本。部分专用脚本自行复制，通用 `capture_window.ps1` 和导航等脚本不会替你隔离，调用前确认。`test_navigation.ps1 -CheckSettings` 明确要求 TEMP 副本。
- GUI 测试用 `settings_fixture.py` 将 XML 写入副本旁的 `JarkViewer.db`。鸟瞰、放大平滑与视频硬解使用正向布尔值。只有 2.0 迁移回归生成旧的二进制布局。
- GUI 脚本串行执行，会操作鼠标键盘；运行时避免同时操作测试窗口。修改布局后同步坐标、DPI 换算与就绪条件。
- 使用 `Session` 的窗口回归在移动鼠标前确认测试 HWND 已成为前台，无法取得前台或途中失焦立即停止本次输入；结束后恢复原前台与鼠标位置，尊重用户主动切换。不能只调用 `SetForegroundWindow` 而忽略结果；窗口尺寸使用实际客户区值，不能假定请求尺寸未被最小尺寸限制修改。
- 若窗口仅因用户临时操作失去前台，清理中止的测试进程后立即重启该项完整回归；用户会在测试运行期间暂停操作。单次或前两次失焦按可重试的环境中断处理，连续三次仍异常才进一步排查其它原因。
- 成功截图不代表语义通过。优先像素、状态和文件字节断言；看图窗口须等标题出现原图尺寸再截图，不能把 256px 渐进预览算作原图。播放器标题只有文件名，须单独判断就绪。
- 检查退出码和报告中的失败/跳过原因；缺少设备或语料是未验证，不能写成通过。媒体性能要对照时长和真实窗口表现，不能只看一个解码耗时。

## 构建与源码检查

```powershell
pwsh ./buildRelease.ps1
pwsh tools/check_source_invariants.ps1
python -I tools/gen_vs_project_files.py --check
```

新增不变量检查时配一条故意制造错误的反向用例，并在构建结束后单独运行：

```powershell
pwsh tools/verify_source_invariant_checks.ps1
```

反向验证会原地改写再按原字节还原源码，不与编译或其它编辑并行；运行后确认工作区没有残留。用脚本计算实际用例数，不硬编码总数。

## 无界面探针

JPEG 保存质量的界面回归使用 `python -I tools/test_jpeg_quality.py --exe x64/Release/JarkViewer.exe --out <TEMP新报告目录>`。它在独立 exe/设置下生成图片，验证编辑另存、覆盖、1–100 范围、PNG 像素保持、批量转换/缩放和最小窗口可达性；使用 Pillow 读取实际 JPEG 量化表确认质量，不能只按文件体积判断。报告目录需为本次新目录，结果写入 `report.json`，保留截图与输出文件；`--batch-only` 可定向重跑批处理部分。

批量实况视频导出使用 `python -I tools/test_batch_video_export.py --exe x64/Release/JarkViewer.exe --gui --out <TEMP新报告目录>`，依赖 FFmpeg/ffprobe、Pillow 和 numpy。在 TEMP 生成带声音的 MP4/MOV、LIVP、带 XMP 长度/厂商尾块/无长度标记的 MotionPhoto 和侧车对，逐字节核对导出容器并检查音视频轨，覆盖普通/损坏图片、同批输入与侧车保护、重名追加序号、覆盖及失败保留。`--gui` 串行检查硬件/WARP 下混合选择、切换任务、最小窗口执行及正常退出；`--real-corpus <实况目录>` 追加只读真实语料，并核对输入哈希和修改时间。取消和锁定目标另由 `--batch-test` 固定验证。

LIVP 静态图解码使用 `python -I tools/test_livp_decode.py --real-file <只读LIVP文件>`，依赖 Pillow，所有产物在独立 TEMP。生成 JPEG 内容与 JPEG/HEIF 条目名的组合，检查 stored / deflate、EXIF 6 和批量 PNG 像素；真实样本追加 HEIC 内容错名、静态/带视频包、独立解码像素对照及原视频字节验证，并核对输入 SHA-256 和修改时间。

重命名回归使用 `python -I tools/test_rename_order.py --exe x64/Release/JarkViewer.exe --out <TEMP新报告目录>`。在硬件/WARP 的隔离副本下连续改名，用标题序号、实际画布像素、解码和 GPU 上传日志核对浏览顺序、倍率/平移/旋转与缓存保持；同名冲突和文件共享锁分别验证校验/磁盘失败路径，重新打开目录后验证恢复实际排序。仅改名合成图片，核对前后文件哈希，报告为 `report.json`。

超大图实机对照使用 `python -I tools/test_large_image.py --exe <原版或新版.exe> --image <只读原图> --size 43890x38875 --out <TEMP报告目录>`。脚本把输入复制到隔离目录，避免邻图预读干扰；以标题末尾的实际尺寸确认原图接管（文件名含尺寸不能算就绪），记录逐次缩放、平移像素变化、工作集和原图 SHA-256。新版可追加 `--expect-single-decode` 验证缩略图没有重复完整解码。计时含稳定等待和截图，不代表单帧 GPU 时间。`python -I tools/test_jxl_decode.py --exe <新版.exe> --out <TEMP报告目录>` 用 FFmpeg/libjxl 生成无损 RGB、灰度和透明样本，并在 100% 下比对实际窗口像素。GUI 串行执行。

H-03 / H-27 回归：`--probe --resample-test --out <TEMP报告>` 覆盖奇数尺寸/非连续 ROI 的透明面积平均、低 alpha 金字塔、OpenCV 字节边界、并行线程独立预算、多页 TIFF 累计预算及嵌套重任务回收。对真实大图追加硬件与 `--warp --enlarge`，分别确认原图接管和放大后平移。用启动环境 `JARKVIEWER_DECODE_BUDGET_MIB=512` 验证同一巨幅文件在小预算下提前失败，再清除覆盖复测；每次使用独立 exe/设置目录，原文件哈希和修改时间前后保持一致。预算是估算，报告不能把它表述为第三方内部或整个进程的绝对内存上限。

`python -I tools/test_large_decode_budget.py --corpus F:/Documents/超大图 --gigapixel --out <TEMP新目录>` 串行执行上述预算专项，保留退出码、报告与峰值工作集，直接调用本轮 Shell DLL 检查超限拒绝；`--gigapixel` 流式压缩生成 65536×32769 的灰度 PNG，验证超过 `2^31` 像素仍可解码。主程序默认允许 WIC 对部分缺尾 PNG 的兼容读取，拒绝测试使用明确截断的 IHDR 或非法颜色类型。libpng 的错误跳转使用真实 CFG 函数入口，不能重新直接保存 MSVC `longjmp` intrinsic 地址。

同一脚本追加 `--alpha-gui --baseline <修改前.exe>`，在 TEMP 生成 17001×2049 的透明 PNG，串行比较旧/新硬件与 WARP 的缩放、400% 平移、原图完整性和峰值工作集。只测试当前行为可省略 `--baseline`；前后对照必须使用同一语料和独立程序设置，计时及内存仅代表当次本机测量。所有大图界面报告保存实际 exe SHA-256。

入口是 `JarkViewer.exe --probe`。显式传 `--out`，否则报告默认落在工作目录的 `decode-probe.txt`。GUI 子系统输出不适合依赖终端；在交互式 PowerShell 中管道可确保等待进程退出，报告写完后再读取：

```powershell
& ./x64/Release/JarkViewer.exe --probe --cache-test --out "$env:TEMP/cache-test.txt" | Out-Null
if ($LASTEXITCODE -ne 0) { throw 'cache-test failed' }
Get-Content -LiteralPath "$env:TEMP/cache-test.txt" -Encoding utf8
```

终端编码导致乱码时用 `python -I` 按 UTF-8 读报告。探针应保留继承的 stderr 重定向，不强行重开到控制台，原因见 [WP2 排障](debugging.md#wp2-解码耗时与重定向)。

下面是同一入口的选项；均追加 `--out <报告.txt>`，每项使用独立报告：

| 选项 | 覆盖内容 / 所需输入 |
| --- | --- |
| `<文件...> --full` | 解码、EXIF、全部动图帧；支持多路径，通配符先由 shell 展开 |
| `--annotate --annotate-out <目录>` | 合成底图和标注像素断言，无需图片 |
| `--color-test` | ICC 恒等跳过、alpha 保留、串并行一致、P3 已知落点 |
| `--hdr-test [HDR 样本...]` | 增益图解析、PQ 编码值的绝对亮度、SDR 压缩与 alpha、线性 HDR 识别。传入的每张图必须交付同尺寸 HDR 源和 8 位 SDR 位图 |
| `--resample-test` | 四种旋转、两种通道、平滑块复用、超宽位图边界 |
| `--packed-image-test` | 多瓦片边界全图/局部还原逐字节相同、高熵输入回退，以及解压缓存预算 |
| `--cache-test` | 字节预算、LRU、外部持有、至少两条、预取边界；改名迁移及取消/重请求的在途竞态 |
| `--spectrum-test` | 频段、电平、直流过滤、衰减、按播放位置取帧 |
| `--svg-test` | CSS 折叠、直通 alpha、区域/旋转、filter/textPath 能力边界 |
| `--sort-test` | 自然序、时间/大小排序及当前图片下标 |
| `--exif-test` | UserComment 字符集前缀、UTF-16 端序/BOM/中文；十一种语言的子图/缩略图分组前缀、编号、未知字段与显示顺序 |
| `--rotation-save-test` | 方向合成表、JPEG/PNG/WebP 静态容器 EXIF 更新、其它 EXIF 保留、像素不变及重开时的方向应用 |
| `--print-test` | GDI 方向、颜色、行距及抖动布局；不提交打印作业 |
| `--navigation-test` | 鸟瞰几何、定位和手势归属 |
| `--compare-test` | 多图网格区域、旋转适配、相对缩放倍率与归一化中心同步 |
| `--thumbnail-test --out-dir <目录>` | 持久缓存、LRU、并发、清理 epoch 与本地解码兜底 |
| `--shell-thumbnail <图片> --out-dir <目录>` | Shell 缩略图提取、方向和透明度 |
| `--batch-test` | 原子保存、同批输入保护、失败保留、16 位透明图转换 |
| `--background-test --out-dir <TEMP新目录>` | 桌面/锁屏接口只读激活、静态背景准备、位深/透明/旋转、覆盖保护、失败与 worker 生命周期；不调用系统设置接口 |
| `--lang-test` | 全目录十一种语言完整性、格式占位符、ImGui 稳定 ID 与参数格式化、拉丁字母与天城文字体覆盖；窄/宽文案和帮助正文抽样 |
| `--timeline-test <媒体...>` | 原始时间戳、共同起点、跳转下界、暂停预览、拖动、重播与 EOF |
| `--video-test <媒体...>` | 暂停、双向 seek 首帧、单帧、EOF、重播、拖动；纯音频走无帧断言 |
| `--playback-test <媒体...>` | 交付率、间隔、时钟倍速、最大停滞，对照媒体时长 |
| `--audio-test <音频>` | 音量 0 的真实 XAudio2 提交、时钟、背压、flush、暂停 |
| `--hw-test <视频...>` | 硬解优先与强制软解逐帧对照：帧数/PTS/尺寸和像素容差 |

### 生成与使用语料

HDR 实机测试用开着 Windows HDR 的显示器和 TEMP 程序副本，分别加载 PQ PNG / AVIF / HEIC / JPEG XL / TIFF、Radiance、OpenEXR、Ultra HDR JPEG 以及相邻 SDR 图。标题须进入原图尺寸。开启应用 HDR 开关后，核对日志中的 FP16 scRGB 交换链和 HDR 画布上传。切到 SDR 图、关闭开关或强制 CPU 画布时，核对 SDR 呈现。长边超过纹理限制的样本追加 100% 缩放、平移和旋转，检查上传可视块仍启用 HDR。亮度定量对照采用能读取 FP16 scRGB 的窗口捕获，以已知 100 / 1000 nit 的灰阶为基准。

```powershell
$corpus = Join-Path $env:TEMP ('jv-corpus-' + [Guid]::NewGuid().ToString('N'))
python -I tools/gen_testdata.py $corpus
$inputs = @((Get-ChildItem -LiteralPath $corpus -File -Recurse).FullName)
& ./x64/Release/JarkViewer.exe --probe @inputs --full --out "$corpus/decode.txt" | Out-Null
$probeExit = $LASTEXITCODE
Get-Content -LiteralPath "$corpus/decode.txt" -Encoding utf8
```

生成集包含故意损坏、错扩展名、无扩展名和方向样本，不能要求每个文件解码成功；需要按预期核对失败原因。要自动汇总预期结果，使用下面的审计入口。

ICO/CUR/ANI/ICNS 专项回归使用 `python -I tools/test_icon_decode.py`。生成 ICO、PNG/DIB 光标、ANI 重复序列与时长、ICNS PNG/JPEG 2000、RGB 原始/RLE 与黑白掩码样本，核对查看器批量 PNG 导出及本轮缩略图 DLL 的 ICNS 像素。直接调用 DLL 时验证它跳过 Windows Shell 负责的 ICO/CUR/ANI，并继续解码前缀与 CUR 相同的 TGA。另验证截断、坏索引与坏长度的拒绝结果。程序副本、设置、语料和报告均在 TEMP。

新增绘画/纹理/矢量格式专项回归：`python -I tools/test_additional_formats.py`。需要构建所用的 MSVC、Windows SDK、Pillow / numpy；在 TEMP 编译一个测试桥接 DLL，验证完整 Aseprite 动画各帧，再核对查看器、Shell DLL 与批量 PNG 输出。涵盖 SVGZ、KRA/ORA、XCF 分块与压缩/高位深/蒙版/组/空图层、Aseprite 关联 cel、KTX/VTF、RGB/RGBA BC1（含 sRGB）、BC6H、WMF/EMF/EMZ/WMZ 与损坏输入。追加 `--gui` 可核对 BC1 的不透明黑色和透明棋盘，以及其他新增格式的原图接管和矢量缩放。报告位置由脚本打印。

PSD/PSB 专项回归（Pillow / numpy）：生成不同位深、颜色模式、透明/专色通道和压缩组合，直接加载本轮缩略图 DLL 检查像素，同时验证探针、批量导出与坏输入拒绝。无兼容性合成图的生成样本另覆盖层叠顺序、隐藏、负坐标、越界裁剪、opacity/fill opacity、直通 alpha 和 16 位 `Lr16`；真实纯白合成图必须保持纯白。指定真实样本目录时，合成图按内嵌 ICC 与 Pillow 的独立解码结果比对，无合成图的样本使用同名 PNG 参考，并核对原文件哈希和修改时间；PSB 只在内存重包装合成图供 Pillow 读取。全部输出放在命令打印的 TEMP 目录。

```powershell
python -I tools/test_psd_decode.py --real-corpus D:/Downloads/test/psd
```

媒体改动还应覆盖带/无音轨、短音轨、纯音频、竖拍旋转、长 GOP、4K、大于 256 MiB 文件及截断输入。音轨选择使用 `python -I tools/gen_testdata.py <TEMP语料目录>` 生成的 `multi_audio.mp4`，`--video-test` 会检查枚举、切换、播放状态及位置保持。`--video-test` 的 seek 是异步的，先 pump 再采样基准；短片恢复断言的下界按媒体时长夹取，不能把自然播完当失败。

## 专项 GUI 命令

下列占位路径要替换；通用脚本的 `-Exe` 应指向事先放在 TEMP 的独立副本。

```powershell
python -I tools/test_settings_storage.py --exe x64/Release/JarkViewer.exe
pwsh tools/test_cache_budget.ps1 -Exe x64/Release/JarkViewer.exe -Image <中等图片> -Copies 12
pwsh tools/test_navigation.ps1 -Exe <TEMP副本.exe> -Image <图片> -OutDirectory <截图目录> -CheckSettings
pwsh tools/test_player_resize.ps1 -Exe <TEMP副本.exe> -Video <视频> -OutDirectory <截图目录>
pwsh tools/test_player_scaling.ps1 -Exe <TEMP副本.exe> -Video <棋盘格视频> -OutDirectory <截图目录>
pwsh tools/test_placement_memory.ps1 -Exe x64/Release/JarkViewer.exe -Media <视频> -Image <图片>
pwsh tools/test_editor_text.ps1 -Exe <TEMP副本.exe> -Image <图片> -Out <截图.png>
pwsh tools/test_language_override.ps1 -Exe x64/Release/JarkViewer.exe
python -I tools/test_batch_lifecycle.py --exe x64/Release/JarkViewer.exe
python -I tools/test_print_preview.py --exe x64/Release/JarkViewer.exe
python -I tools/test_native_modal_windows.py --exe x64/Release/JarkViewer.exe
python -I tools/test_native_modal_windows.py --exe x64/Release/JarkViewer.exe --geometry-only
python -I tools/test_native_modal_windows.py --exe x64/Release/JarkViewer.exe --resize-edges
python -I tools/test_help_page.py --exe x64/Release/JarkViewer.exe
python -I tools/test_theme_controls.py --exe x64/Release/JarkViewer.exe
python -I tools/test_wasd_pan.py --exe x64/Release/JarkViewer.exe
python -I tools/test_viewer_shortcuts.py --exe x64/Release/JarkViewer.exe
python -I tools/test_rotation_save.py --exe x64/Release/JarkViewer.exe --out <TEMP新目录>
python -I tools/test_background.py --exe x64/Release/JarkViewer.exe
python -I tools/test_edge_hover.py --exe x64/Release/JarkViewer.exe
python -I tools/test_gui_focus.py
python -I tools/test_exif_refresh.py --exe x64/Release/JarkViewer.exe
python -I tools/test_music_player.py --exe x64/Release/JarkViewer.exe
python -I tools/test_player_playlist.py --exe x64/Release/JarkViewer.exe
python -I tools/test_player_taskbar.py --exe x64/Release/JarkViewer.exe
python -I tools/test_player_timeline.py --exe x64/Release/JarkViewer.exe
python -I tools/test_player_filename_fonts.py --exe x64/Release/JarkViewer.exe
python -I tools/test_live_resize.py --exe x64/Release/JarkViewer.exe
python -I tools/test_fullscreen_escape.py --exe x64/Release/JarkViewer.exe
python -I tools/test_tagged_wave.py --exe x64/Release/JarkViewer.exe --real-file <问题音频>
```

`test_settings_storage.py` 在 TEMP 通过正常启动和退出验证 2.0 开关组合、同名原子替换、保存失败后的重试、窗口几何、Unicode 路径、关联、临时语言、无效字段回默认以及损坏或未知版本的保护。可追加 `--legacy-db <2.0生成的配置副本>` 核验正式版生成的设置。

`test_native_modal_windows.py` 在硬件和 WARP 下用主窗口右下边缘按钮打开设置，等子窗口出现后在其外松手，再验证首个真实点击切换复选框。`test_print_preview.py --wheel-only` 可定向验证滑块滚轮。导航语料要有足够同目录图片（建议 20 张），缩略图带两侧可能留空，应点击当前图相邻的实际项目。文字回归必须同时断言输入变化和画布预览，不能只保存截图；Unicode `WM_CHAR` 只覆盖上屏结果，候选窗组字还需真实输入法检查。

`test_navigation.ps1 -CheckSettings` 通过 TEMP 独立程序副本的测试出口读取实际控件屏幕矩形，滚动常规页后点击清理按钮，检查清理版本推进、完成状态、64064 字节空索引及重启后的导航偏好。它复用受限的 `JARKVIEWER_UPDATE_TEST_DIR`，父进程环境在启动后还原；正常运行不输出这些测试文件。

真实输入法使用 `python -I tools/test_ime_input.py --exe x64/Release/JarkViewer.exe --out <TEMP新目录>`。在硬件与 WARP 下发送实际键盘扫描码，核对中文组字、候选位置和候选条的实际桌面像素，再验证“测试”只上屏一次、组字结束和画布预览。进程内测试出口读取原生编辑窗口的 IME 状态；外部进程的 `ImmGetContext` 不能作为窗口没有 IME 的证据。脚本恢复键盘布局和临时 CapsLock 调整，不使用剪贴板。

`test_rotation_save.py` 在 TEMP 生成 JPEG 并使用隔离程序副本，硬件/WARP 下分别验证切图和退出时的应用、放弃与取消；核对文件哈希、EXIF Orientation 和重开后的尺寸。`--rotation-save-test` 使用内存编码的 JPEG/PNG/WebP 与 HEVC 静态 HEIF 样本，检查方向合成、重复旋转、已有 Make 标签保留、像素不变、HEIF 已有 Orientation 原位更新与重开方向、无方向标签和含 irot HEIF 的拒绝保护。

`test_background.py` 使用 `JARKVIEWER_BACKGROUND_TEST_DIRECTORY` 将生成背景与系统调用请求写入 TEMP，后台在该变量非空时绝不调用 Windows 设置接口；覆盖路径超出进程 TEMP 时失败，不回退真实设置。它验证应用内右键菜单显示，再按源码中的 ContextMenu 编号分派菜单项使用的同一 WM_COMMAND，核对完整图像、旋转、EXIF 方向、透明、GIF 首帧、LIVP 静态图、SVG、重复设置不同文件名和损坏输入置灰。`JARKVIEWER_BACKGROUND_TEST_DENIED=1` 仅在该模式内模拟系统拒绝，检查错误提示与本次输出清理。`--background-test` 另外验证 16 位 alpha、不可覆盖已有目标、取消/回收/重启，以及系统接口只读激活；所有自动回归不修改真实桌面、锁屏或组织策略。

`test_music_player.py` 在 TEMP 生成带非方形 JPEG/PNG 封面的 MP3/FLAC/M4A、无封面 WAV，以及同时有普通视频轨和封面的 MP4。GPU/WARP 窗口回归检查音乐条带常驻、视频条带自动隐藏、音量提示的扬声器图标、光标静置 3 秒隐藏并在移动后恢复、暂停/播放中跳转保留状态、以松手坐标精确定位、取消按钮手势、频谱与圆形封面旋转、暂停冻结及小窗口布局。拖动用松手前的屏幕像素验证填充位置和时间字形变化，不能依靠截图消息或松手后的刷新补救。所有输入前验证前台 HWND；受影响的媒体状态机与频谱另跑 `--video-test <上述媒体...> --out <TEMP报告>` 和 `--spectrum-test --out <TEMP报告>`。

`test_player_playlist.py` 在 TEMP 生成自然排序视频、故意损坏媒体、音频分组和较长列表，核验单击选择/双击播放、当前进度保留、列表焦点、Ctrl+左右、滚轮与滚动条拖动、失败手动停留/自动跳过、刷新后临时项移除、顺序与逆序边界、循环回绕、随机连续播放、画面比例及全屏/小窗口布局。GUI 串行，每次输入确认前台，报告包含 exe 哈希及截图。`test_music_player.py` 的单媒体语料各放独立目录，避免连播干扰 seek 与音频布局验证。

播放器信息面板输入验证：使用上述 TEMP 副本打开音乐及视频，暂停后交替以中键、TAB、I 显隐面板，确认无需移动鼠标就能刷新、三个入口共享同一显隐状态，播放状态和音量保持不变；播放中重复中键显隐，确认不误触暂停或 seek。

`test_player_taskbar.py` 在硬件/WARP 的 TEMP 副本下生成静音 WAV，截取真实任务栏并检查跳转比例、暂停变黄与冻结、恢复、最小化继续增长、Home、同等时长文件连播重置、EOF 清除、重播与坏文件。需要可见任务栏和交互桌面；输入前检查前台，主动最小化期间不发送输入，若前台再次变化则停止。向测试 HWND 发送 `RegisterWindowMessageW(L"TaskbarButtonCreated")` 返回的消息，验证按钮重建后的重新同步，无需重启用户的 Explorer。视频及交接到看图窗口后清除进度可用 TEMP 副本补做人工验证；正常播放进度颜色由系统主题决定，暂停为黄色。

`test_live_resize.py` 使用确认前台后的真实非客户区边框拖动，并检查 `GetGUIThreadInfo` 的移窗/改尺寸状态；在鼠标松开之前截取屏幕，不用会触发窗口绘制的截图消息。GPU/WARP × 60/320Hz 模拟节拍覆盖音乐、视频及图片，比较暂停时松手前后布局、音乐进度条 DPI 高度，以及按住边框不移动时的播放/动画。所有 exe、设置、生成素材和截图在 TEMP，结束时释放测试按键并恢复原前台/鼠标；失焦停止继续拖动。

`test_fullscreen_escape.py` 覆盖图片、音频与暂停视频的 GPU/WARP 窗口：普通/最大化进入全屏后，首次 ESC 退出全屏并恢复原窗口几何，自动重复 ESC 不连带退出，松键后再次 ESC 退出程序。另覆盖幻灯片自动进入全屏与手动全屏后启动幻灯片，检查 ESC 同时停止翻页并回到窗口模式。所有设置/素材/截图在 TEMP，输入前验证前台。

`test_tagged_wave.py` 生成 PCM/MP3 音轨的 WAVE、三种 ID3v2 版本、v2.4 footer、连续标签和损坏长度样本，覆盖解码、暂停、双向 seek、拖动及 EOF。可传 `--real-file` 只读验证实际问题文件，运行前后核对 SHA-256；所有生成文件、exe 副本及报告放 TEMP。

硬解缩放回归使用 H.264 4:2:0 棋盘格，`yuv444p` 无损片通常只能走软解。可生成：

```powershell
ffmpeg -f lavfi -i "nullsrc=s=320x240:d=4:r=10,format=yuv420p,geq=lum='if(eq(mod(floor(X/8)+floor(Y/8),2),0),0,255)':cb=128:cr=128" -c:v libx264 -crf 1 -pix_fmt yuv420p <棋盘格.mp4>
```

开启日志核对 `解码=硬解(d3d11va)`，再跑播放器 resize/scaling 两条回归。硬解运行期回退可用 [故障注入步骤](debugging.md#硬件解码) 单独覆盖。

### GPU 画质与 CPU 性能对照

```powershell
python -I tools/test_gpu_rendering.py --exe x64/Release/JarkViewer.exe --out "$env:TEMP/jv-gpu-after" --seconds 5
python -I tools/test_gpu_rendering.py --exe <修改前独立构建.exe> --out "$env:TEMP/jv-gpu-before" --corpus <首次生成的TEMP语料目录> --benchmark-only --seconds 5
```

脚本复制 exe 并生成独立设置，验证关闭放大平滑后缩小仍抗锯齿、放大按设置变化、100% 像素对齐、四种旋转及 GPU 旋转动画、透明棋盘、隐藏 RGB 不污染 alpha 边缘、33000×40 超宽图裁剪、GPU 切图过渡两轴双方向与 resize，以及暂停视频 resize。4K60 H.264 4:2:0 素材由 ffmpeg 生成；硬件不支持时应记录 GPU 路径未覆盖，不能把软件回退写成直通通过。程序退出日志的 `gpu_frames/cpu_frames/hw_readbacks` 用于确认正常硬解显示没有 CPU 回读，实际呈现帧计数用于核对播放节拍。

`report.json` 保存可执行文件 SHA-256、逻辑核数、语料路径、截图、CPU 核秒、按整机核数折算的占用与进程工作集。有 `nvidia-smi` 时附显卡利用率、解码利用率、显存和功耗样本；这些是整卡统计，包含桌面及其它程序，不能当作单进程 GPU 占用。前后使用同一素材、窗口尺寸及刷新率，GUI 测试串行，测量期间不构建。报告中的视频画面变化断言只能证明在播放，帧率还要结合呈现日志与 `--playback-test`；不要用解码帧数代替真实呈现帧数。CPU 降幅是同机对照结果，不作为跨硬件的固定百分比承诺。

## 显示刷新节拍

```powershell
python -I tools/test_frame_pacer.py
python -I tools/test_display_pacing.py --presentmon <PresentMon.exe路径> --rates actual 60 320
python -I tools/test_display_pacing.py --presentmon <PresentMon.exe路径> --resize --rates actual 60 320
```

时序自检覆盖60/100/120/144/160/320Hz、59.94Hz、高频输入、空闲恢复、显示模式切换和绘制超时。PresentMon回归只捕获测试PID，确认前台后进行500Hz模拟拖动，报告应用提交与实际显示频率，不能把Present次数当成屏幕可见帧数。低于目标时记录硬件是否跟得上，不主动降低目标频率。

`--resize` 使用生成的音乐文件并真正按住窗口边框，核对模态循环状态，在不移动边框的情况下测量持续动画的呈现频率，隔离计时器节拍与反复重建交换链的开销。真实改尺寸时的布局及暂停/播放行为另由 `test_live_resize.py` 覆盖。

`JARKVIEWER_TEST_REFRESH_RATE` 是仅用于验证的进程级覆盖，不写设置、不修改显示器模式。模拟320Hz可验证3.125ms调度；若实屏为100Hz，可见更新仍最多约100fps。跨物理屏幕与320Hz真机验证需要对应设备；捕获权限/工具缺失记为未验证。

## 无图形硬件模拟

真实超大位图可运行 `python -I tools/test_large_image.py --exe <新版.exe> --image <只读原图> --size <宽x高> --warp --enlarge --out <TEMP报告目录>`，覆盖缩小、100%、200%/400% 放大及放大后平移。省略 `--warp` 对照硬件路径，追加 `--no-smoothing` 对照最近邻；`--enlarge-only` 可定向覆盖 100% 以上。报告核对保存的平滑开关，以及实际 WARP、硬件失败模拟和 CPU 画布日志。

```powershell
python -I tools/test_software_rendering.py --exe x64/Release/JarkViewer.exe --out "$env:TEMP/jv-warp-test" --pipelines auto
python -I tools/test_software_rendering.py --exe x64/Release/JarkViewer.exe --out "$env:TEMP/jv-warp-compare" --pipelines shader cpu baseline --benchmark-only
```

`auto` 模拟硬件 D3D11 创建失败，验证自动 WARP + CPU 画布及软件解码；`shader`/`cpu` 强制两种 WARP 画布，`baseline` 保留硬件渲染但关闭视频硬解。脚本检查实际设备/解码日志、透明棋盘、缩小抗锯齿、放大开关、100%、旋转、暂停 resize/seek，并测 720p30、1080p60 和 4K60 的进程 CPU 与真实呈现帧率。帧率不足会记录原值，不用源帧率代替。

临时参数 `JARKVIEWER_D3D_DRIVER=warp` 强制软件设备，`hardware-unavailable` 模拟硬件设备创建失败；`JARKVIEWER_CPU_CANVAS=0/1` 分别强制 shader/CPU，空值使用自动选择。测试使用 TEMP 的独立 exe/设置，不禁用系统显卡；这是应用层无硬件渲染模拟，真机无 GPU 时的桌面合成 CPU 开销不在进程测量中。脚本报告保留 SHA-256、像素检查、CPU 核秒、工作集、帧率与各实例日志。

## 综合回归

[`test_refactor_audit.py`](../tools/test_refactor_audit.py) 先复制 exe，将程序、设置、语料和报告放在独立 TEMP 目录，保存退出码、耗时、断言、失败与跳过原因。`--gui` 追加界面测试，`--real-corpus` 只抽样，不等同于全目录实测。默认只运行只读的源码检查；显式 `--verify-invariants` 才执行会原地改写源码的反向验证，必须在构建与编辑停止后运行。`--cases` 未选中任何验证用例时返回失败，不能只凭语料生成成功判断通过。

```powershell
python -I tools/test_refactor_audit.py --gui --stress-rounds 8
python -I tools/test_refactor_audit.py --gui --cases "batch*,color,annotate" --stress-rounds 0
python -I tools/test_refactor_audit.py --real-corpus D:/Downloads/test
```

## 全量真实语料

音乐目录使用独立入口，避免通用图片探针把纯音频的空图像帧误报为失败：

```powershell
python -I tools/test_music_corpus.py D:/CloudMusic
python -I tools/test_music_corpus.py F:/Music --sample 50
python -I tools/test_music_corpus.py F:/Music --sample 50 --seed <报告记录的种子>
```

逐文件完整解码，并与外部 FFmpeg 的 48kHz 双声道样本数对照，容许 100ms 尾部差异；随后串行、静音运行真实音频输出与播放状态机（暂停、双向 seek、拖动、EOF）。完整解码使用两条独立任务，不与声卡时钟检查并发。报告包含实际容器、退出码、断言、原文件前后 SHA-256/修改时间；程序和报告放 TEMP，原文件只读。此入口不操控窗口前台或鼠标，未覆盖逐文件界面视觉。

无 ID3 标签的裸 MP3/AAC 可能嗅探为 Unknown，媒体探针仍按播放器的扩展名规则补做完整解码；保留原嗅探结果供排查，不能因此跳过音轨检查。通用探针的图像部分会拒绝纯音频，音乐审计据媒体样本结果判断解码是否成功。

`--sample` 从支持的音频扩展名中无重复随机抽样，排除封面 JPG 等非音频文件；`metadata.json` 保存候选数量与随机种子，`inventory.json` 保存本次实际选中文件及哈希。输入目录不变时可用 `--seed` 复现同一批文件。

第一步打印报告目录，填入后续命令；界面流程串行运行。程序、输出与缓存独立，原文件始终只读。

```powershell
python -I tools/test_real_corpus.py D:/Downloads/test --workers 2
python -I tools/test_real_corpus_playback.py <报告目录>
python -I tools/test_real_corpus_ui.py <报告目录>
python -I tools/test_real_corpus_ui.py <报告目录> --export-only
python -I tools/test_real_corpus.py --summarize <报告目录>
```

`report.html` 提供逐文件结果与截图链接；`inventory.json`、`results.json`、`metadata.json` 保存哈希、程序版本与运行配置。最终汇总会再次核对原图。全量解码成功不等于与其它渲染器逐像素一致；SVG 能力边界仍以当前库为准。

目录中混有 CSV、README、Git 元数据、旧 exe 或设置/缓存时，完整清单和实际拒绝退出码保留，结果单列为 `not-media`。已确认并接受的位流兼容边界可在运行或汇总时显式提供 `--known-incompatible <相对路径...>`；这些输入单列为 `known-incompatible`，绝不计入解码通过数。缺省情况下仍把格式失败报为失败。当前最新版 WP2 不兼容部分旧草案位流。

界面阶段可用 `test_real_corpus_ui.py <报告目录> --exe <指定程序>` 验证新构建，`ui/metadata.json` 单独记录程序哈希与选中索引，避免与此前解码/播放阶段的构建混淆。界面每次输入核对前台，源图旋转在退出前恢复，测试只修改独立 exe 的设置。

巨幅图可显式设置 `--load-timeout`，只看到缩略图不能算原图接管通过。每个样本的日志放在该样本的 TEMP 目录，定向复测使用 `--only <index>` 并合并回完整结果。`test_viewer_content_routing.py` 用实际硬件/WARP 画布像素验证缺失/未知后缀的 PNG，也验证损坏与不存在的输入仍显示错误页并正常退出。

同一脚本还覆盖 NEFX 的目录导航、方向尺寸与 Shell TIFF 的 8 种非对称方向像素；`--shell-only` 可只跑 DLL 部分，不改真实文件关联。已有导出可用 `test_real_corpus_ui.py <报告目录> --verify-export-only` 只复核完整性。Pillow 的本次像素预算按已成功解码的最大原图设置，校验结束恢复；超过该预算的异常输出仍拒绝，不改应用或系统的尺寸限制。

## 线程竞态检测

```powershell
python -I tools/test_thread_sanitizer.py --distribution Ubuntu --out <TEMP新目录>
```

需要 WSL、支持 C++23 的 g++、libtsan，以及 `pkg-config opencv4`。脚本复制当前真实的 ImageAssetCache、AudioSpectrumAnalyzer 和 Localization 源码，在 TSan 下执行并发加载/清空/改名/预算回收、频谱生产/重置/读取及语言快照发布/读取；故意不加锁的对照必须报竞态，正常压力用例不得出现竞态报告。源码哈希、构建日志与报告保留在 TEMP。

缓存测试仅对 Win32 资源模型使用平台适配，算法源码不改写；不覆盖 HWND、D3D11、FFmpeg 和未插桩的 OpenCV 库内部。不能把该结果解释为整个 Windows 应用均不存在数据竞态。物理跨副屏验证需要至少两块启用的显示器；单屏环境应记录受限。

### Windows 原生生命周期检测

```powershell
python -I tools/test_native_verifier.py --rounds 4 --plain-rounds 2 --gui --out "$env:TEMP/jv-native-new"
python -I tools/test_native_verifier.py --cases "libraries*,gui-*" --gui --rounds 8 --plain-rounds 0
```

需要 MSVC x64、Application Verifier、当前 WinDbg 的 x64 cdb、Pillow/numpy 和命令行 FFmpeg。脚本优先探测已安装的 WinDbg，可用 `--cdb <路径>` 显式指定。Windows 11 24H2 及以后拒绝旧于 26100 的 SDK cdb：本机相同库测试在 22621 调试器下三次异常，29661 调试器下四次通过，脱离调试器两次通过。旧调试器中的未初始化指针/flush 栈不能直接作为 FFmpeg 缺陷证据；切换工具并保留同二进制对照，再判断归属。

工具对照可重跑 `python -I tools/fixtures/native_verifier/compare_debuggers.py --metadata <上次原生报告目录/metadata.json> --old-cdb <旧cdb路径>`。它核对已构建库压力程序的 SHA-256，然后原样复制，用旧工具三次、当前工具四次、无调试器两次执行。旧工具失败原样保留在结果中；脚本退出码检查当前工具、无调试器和清理是否成功，不把旧工具异常算作应用回归失败。

入口给 TEMP 副本使用随机 exe 名，只为这些名称启用 Heaps、Handles、Locks、Threadpool，避免影响正常 JarkViewer.exe。结束时关闭自己的 Verifier 设置并核对 IFEO 没有活动值；Windows 可能保留空键。配置工具通过 PowerShell 7 的 ShellExecute 启动，需要本机允许 Application Verifier 的配置权限。所有程序、设置、生成语料、调试输出、Verifier 日志和 dump 位于 TEMP；不访问真实语料。

故意双重关闭句柄、错误释放锁和访问已释放堆的三项对照必须被捕获；并发 CRT 清零/线程创建作为工具健全性检查。随后直接链接工程当前静态库，在四条原生线程中检查 FFmpeg 分配、H.264 八帧线程的打开/flush/销毁，以及 OpenCV PNG 编解码像素和 AREA 重采样。它不改写库算法，也不重新编译或替换库。

实际 Release 进程反复执行 `--video-test`（视频与纯音频的暂停、双向 seek、拖动、EOF、软件回退和关闭后保留 GPU 帧），再检查缓存、缩略图、批处理取消、背景准备取消和重采样。`--plain-rounds` 在相同 Verifier 配置下脱离调试器重复媒体测试，减少调试器改变时序造成的盲区。每项检查实际退出码和显式 `--out` 报告；调试器在首个异常/Verifier 断点保存全部线程栈与完整内存 dump，不能用 cdb 自身的零退出码代替程序结果。

`--gui` 串行驱动真实 HWND，在同一 PID 内反复图片→播放器→图片交接，穿插暂停、连续 seek、resize、模态刷新等待及等待期间退出；保留每次 HWND/PID/标题、窗口截图和呈现日志。Release 使用 `JARKVIEWER_D3D_DEBUG=1` 开启 D3D11 调试层，在 corruption/error 级消息上断点，硬件与 WARP 分别检查。缺少 Graphics Tools 调试层会失败，不能当作 GPU 验证通过。输入前检查前台，退出后恢复原前台。

Application Verifier 检查实际执行到的 Win32 堆、句柄、锁和线程池契约，D3D11 调试层检查资源/API 使用；两者都不是数据竞态检测器。覆盖不包含未执行的 OpenCV/FFmpeg 分支、第三方自定义分配器的全部内存操作、GPU shader/驱动内部及物理多屏；也不包含流式或区域解码。通过仅表示本次压力范围内没有发现所检测的问题，不能表述为“整个 Windows 应用无竞态”。Windows MSVC ASan 可作为单独的地址错误检测方案，但要检查库内部的普通访存必须重建并插桩对应库；现有 Release 的 Verifier 结果不等于 ASan/TSan 插桩结果。

## 优化审计回归

`python -I tools/test_optimization_audit.py` 使用 TEMP 的 exe/DLL 副本，执行标注历史、缓存、频谱、压缩位图、排序、缩略图、打印、SVG、ICC 和重采样自检，并直接调用本轮 Shell DLL 验证棋盘格 AREA 平均与透明预乘边缘。退出码与生成目录中的 report.json 都要检查。标注自检覆盖超出 100 步后保留内容与完整重做像素；缓存自检用可控的最后引用析构核对锁外释放。

依赖升级后追加 test_low_audit.py、test_icon_decode.py、test_additional_formats.py、test_psd_decode.py，并运行媒体/硬解/播放/音频/时间轴探针。界面串行选择 test_gpu_rendering.py、test_music_player.py、test_player_playlist.py、test_native_modal_windows.py、test_print_preview.py 和编辑文字回归；均保留隔离目录、报告和实际窗口像素。性能对照在所有构建完成后进行，避免编译负载污染计时。

音乐信息面板回归按窗口实际 DPI 检查首行文字跨度，并验证点击关闭后面板区域恢复为暂停画布、播放按钮保持不变；报告保留变化像素数和差值。不能用整个稀疏文字面板的平均变化量判断是否关闭，它会随元数据长度变化。
