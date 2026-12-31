# 架构导航

[文档导航](README.md)

JarkViewer 是 Windows 10/11 x64 原生应用，使用 C++23、Win32、Direct3D 11、OpenCV 与 Dear ImGui。主程序静态链接；可选的 `JarkThumbnailProvider.dll` 提供资源管理器缩略图。

## 入口与主路径

`JarkViewer/src/main.cpp` 的 `wWinMain` 初始化 COM / Exiv2，解析命令行；`--probe` 进入 `DecodeProbe`，正常启动按 `jark::isPlayerFile()` 二选一构造查看器或播放器窗口。两种窗口在同一个进程里，通过 `takeHandoffPath()` 交接文件、销毁当前窗口并重新构造另一种窗口。

| 场景 | 主路径 | 详细说明 |
| --- | --- | --- |
| 看图 | 目录列表 → 异步 `ImageAssetCache` → `ImageDatabase` → `ImageAsset` → GPU 源纹理 / 缩放合成 → D3D11 | [图像链路](image-pipeline.md) |
| 多图对比 | 独立路径槽 → 共用 `ImageDatabase` / `ImageAssetCache` → 每槽 GPU 画布 → viewport 网格绘制 → D3D11 | [多图对比](ui.md#多图对比) |
| 独立音视频 | `MappedFileReader` → `VideoPlayback` → `MediaPlayer` → 两路解码 / XAudio2 → 适应窗口绘制 | [媒体播放](media-playback.md) |
| 实况照片 | 图片解码得到静态图和 `VideoSource` → 查看器播放一次 → 回到静态图 | [图像链路](image-pipeline.md#实况照片) |
| 应用内弹窗 / 模态工具窗口 | `DrawUi()` → `DialogService` 或 `UiHost::beginModalWindow()` → ImGui Popup / Win32 独立 HWND，与主窗口共用界面线程 | [界面与交互](ui.md) |
| 无界面验证 | `--probe` → `DecodeProbe.cpp` 中的对应自检 | [验证指南](testing.md) |

查看器输入转换为 `ActionENUM` 放入 `OperateQueue`，`DrawScene()` 消费操作并更新视图。`CanvasRenderer` 提供共享几何及 CPU 兼容路径，`GpuCanvasRenderer` 在源内容变化时上传位图，由 GPU 完成采样、旋转和棋盘背景合成；`PresentFrame()` 叠加 ImGui 后呈现。硬解视频通过持有帧引用的 `VideoFrame` 交付同设备纹理，不在正常显示路径回读 CPU。

设备创建依次尝试硬件 D3D11 与 WARP；软件适配器默认选择 CPU 画布，D3D11/WARP 负责最终呈现及 ImGui。软解视频按显示矩形预采样，解码帧保持原始尺寸；软件设备不创建 D3D11VA 上下文，临时模拟参数不写入设置。验证与参数见 [无图形硬件模拟](testing.md#无图形硬件模拟)。

`D3D11App` 分开输入消息处理与绘制：`FramePacer` 按当前显示器的纳秒周期管理期限，鼠标消息立即消费，未到期限不重绘。动画/播放返回0表示跟随显示节拍；非0仅控制没有变化时的业务轮询，不能作为固定帧率上限。刷新率查询失败时不假定60Hz，实际帧率受硬件、内容与输入频率影响。

多图对比是同一查看器窗口中的临时模式，不重建普通浏览的 `curPar` 或目录列表。最多四个路径槽各自持有缓存 `ImageAsset`，D3D11App 为每个槽保留独立 `GpuCanvasRenderer`，用不同 viewport 顺序绘入同一 backbuffer。进入时释放普通画布的 GPU 源纹理，避免当前大图在对比渲染器中重复占用显存；退出时清空各比较槽的源纹理，普通视图按需重新上传。两张图横向各占一格，三至四张按 2×2 网格占位。`comparisonLayout()` 与 `comparisonViewState()` 集中布局和视图几何，`--compare-test` 覆盖格子、旋转尺寸、相对适配倍率与归一化中心。比较状态共享倍率和旋转后图像空间的中心点，每格根据自己的适配比例算出 `ViewState`。退出时重新呈现未更改的普通视图。

每格复用现有 GPU SDR / HDR shader 与色彩处理数据。内存压缩的巨幅位图按格子的视口从显示层级裁剪或还原原尺寸像素。比较模式要求可初始化独立 shader 画布；初始化失败或常规位图超出设备纹理限制时显示说明，普通查看器仍沿用现有 CPU 兼容路径。动图和实况固定显示静态首帧；比较模式不提供逐帧播放、单格旋转和矢量图按倍率重新光栅化。

## 模块定位

自有实现主要在 `JarkViewer/include` 与 `JarkViewer/src`，VS 筛选器按模块组织。定位代码先使用现有 CodeGraph 索引，再查下面的入口。

| 职责 | 入口文件或符号 |
| --- | --- |
| 看图状态、目录列表、切图、操作队列 | `main.cpp` / `JarkViewerApp` |
| Win32 消息、D3D 设备、窗口几何 | `D3D11App.{h,cpp}` |
| 设置持久化、2.0 配置导入 | `SettingsStore.{h,cpp}` |
| ImGui、DPI、主题、IME、纹理池 | `UiHost.{h,cpp}` |
| 格式嗅探、解码、EXIF、缓存 | `FormatSniffer`、`ImageDatabase`、`ImageAssetCache.h` |
| 画布、重采样、SVG、ICC | `GpuCanvasRenderer`、`CanvasRenderer`、`ImageResampler`、`VectorImage`、`SVGPreprocessor`、`ColorManager` |
| 鸟瞰、预览带、缩略图缓存 | `NavigationOverlay`、`ThumbnailService` |
| 媒体链路 | `VideoPlayerApp`、`VideoPlayback`、`MediaPlayer`、`MediaDecoder`、`AudioOutput`、`AudioSpectrumAnalyzer` |
| 打印、编辑、批处理 | `PrintWindow`、`EditorWindow`、`BatchWindow`、`BatchProcessor`、`ImageAdjust`、`ImageAnnotator` |
| 设置、重命名、关联 | `SettingWindow`、`RenameWindow`、`FileAssociationManager`、`ThumbnailRegistrar` |
| 手动检查正式版更新、连接回退 | `UpdateService`、`SettingWindow::drawUpdateSection()` |
| 多语言、占位画面、图内文字、元数据 | `Localization`、`stringRes`、`InfoScreen`、`TextRenderer`、`exifParse`、`AiPrompt` |
| Win32/文件/剪贴板/日志工具、公共状态 | `jarkUtils.{h,cpp}` |
| Shell 缩略图处理器 | `JarkThumbnailProvider` 工程 |

## 生命周期边界

- 首图在 `OnWindowCreated()` 中提前派发，让后台解码与 D3D 初始化重叠；`initOpenFile()` 用 `startupFilePrepared_` 跳过重复扫描。重扫会 `imgDB.clear()`，使在途加载失效。
- UI 线程负责窗口状态和 GPU 上传/释放，后台工作只交付数据；不要在绘制、命中测试或尺寸预览里同步解码大图。
- 移窗/改尺寸模态循环的线程池等待回调只投递消息，不调用 D3D 或 ImGui。结束拖动、销毁窗口与析构均停止等待、取消计时器并回收在途回调，完成之后才销毁 HWND 和设备，防止旧回调访问释放后的窗口对象。
- 视频解码可交付同设备 GPU 帧引用，帧队列有背压，引用必须覆盖呈现使用期；共用 D3D11 immediate context 开启多线程保护。关闭时先回收解码线程、清帧引用，再销毁渲染器和设备，不能复用跨窗口裸纹理。
- 原生生命周期回归在实际 Release 的隔离进程中检查 Win32 契约；`JARKVIEWER_D3D_DEBUG=1` 临时开启 D3D11 调试层及 corruption/error 断点，辅助检查 GPU 交付与窗口重建，不改变正常设置或代替数据竞态插桩。
- `ImageDatabase` 析构须在派生类成员销毁前停止缓存预读线程。停止标记在 `preload_mutex` 内设置，再 notify / join，避免检查 predicate 与入睡之间漏通知。
- 批处理和尺寸预览使用可回收的 `jthread`，查看器析构先 `BatchWindow::shutdown()`。TLS 中的 `ImageDatabase(false)` 不启动预读线程，避免在 Windows loader lock 下析构时 join 子线程而死锁。
- 设置背景由查看器持有的 `BackgroundService` 在独立 MTA 线程解码/写入/调用系统接口，只交付结果，不持有 HWND 或 UI 图像。析构先 request_stop/join，准备阶段取消则不应用；已经进入系统调用则等待完成后退出。
- `UpdateService` 跨查看器/播放器窗口交接保留状态，工作线程只发布数据，不持有 HWND 或 ImGui 对象。关闭设置不取消检查，取消按钮只发停止请求；WinHTTP 异步请求关闭后等最后一个 `HANDLE_CLOSING` 回调再释放请求状态与读缓冲区。`wWinMain` 结束窗口循环后、COM 反初始化前显式 shutdown/join，不能把活跃线程留到静态析构阶段。
- 同进程换窗口前必须真正销毁旧 HWND：单独投递 `WM_DESTROY` 不会销毁窗口。`OnDestroy()` 防重入，并在窗口仍存活时先 `UiHost::shutdown()`，再 `DestroyWindow()`；否则后续消息可能调用已析构对象。
- 正常关闭与音视频窗口交接先经过 `WM_CLOSE` / `OnRequestClose()`，由当前查看器完成待处理的用户决策后才销毁 HWND；不要从操作队列直接投递 `WM_DESTROY` 绕过关闭守卫。
- `UiHost::init()` 接管新窗口前完整 shutdown / 重建；不能靠 HWND 或设备指针相等认定可复用，系统可能复用地址和句柄。

## 持久设置

`SettingParameter` 是运行时模型。`SettingsStore` 使用已内置的 TinyXML2 在程序同目录读写 `JarkViewer.db`，内容为 UTF-8 XML。当前根元素为 `<JarkViewerSettings version="1">`，窗口几何保存在 `window`，其余选项是具名元素的 `value` 属性。新增字段登记到 `visitPreferences()` 并提供默认值。当前版本读取缺失字段时使用默认值，保存时保留未知节点。

按内容识别正式 2.0 的配置（4096 字节、`JarkViewerSetting` 文件头）和当前 XML。导入时把 `hideNavigator`、`disableZoomSmoothing`、`disableVideoHardwareDecode` 转成对应正向值。首次正常退出时用 XML 原子替换同一个 `JarkViewer.db`。保存失败保留原文件，下次可重试。较早的 AppData 配置不参与导入。损坏或版本未知的文件原样保留，当前进程使用默认设置。

`loadSettings()` 整体赋值，命令行/环境变量临时覆盖要在读盘后应用。`--lang` 经 `pendingLanguageOverride` 传递，保存时用原语言写入，临时覆盖不落盘。

查看器与播放器共用 `rect` / `showCmd` / `monitorDevice`，窗口几何互相继承。全屏退出保存进入全屏前的 `WINDOWPLACEMENT`，包含最大化状态；不能保存无边框满屏矩形，也不能简单跳过保存而丢掉进全屏前的调整。

## 共享实现与依赖边界

设置、编辑、批处理和打印窗口的主要实现已从头文件迁至同名 cpp；单例接口与 UI 线程归属保持不变。查看器与 Shell 共用格式嗅探、PCX 及已有图像容器模块，Shell 仍施加自己的像素/解码预算，不读取主窗口设置或缓存。

第三方链接集中在 dependencies.props，源码/版本锁定与构建参数见构建文档；源码、头文件和静态库必须同轮验证。缓存淘汰把最后引用移出锁区后释放，窗口交接与后台停止顺序仍遵守上方生命周期边界。
