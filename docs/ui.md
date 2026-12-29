# 界面与交互

[文档导航](README.md) · [架构导航](architecture.md) · [验证指南](testing.md)

## ImGui 宿主、主题与布局

`UiHost` 统一管理 Dear ImGui 的 Win32/DX11 后端、主题、字体、DPI、IME 与纹理池。业务实现 `D3D11App::DrawUi()`；设置、打印、批处理、编辑、重命名使用独立的原生 Win32 模态窗口，与主窗口共用界面线程，窗口内容由 ImGui 绘制。应用内提示、警告、错误和确认统一由 `DialogService` 绘制，主题、DPI、焦点、复制详情和异步回调都走同一套生命周期。

- 尺寸经 `uiScale()` / `dp()` 或 UiHost 缩放。工具窗和应用内对话框统一使用 `UiHost::beginModalWindow()` / `endModalWindow(visible)`：强制独立视口、原生 Win32 标题栏与边框，内容继续使用 ImGui 控件。右键菜单和播放器列表菜单也是 ImGui Popup，跟随应用主题。
- 工具窗口默认尺寸经 `fitWindowSizeToMonitorWorkArea()` 限制到显示器工作区，独立于主客户区大小。Win32 `WM_GETMINMAXINFO` 守住最小尺寸，系统边框负责缩放；重命名窗口按内容自动调整大小。新增控件要检查最小窗口下的可达性，底部固定按钮/说明按真实高度预留。
- 设置窗口默认客户区为 680 × 680 个逻辑像素，外层窗口禁止滚动以固定顶部标签栏，各标签页正文在独立子区域内滚动；文件关联页为扩展名列表和底部说明留出空间，工作区高度不足或手动缩小时列表仍可滚动。关于页将 GitHub 仓库超链接放在编译日期下一行，不单独保留个人主页按钮。
- 浅色控件使用白填充与灰边框；每次应用主题都重设 `FrameBorderSize`，防止切回深色后残留。回归 `test_theme_controls.py`。
- 前景绘制列表使用屏幕空间，客户区坐标先经 `uiPos()` 加主视口原点。`mainRes.png` 雪碧图切片 UV 内缩半像素，避免放大后串入邻格。
- 折行文本统一使用 `jark::ui::drawWrappedText()`，查看器 EXIF 与播放器信息面板共用，不再各维护一份测量/裁剪/滚动算法。
- 文件名字体不随界面语言限制：Segoe UI 合并中文/韩文与系统泰文字体（Leelawadee UI，缺失时依次尝试 Leelawadee、Tahoma），使列表及信息面板能够显示泰文名称；泰文合并保留分数字宽。音频底板的 `TextRenderer` 也按需追加一个系统泰文字体，与东亚回退各取一个候选，文件数据仍按路径共享。回归 `test_player_filename_fonts.py` 使用实际列表像素核验泰文字形。
- 图标统一定义在 `UiHost.h` 的 `jark::ui::icon`，优先普通几何字形；使用 Fluent/MDL2 私用码位前用图标探针确认存在。
- 同窗口控件标签须有独立 ImGui ID，必要时附 `##名字`。样式 Push/Pop 不依赖循环中会被点击修改的状态，避免失配触发错误恢复闪红框。

vendored ImGui 用 `[JarkViewer 本地修改]` 标记系统风格关闭按钮和 DX11 次级视口交换链配置。升级 ImGui 时检查并迁移这些改动。Dock 页签沿用 ImGui 默认的关闭行为。

## 输入、IME 与出帧

- `WndProc` 根据 `UiHost::processMessage()` 返回值提前返回，已处理的 `WM_IME_COMPOSITION` 不能再交 `DefWindowProc`，否则中文上屏重复。
- 不调用不可逆的线程级 `ImmDisableIME()`。UiHost 平时摘下 IME 上下文，`io.WantTextInput` 时挂回；候选窗位置由后端按文本光标设置。
- 工具窗口显示期间用 `EnableWindow(FALSE)` 禁用主 HWND，并阻止主窗口的鼠标、键盘、菜单和拖放输入。`endModalWindow()` 传入关闭后的真实可见状态，平台窗口先隐藏再恢复主 HWND；主窗口原本已被禁用时不能擅自启用，用户切到其它程序时不能抢回前台。新工具窗登记 `anyWindowVisible()` / `closeTopWindow()`，Esc 关闭已聚焦工具窗。
- 禁用主 HWND 前，如果主窗口仍持有鼠标捕获，向 ImGui 的事件队列补上鼠标按键释放。通过主窗口边缘按钮打开设置时，即使松手位置在设置窗外，设置控件也能响应首次点击。
- 工具窗打开保存、打印和目录选择时指定 `UiHost::dialogOwner()`，保持嵌套对话框的 Win32 模态与焦点归属。文件和目录选择使用 `IFileDialog` / `IFileSaveDialog`，支持长路径、DPI 和位置记忆；打印仍保留系统打印驱动界面。旋转应用、覆盖、删除等需要确认的操作使用异步 `DialogService`，不会阻塞渲染线程。原生工具窗的移窗/缩放循环复用主窗口的高精度出帧泵；上下文销毁前回收所有平台 HWND 与窗口过程状态。回归 `test_native_modal_windows.py`。
- Ctrl 快捷键打开工具窗时清理自己的 Ctrl 状态，避免释放消息被工具窗接走后卡住。
- `OnMouseRelease` 在 UI 捕获判断之前收尾已有手势，`OnPointerCancel` 处理失焦/取消/异常失捕获。正常抬起时后端 `ReleaseCapture()` 会同步重入，`m_processingMouseRelease` 区分这种情况。
- 客户区负坐标使用有符号 `GET_X_LPARAM` / `GET_Y_LPARAM`；滚轮 lParam 是屏幕坐标，先 `ScreenToClient`。`openContextMenu()` 接收客户区坐标并转换为主题化 ImGui Popup 的屏幕位置。
- 模态工具窗按事件与异步状态变化驱动出帧（输入、焦点、尺寸变化、窗口开关与异步完成时请求 `UiHost::kDefaultUiSettleFrames` 帧稳定窗口，静止后停止空刷，文本框聚焦时按低频刷新光标）；关闭工具窗后补帧确保平台视口与主画布清理完成。切图排入 refresh，切换幻灯片显隐也主动请求出帧。
- 边缘按钮/动图控制条的悬停显隐直接 `markPresentRequested()`，不只排入画布 refresh。静态图与暂停动图的源纹理不变时，GPU 会跳过画布更新；首次显示不能依赖上一帧的 `uiVisible()`，移开也须呈现一帧擦除浮层。
- 主窗口消费操作指令时统一请求呈现，包含只改变EXIF等界面状态的动作。不能仅以图像纹理是否变化判断要不要绘制；TAB/I/滚轮中键显隐、面板滚动和画布缩放无需其它事件补刷，实际呈现仍等待当前显示器期限。
- 音乐的底部播放/进度条常驻，内嵌封面在频谱上方显示为缓慢旋转的圆形唱片，无封面时用同尺寸的模拟唱片；暂停冻结频谱与旋转。封面不是视频轨，只有视频画面的条带自动隐藏。播放器按钮、条带拖动与画面点击互斥，取消/失捕获时清除手势归属。
- 主画面 ESC 在全屏时先回到窗口模式，窗口模式下才退出软件；全屏幻灯片同时停止。Ctrl+W 保持直接退出。已聚焦工具窗口的 ESC 关闭行为保留；主画面忽略 ESC 自动重复消息，避免一次长按执行退出全屏后又退出软件。

主窗口与 ImGui 次级视口均使用 `DXGI_SWAP_EFFECT_FLIP_DISCARD` 双缓冲。次级视口通过 `CreateSwapChainForHwnd` 指定 `DXGI_SCALING_NONE`，旧帧以原像素大小贴齐客户区左上角，新增区域用主题背景色填充。原生工具窗仅在创建及主题实际变化时调用 `DwmSetWindowAttribute(DWMWA_USE_IMMERSIVE_DARK_MODE)`；`WM_ERASEBKGND` 仅在按当前主题首次预填充重定向背景及边框缩放期间（`WM_SIZING` 至 `WM_EXITSIZEMOVE`）用客户区主题色绘制，避免缩小时交换链下方短暂露出黑白色块，其余静止与普通交互期间直接返回 `1` 不做 GDI 擦除（避免与 DXGI 翻转模型争抢合成表面）。非客户区尺寸换算与 `imgui_impl_win32` 一致，仅在 PMv2 窗口使用 `AdjustWindowRectExForDpi`。尺寸变化和 `WM_PAINT` 请求重新呈现。用 `test_native_modal_windows.py --geometry-only` 检查黑帧和像素大小，用 `--resize-edges` 检查深浅主题的右侧和底部内边缘。

`FramePacer` 以纳秒期限跟随窗口所在显示器的实际刷新率，优先使用 DisplayConfig 有理数频率，保留 59.94/119.88Hz 精度；跨屏、显示模式/DPI变化时重新查询。60Hz约16.667ms，320Hz为3.125ms，不设固定60/120fps上限。高轮询鼠标可立即处理消息、合并操作，但不能绕过下一次绘制期限；所有 Present 调用（含resize）共用节拍。绘制超时立即继续，静止仍按需呈现，最小化保留100ms后台轮询。

`WM_ENTERSIZEMOVE` 启动单次高精度可等待计时器，线程池等待回调只向窗口投递唤醒消息，UI 线程仍经 `drawFrameIfDue()` 使用同一 `FramePacer` 推进绘制。尺寸消息可立即尝试出帧，未到期的最新尺寸由计时器补画；不用最短 10ms 的 `WM_TIMER` 限制高刷新率。`WM_EXITSIZEMOVE` 停止等待并请求最后一次呈现；暂停且尺寸不变时允许空闲等待。

## 多图对比

查看器右键菜单「多图对比」将当前图片作为第一格，再通过支持多选的 `IFileOpenDialog` 选择图片，最多四格。两张横向排列，三、四张使用 2×2 位置。右键菜单可添加、替换当前格、移除当前格或退出；鼠标悬停或点击格子会选中它。`ESC` 退出，`Ctrl+O` 追加图片，`Delete` 移除当前格。

比较模式使用独立图片路径槽，不更改普通目录、当前序号或 `curPar`。格子复用 `ImageDatabase` 缓存并异步轮询加载。每张图片独立适配自己的格子，共享相对适配倍率及旋转后图像空间的归一化中心。滚轮围绕光标位置同步缩放，左键拖动同步平移。点按当前格可选中它，删除操作要求保留至少两格。退出后直接呈现进入前仍持有的普通浏览视图。

动图和实况在比较时显示静态首帧，比较模式没有逐帧播放或单格旋转入口。内存压缩的巨幅位图按每格的可见区域提供纹理。常规位图超过设备纹理上限或无法创建 shader 画布时，格子会报告不可用。矢量图片使用已解码预览位图，不会随比较倍率重新光栅化。

## 设置与多语言

设置格式、2.0 导入和覆盖顺序见 [持久设置](architecture.md#持久设置)。

| 字段 | 语义 |
| --- | --- |
| `showNavigator` | 显示鸟瞰图，默认开启 |
| `enableZoomSmoothing` | 控制 200% 及以上的平滑插值，默认开启；低于 200% 强制平滑，100% 点对点 |
| `allowVideoHardwareDecode` | 允许优先硬解，失败仍回退软解，默认开启 |
| `reverseWasdPan` | 1 表示反转键盘平移，默认 0；越界值回落为 0 |

WASD 反向只改变键盘平移符号，不影响鼠标拖动；步幅和按旋转后尺寸夹取的规则保留。回归 `test_wasd_pan.py`。

看图窗口的 `↑`／`↓`、主键盘 `+` / `=` 所在键与 `-`、小键盘加减键以客户区中心逐级缩放。平移量随倍率成比例变化，固定窗口中心对应的图像位置。`[`／`]` 分别复用上一张／下一张操作，沿用当前排序、首尾规则和动图/实况切换逻辑。滚轮在图片上时以光标位置为锚点。

静态 JPEG、PNG、WebP，以及已有可更新 EXIF Orientation、且没有 irot/imir/clap 或附属图像的 HEIC/HEIF，查看器旋转只保留在视图状态；切图、打开另一张图片或退出时，若旋转尚未应用，会询问是否写入方向。“是”只更新方向元数据并原子替换文件，“否”放弃本次旋转后继续，“取消”留在当前图。动画、实况、HDR、含 HEIF 容器几何变换/附属图像、缺少可原位更新方向标签的 HEIF、其他格式以及无法安全改写的容器不进入此保存流程。PNG / WebP 静态图和符合条件的 HEIF 静态图解码时同样应用 EXIF 方向，保证重新打开后显示一致。

看图窗口 `F1` 打开设置中的帮助页，`F2` 与 `Ctrl+R` 一样重命名当前图片，`F3`／`F4` 无绑定；常规、文件关联和关于页仍从设置窗口的标签进入。固定快捷键复用现有操作队列，工具窗口显示时仍由主窗口输入屏蔽逻辑隔离，不增加可配置按键。回归 `test_viewer_shortcuts.py`、`test_wasd_pan.py` 与 `test_help_page.py`。

窄字符串使用 `UIStringId`，Win32 标题/菜单/消息框使用独立的 `UIStringWideId`。两套 ID 都显式固定，目录项通过枚举名关联翻译，因此可按功能调整目录顺序；相同数值在两套目录中不保证对应同一文案。新增文案时，在对应枚举中分配下一个 ID、更新 `Count`，并添加带枚举名的翻译项；删除文案时保留空白占位，不复用或改动已有 ID。调用点优先传具名枚举，保留的整数重载只用于动态 ID。

`getUIStringW()` 返回自带缓冲的 `UIStringWide`。需要跨语句保留文本时用 `.str()` 存 `std::wstring`；传给 `std::format` / `wstring_view` 等场合按接口显式 `.c_str()`。不能重新改成共用 thread_local 转换缓冲，否则同语句多次调用互相覆盖。

面板说明、批处理结果、应用内对话框和 Shell 关联类型名都使用具名资源；带参数的文案通过 `formatUIString()` / `formatUIStringW()` 格式化。`IFileDialog` 的筛选器使用 `COMDLG_FILTERSPEC`，不再自行维护旧式 NUL 缓冲。`UiHost` 在上下文创建和语言变化时重新注册 ImGui 默认菜单与停靠提示；交互项的 `###ID` 各语言保持一致。设置中切换语言会刷新已缓存的 EXIF 文本。

十一种语言的枚举、系统识别、显示名、设置选项和两张表的每列必须一致。已有编号 0–5 保持不变，6–10 依次为法语、德语、西班牙语、葡萄牙语、印地语；系统识别按 Windows 主语言 ID，涵盖相应地区变体。设置页的单选项按实际文字宽度换行，避免末尾语言被裁掉。ImGui 与主页/错误页的 `TextRenderer` 均补充 Nirmala UI / Mangal 天城文字体回退。

当前 ImGui 与 `TextRenderer` 主要按 Unicode 码点逐字绘制，未接入完整的复杂文字塑形与双向排版。印地语已验证文案、字体覆盖和界面交互，连字、元音重排与组合字簇断行尚未完整验收；字体有字形不能证明这些排版正确。后续若支持藏文或使用阿拉伯字母的维吾尔语，需要先补足对应的排版与编辑能力。

帮助页以 `\t` 分隔“操作/输入”，`|` 分隔替代输入，不能按自然语言空格或标点拆列；增改快捷键时核对查看器与播放器各自的输入处理。回归 `--lang-test`、`--exif-test`、`test_language_override.ps1`、`test_help_page.py`；帮助页回归默认覆盖全部十一种语言，可用 `--languages 6,7,8,9,10` 定向验证新增语言的深浅主题、滚动与窄窗口布局。

## 导航与缩略图

`NavigationOverlay` 提供鸟瞰与底部悬停预览带，自己命中、自己管理手势，不加入工具窗的 `anyWindowVisible()`。

- 鸟瞰使用当前已加载图缩小，不做文件 I/O；几何用 `zoomCur/slideCur` 和共享 `imageGeometry()`。
- 预览带展开区域与触发区域一致，鸟瞰区域豁免；当前图严格水平居中，两侧不足留空且不可点。滚轮每格移动一张（高精滚轮按 `WHEEL_DELTA` 累积，收起或顶到边界时清掉同方向残留余量）；滚轮/按钮/点击命中后拦截画布操作。
- `navigateImage` 是绝对位置，同 generation 覆盖合并，不按 slide 增量相加；动作带图像/目录版本，换图、旋转或改尺寸使旧坐标失效。
- 浮层按下后的移动/抬起由它收尾，出控件也不转交画布；失焦后吞掉残余抬起。开工具窗或切图 cancel 手势。
- 直接点缩略图使用 `direction=0`，不准备滑动动画；切换前停止旧媒体。鸟瞰的关闭按钮把 `showNavigator` 设为 false，不影响预览带。
- 幻灯片期间隐藏导航、EXIF、按钮、播放条、角标和加载提示，同时禁用对应命中；左右边缘换图保留。停止后恢复，临时显隐不落盘。

`ThumbnailService` 取图顺序为内存 → `JarkViewer.thumbnail` → Shell 仅查缓存 → Shell 正常提取 → 私有 `ImageDatabase` 本地解码。Shell 经系统 surrogate，禁止 `WTS_EXTRACTINPROC` 和直接加载 provider DLL。

持久缓存放在实际设置文件同目录，使用显式序列化、CRC、1000 槽索引与追加数据区；损坏只丢单条。按路径及原文件属性识别，已知覆盖/重命名调用 invalidate。LRU 按实际展示刷新，预取不刷热；命名互斥锁协调跨进程提交，generation/epoch 阻止清理前的旧任务回写。

缓存 I/O、Shell COM、本地解码分别由常驻 worker 承担，慢提取不阻塞缓存查询/清理；本地解码线程不碰查看器图像缓存/窗口状态。同步 Shell 调用不能强制中断，退出使用有界等待且 worker 只持有自身状态。

后台只产 CPU 位图，GPU 纹理在界面线程上传/释放。清缩略图仅释放浮层自己的槽（鸟瞰 5，预览带 16..79），不能用全局 `releaseTextures()` 使其它窗口纹理失效。回归 `--thumbnail-test`、`--shell-thumbnail` 和导航 GUI 测试。

## 编辑、批处理与保存

编码/编辑保存、打印预览另存、批处理和实况视频导出统一使用 `jarkUtils::writeFileAtomically`：在目标同目录独占临时文件，写完、刷盘、关闭成功后才替换。编码/写盘/锁定失败不能先截断原文件或报告成功。

`BatchProcessor` 解码复用工程内路由、编码用 OpenCV。覆盖输出不能覆盖同批其它输入，冲突加序号；批量重命名遇到其它输入则跳过，前缀不能携带目录。显式就地操作与普通覆盖分开处理，命令行任务失败返回 1。

批处理「转换格式」的「实况原视频 (MP4/MOV)」走 `BatchTask::ExportVideo`，沿用单张导出的 `VideoSource` 容器字节与原扩展名，不应用图像调整、旋转或质量参数。无视频的有效图片计入跳过，无法解码或写入失败计入失败；同批重名输出自动加序号，即使允许覆盖也保护所有输入及输入同名的现有 `.mov`/`.mp4` 侧车。任务沿用现有后台线程、进度与逐文件取消机制。无界面入口为 `--probe --batch <图片...> --export-video --out-dir <目录> --out <报告.txt>`。

16 位/浮点输入先 `convertMatToCV_8U()` 再 ICC 与白底合成，不能按 8 位解释高位深 alpha。缩放规则集中在 `scaledSize()`：默认缩小 AREA、放大 Lanczos；未指定输出扩展名时保持原格式。用 `--batch-test` 验证文件字节与已知像素。

批处理尺寸预览需要解码，走常驻后台线程；任务可能改写源文件，完成后清预览路径缓存。关闭重开活跃批处理只恢复显示，不清 worker 正在写的结果；停止/析构顺序见 [生命周期边界](architecture.md#生命周期边界)。

`ImageAnnotator` 是独立标注模型，`EditorWindow` 负责交互。编辑画布固定适应窗口，命中先按比例映射到图像，空白处不创建标注。透明棋盘纹理在本帧 `fitScale_` 算出后重建；文字工具点锚定，光标/预览不能依赖拖动状态。PNG 保留 alpha，JPEG 铺白；覆盖后通知主窗口作废图像缓存。

编辑侧栏标签放控件左边，色块按可用宽度分配，保存/复制提示画浮层，不额外挤占布局导致滚动条闪现。工具栏窄窗口换行；增加侧栏内容时同步检查高度。回归 `--annotate`、`test_editor_text.ps1`。

编辑侧栏输出区提供 JPEG 质量 1–100，默认 95，同一进程重开编辑器时沿用；另存为和覆盖原图均传给 `encodeAnnotatedImage()`，其它格式忽略此值。保存始终重新编码，不保证与原图字节大小一致。侧栏内容超出高度时滚动，保存按钮必须仍可到达。批处理转换到 JPEG/WebP、或缩放任务选择了 JPEG/WebP 输入时，显示对应质量滑块，沿用 `BatchOptions::jpegQuality`（默认 92）；执行前复制选项给工作线程，不改持久设置格式。回归 `tools/test_jpeg_quality.py`，检查实际保存文件的 JPEG 量化表、体积和 PNG 像素，以及最小窗口布局。

重命名由主窗口完成改盘和当前列表项的路径替换，不改变序号、邻图关系、缩放、平移、旋转或播放状态；重开目录、更改排序方式才重新排序。`ImageAssetCache::renameKey()` 迁移缓存键并保留像素与 LRU；加载中的图只更改 `pendingLoadPath_` 并异步请求新路径，不能将上一张画面或渐进预览放入新键。失败不改列表、缓存或视图。缩略图只使旧/新路径失效；目录版本更新，但同一张已加载图不递增图像版本。`NavigationOverlay::setDirectory()` 沿用纹理，鸟瞰按图像版本/几何、预览带按路径/缩略图版本更新，不能因一张改名重传整条带。回归 `--cache-test`、`test_rename_order.py` 和导航回归。

复制/移动重名让到 `名 (2).ext`，不覆盖，跨盘移动先复制成功再删除源文件。新增菜单加速键不可与现有项冲突，Win32 文案使用宽表；外部编辑器的图片参数整体加引号并检查 ShellExecute 结果。

「设置为背景」包含桌面与锁屏两项，主页、加载中、解码失败或任务运行中置灰。`BackgroundService` 由查看器持有 `jthread`，独立重新解码原文件，取静态图/动图首帧，归一化位深、内嵌 ICC 转 sRGB、透明合成白底，追加当前旋转并用原子写入保存 PNG；不使用屏幕截图、显示器 ICC、缩放裁剪或渐进预览。文件放在 `%LOCALAPPDATA%/JarkViewer/Backgrounds`，使用唯一名称，避免锁屏复用同名文件的缓存。桌面经 `IDesktopWallpaper::SetWallpaper(nullptr, ...)` 设置所有显示器，保留现有适应方式；锁屏在 MTA 后台线程经 WinRT `LockScreen::SetImageFileAsync` 设置，不绕过系统策略。失败清除本次输出，UI 显示错误码；成功浮层短暂提示。完成结果在看图主窗口获得焦点且工具窗口已关闭后呈现，避免对禁用的 owner 弹出错误框或抢前台。退出/播放器交接前请求停止、回收任务；已进入系统异步调用后等待完成，不允许后台引用已销毁的窗口。

## 关于页检查更新

`SettingWindow::drawUpdateSection()` 只在点击时调用 `UpdateService::start()`，显示检查中、新版、同版、本地领先、失败和取消状态，多语言文字追加在窄字符串表尾部。关闭/重开设置保留本进程内结果，不写设置。检查中禁用重复请求，可取消；结果列出最新正式版、UTC 发布日期和实际连接来源。发布页按钮通过浏览器打开本次结果对应的官方 Release 页面；失败时仍可打开固定的 latest 页面，ShellExecute 失败显示提示。

后台使用 Windows SDK 的 WinHTTP 异步 HTTPS 和 Windows.Data.Json。依次请求 GitHub `releases/latest`、`https://gh-proxy.com/https://api.github.com/repos/jark006/JarkViewer/releases/latest`、`https://gh-proxy.org/https://api.github.com/repos/jark006/JarkViewer/releases/latest`。连接错误、超时、非 200 和无效元数据均进入下一来源，成功后停止；默认系统代理与证书校验保持启用，不带访问令牌，不保存 cookie，不自动跟随重定向。每来源整体上限 10 秒（阶段超时可提前结束），UTF-8 响应最多 1 MiB；失败悬停提示保留逐来源类别与 WinHTTP/HTTP 错误码。

版本比较以主程序常量 `appVersionCode`（主版本×10000 + 次版本×100 + 修订版本）为准。远端 `tag_name` 去掉可选的 v/V 首字符后，取开头连续的 `0-9`/`.` 前缀（可兼容 `Alpha`、`-beta` 等说明后缀）；该前缀须为 2–3 段数字（主.次[.修订]，次版本与修订均小于 100），解析为同一编码后与本地 `appVersionCode` 比较；本地 `appVersion` 字符串仅用于界面显示，不参与解析或比较。预发布、草稿、无数字前缀标签、类型/日期/UTF-8 异常都不算成功。远端 URL 必须等于本仓库与该数字标签对应的 HTTPS 官方发布页。此阶段只检查元数据并打开浏览器，主程序下载/替换与缩略图扩展升级留待后续。

回归入口见 [验证指南](testing.md)。`JARKVIEWER_UPDATE_TEST_DIR` 仅当它指向系统 TEMP 子目录、且与当前 exe 的规范化所在目录相同才启用。测试端点文件每行只能是 IPv4 回环 HTTP 地址；测试记录控件屏幕坐标与实际状态，并将浏览器操作记入文件。正常程序目录忽略该覆盖。

## 打印预览

`ImageAdjust` 为打印、编辑和批量共用的就地图像调整。打印预览基于 `sourceImage_` 的副本，即使小图不用缩放也 clone，不能让预览反复修改源图。对比度计算在 pow 前夹值，避免负底数产生 NaN；关闭窗口即记住参数，不要求先打印。

- `toBitmap()` 的负 `biHeight` 表示从上到下，按源 `ptr(y)` 正序复制；24bpp 行距按 4 字节对齐，支持非连续 ROI。
- 黑白抖动先缩到实际 framebuffer 物理像素尺寸，再调整/抖动并 1:1 最近邻显示，随后恢复线性采样。原点与居中偏移也对齐物理像素，resize 作废预览缓存。
- 打印按打印机分辨率处理，另存按源尺寸处理，不能把显示预览拿去替代两者。
- 亮度/对比度悬停滚轮每格 ±1、范围 0–200。两个滑块分别累积高精度余量，离开/拖动/编辑时清余量，边界不积压反向响应；滚轮归属阻止窗口同时滚动。

回归 `--print-test` 与 `test_print_preview.py`（滚轮可加 `--wheel-only`）。自动验证覆盖预览与保存链路，不向真实打印机提交作业。

语言字段保持设置结构的 uint32_t 布局；设置加载及命令行临时覆盖后、设置页切换语言后通过 setCurrentLanguage 发布独立的 atomic<Language> 快照，后台本地化只读取快照，避免与设置结构读写竞争。语言自检同时恢复设置字段与运行时快照，并覆盖并发发布/读取。本地 ImGui 关闭按钮的红色背景与白色叉号均通过 GetColorU32 应用 style.Alpha。
