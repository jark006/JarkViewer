# 图像链路

[文档导航](README.md) · [架构导航](architecture.md) · [验证指南](testing.md)

## 解码与失败语义

入口为 `ImageDatabase::loader()` → `myLoader()` → `FormatSniffer` / `decodeByFormat()`。通常按文件头识别真实格式，失败后用扩展名路由，再走 OpenCV / WIC 通用兜底。RAW、视频、LIVP、LEP、TGA 等扩展名包含额外语义，由 `isExtensionAuthoritative()` 决定优先级，不能简单改成所有格式都只信魔数。

显式打开的可读文件先进入内容解码，不能因后缀未收录而提前向缓存写入“不支持”占位。目录自动枚举仍使用支持扩展名清单；NEFX 已按真实样本的 TIFF 容器加入清单、格式映射与缩略图关联白名单，沿用 TIFF 的解码及 EXIF 方向处理。Shell 的普通 TIFF WIC 回退在格式转换后按方向标记翻转/旋转，再复制最终 BGRA；WIC 组合变换的顺序为先翻转后旋转。

- PSD/PSB 优先共用 `PsdDecoder`，从映射字节读取兼容性合成图；PSB 的图层区长度为 64 位、RLE 行长度为 32 位。支持 8/16 位 RGB、灰度、CMYK 与 Raw/RLE/ZIP/ZIP prediction。CMYK 反相墨量先还原，再用内嵌 ICC 转 sRGB（无有效 ICC 时用算术转换），输出附 sRGB profile，避免显示/批处理再次套用 CMYK 标签。
- 图像资源 1057（Version Info）的 `hasRealMergedData=false` 表示文件尾部只是占位，不能当作成功的白图；此时按从底到顶的记录顺序合成普通 8/16 位 RGB 图层，处理隐藏、偏移/画布裁剪、独立透明通道、图层 opacity 和 fill opacity。图层像素是直通 alpha，不进行合成图的白底消光还原；正的额外通道也不能误作透明度。16 位信息可在 `Lr16` 附加块中。组、有效蒙版、调整层、图层效果、剪贴和特殊混合模式暂不重建，返回失败，需保存兼容性合成图。不能仅凭全白像素猜测合成图缺失。
- 8/16 位解码失败后不再回退读取占位合成图。其它位深的旧 RGB PSD 仍保留 psd_sdk → stb 兜底；顺序不能反，否则部分 16 位 RLE 图会静默全透明。缩略图工程使用同一解码器。
- ICO/CUR 按目录横向展示多尺寸图像；CUR 的热点字段不作为 DIB 位深。ANI 解析 RIFF/ACON 的 `anih`、`LIST/fram`、`seq `、`rate`，每帧选最大尺寸，按 1/60 秒单位换算时长并保持序列中的重复帧；不支持 AF_ICON 未设置的裸位图 ANI。ICNS 横向展示 PNG/JPEG 2000、旧式 32 位 RGB（原始/RLE）与 1 位黑白图标，应用独立透明掩码；旧式 4/8 位索引图标与嵌套外观暂不支持。缩略图 DLL 选取 ICNS 最大尺寸，ICO/CUR/ANI 由 Windows Shell 处理。查看器预览带需要本地兜底时使用查看器自身解码，ANI 取序列首帧。容器长度/索引越界与损坏 RLE 返回失败。
- EXIF 后处理统一由 `applyExifInfo()` 按 `ExifPolicy` 执行，避免在各格式分支重复旋转/补元数据。
- 解码入口兜住 C++ 异常并返回失败结果，不能让异常越过后台线程入口终止进程。短文件名和无扩展名也能按内容解码。
- 解码失败保持 `primaryFrame` 为空，以 `PlaceholderKind` 区分 UnsupportedFormat / DecodeFailed / FileMissing；不能把提示图当作成功解码的像素交给批处理。
- `InfoScreen` 在界面层按语言、主题、DPI 和尺寸生成主页/失败画面；悬停仅改变内容时不重置视图。主页按钮命中使用与绘制一致的布局和逆变换。

新增格式需同时核对 `supportExt` / `supportRaw`、`FormatSniffer` 的嗅探与扩展名映射、解码分支、EXIF/方向、设置页关联列表和两份 README。查看器与缩略图工程有同源的嗅探/SVG 预处理实现，改动时检查两边，不能只修一份。

### 绘画、纹理与压缩矢量图

`AdditionalImageFormats`、`XcfDecoder`、`AsepriteDecoder`、`TextureContainers` 由两个工程编译同一份源码；按公开的 GNOME XCF、Aseprite、Khronos KTX 1 和 Valve VTF 规格实现，不依赖外部转换程序。

- gzip 解压上限 64 MiB，验证流结束和校验和，仅允许内层 SVG / WMF / EMF。SVGZ 使用已有 SVG 预处理与动态矢量渲染。
- KRA / ORA 验证 ZIP 中的 `mimetype`，从中央目录读取唯一的 `mergedimage.png`，支持 stored / deflate 与 ZIP64，校验 CRC；不向磁盘解包。合成图缺失、重复或损坏时直接失败，不能继续经 ZIP→LIVP 选中图层中的其它 JPEG，也不能把小缩略图交给编辑/批处理当原图。
- XCF 支持 v0–3、v7–13；高位深要求稳定的 v12+ 大端像素，不猜开发版端序。处理 64×64 分块、Raw/RLE/zlib、整数/浮点、灰度/索引色、空图层、隐藏/偏移/opacity、图层及组蒙版、常用 RGB 混合和明确的 RGB 合成空间。LAB/LCh、浮动选区、带 opacity/蒙版的穿透组及新版本非破坏滤镜拒绝解码，不能简化成 Normal。源 ICC 随输出附带；线性样本先转换到显示编码。
- Aseprite 完整解码动画帧与时长，关联 cel 共享原始像素，索引色在每帧使用当前调色板。支持组隔离合成、z-index、19 种混合模式和内嵌 tileset/tilemap；不存在的外部资源和未实现的精确 cel 变换拒绝解码。Shell 只输出首帧，但仍验证后续帧容器。
- KTX 1 / VTF 包装最高分辨率图层为内存 DDS，复用 DirectXTex。KTX 支持常用字节/16 位/浮点像素与 BC1–BC7、2D 和 cubemap；VTF 7.0–7.5 支持常用像素与 DXT、帧数组和 cubemap。KTX2、ETC/EAC/ASTC、KTX 数组和体纹理不宣称支持。KTX 1 的 RGB BC1 包装时标记为不透明，两个 DDS 解码入口通过 BGRX 将三色块中索引 3 的像素显示为不透明黑色；RGBA BC1 保留单比特透明度。sRGB 输入转换到 BGRA8 sRGB，保持显示编码数值，不能用线性 UNORM 目标导致中灰变暗。BC6H 先解压为浮点再转换 BGRA8，不能直接要求浮点块解压为 BGRA8；HDR 沿用 DDS 的 SDR 转换，不增加曝光调节。
- WMF / EMF 保留矢量记录，由 `VectorImage` 复用全幅和旋转后的可视区域高清渲染。原生 GDI 使用系统字体和不透明白底；拒绝尚未实现的 EMF+，避免显示空白。记录字节计入缓存预算，GDI 对象均有析构回收。首次光栅长边不超过 1024，全幅和高清块的上限沿用 SVG。

专项回归：`python -I tools/test_additional_formats.py`。生成像素参考，核对完整动画、DLL 首帧、探针与批量 PNG 导出，并验证损坏流、错误扩展名和无扩展名。独立测试桥接器用当前 MSVC 编译同一套解码源，所有产物在 TEMP。

## 渐进加载与动图

### 解码前预算与巨幅透明图

`ImageDecodeScope` 在 `loader()` / `myLoader()` 覆盖解码和后处理，同线程嵌套共用预留。主程序默认预算为物理内存的 50%（最低 512 MiB）；启动前的 `JARKVIEWER_DECODE_BUDGET_MIB` 可用 512–1048576 MiB 覆盖，不写入设置。按累计输出像素字节的两倍加 64 MiB 预留估算解码及必要副本，超过预算或剩余提交额度明显不足时提前失败。它不是第三方内部所有分配的硬限额；缓存预算仍单独约束发布后的常驻资产。

OpenCV 恢复宽高 1 Mi、总像素 16 Gi 的有限上限，线程独立的 `JarkDecodeLimits` 在七个 `readHeader` / `calcType` 后、输出分配前检查实际位深、通道和累计字节，覆盖单图、多页、动图和 ImageCollection。环境配置只能进一步收紧全局上限，不在解码之间修改进程环境。JXL 静态图同步采用有限尺寸上限和实际输出字节预算，WIC / stb 兜底同样预检；各格式已有更严格的内部边界继续有效。大于 256 MiB 的预留任务在后台串行进入，预留保持到显示层级和压缩处理结束，不能在 UI 或持有缓存锁时等待。

Shell 的 OpenCV 入口使用独立的 128 Mi 像素 / 512 MiB 输出限额及 1088 MiB 峰值估算，不读取主程序覆盖。缩略图失败不限制主动打开原图；优先复用内嵌预览或已解码的显示层级。

`resizeStraightAlphaArea()` 直接累计直通 BGRA 的 alpha 加权面积，输出仍为 8 位直通 alpha。整数面积坐标覆盖非整除尺寸和非连续 ROI，既不复制源裁剪块，也不创建整幅浮点预乘副本。CPU 缩小及 `CV_8UC4` 显示层级共用此实现；放大继续只转换可视裁剪块，浮点 HDR 仍使用已有预乘链路。显示层级额外像素约为原图的 1/15。首次解码仍交付完整像素，按格式流式输出与随机区域解码属于后续工作。

当前图经 `requestCurrentImage()` 非阻塞查缓存，未命中时由主循环 `updatePendingLoad()` 轮询，完成后 `adoptCurrentImage()` 接管。新加“载入当前图”路径也走该入口，不直接用阻塞的 `getSafePtr()`。

启动/主页可先显示缩略预览，切图等待时保留上一张；`pendingLoad_` 期间持续出帧以更新加载提示，超时才走现有等待兜底。判断缓存命中必须在 move `loadedAsset` 之前记录，否则会错误禁掉切图动画。

动图剩余帧时间用微秒累计，欠帧时循环推进并保留余量；起播、暂停恢复、切图经 `animClockArmed` 重置计时起点。整毫秒截断或每帧清余量会累积成慢放，加载/暂停耗时也不能算进首帧。

## 图像缓存

`ImageAssetCache.h` 是 `ImageDatabase` 的基类，键为路径、值为 `ImageAsset`，带后台预读。预算约束的是缓存估算值，不是进程工作集的绝对硬上限：

| 规则 | 原因 |
| --- | --- |
| 条数上限默认 10，字节预算为物理内存的 50%，最低 512 MiB | 小图控制条目，大图控制像素内存；主页占位也占一条 |
| 最少保留 2 条，即使暂时超预算 | 保留常用的当前/上一张，避免来回翻页反复解码 |
| LRU 淘汰跳过外部仍持有的 `shared_ptr` 条目 | 踢掉也不能释放内存，只会损失命中 |
| 一圈都不能回收时停止 | 不空转，不强制破坏外部持有者 |
| 当前图大于预算一半时跳过相邻预取 | 避免大图预取导致内存再翻倍 |

`ImageAsset::memoryBytes()` 按像素 `data` 指针去重，避免 `primaryFrame` 与 `frames[0]` 的浅拷贝重复计数；lunasvg 文档内存不在该估算中。`eraseLocked()` 统一记录条数/字节两条路径的淘汰，`stats()` 与 EXIF 面板用于诊断。

改名通过 `renameKey()` 只迁移索引，不重解码或丢弃邻图；若条目已淘汰，可重新纳入界面仍持有的真图。旧路径和新目标路径的在途/排队请求同时失效，其它路径保留。每次预读请求有独立编号，worker 在取任务和发布结果时均核对 `preload_pending` 的编号；旧任务收尾不能删除同路径的新请求，`clear()` 后同路径重请求同样适用。锁顺序统一为预读锁 → 缓存锁。`--cache-test` 用条件变量固定任务次序，覆盖迟到结果、同路径重请求和 LRU/字节计量。

停止预读与派生类析构顺序见 [生命周期边界](architecture.md#生命周期边界)。回归使用 `--cache-test` 与实机 `test_cache_budget.ps1`，不能仅看缓存条数断言进程内存已收敛。

## GPU 画布、几何与采样

`GpuCanvasRenderer` 根据 `ViewState` 在 GPU 上缩放、旋转并合成 BGRA 源纹理，源内容不变时复用纹理，不因平移/缩放重复上传整窗画布。`CanvasRenderer` 保留 CPU 兼容路径；`imageGeometry()` 是主画布与鸟瞰共享的旋转/定位/可见区域计算，`navigationSlide()` 负责归一化图像点到平移量的换算。

两类尺寸必须分开：几何使用名义尺寸 `curPar.width/height`，采样使用实际位图分辨率与 `srcScaleX/Y`。SVG 位图会随倍率改变，不能用 `srcImg.cols/rows` 替代几何尺寸，也不能仅用 `zoomInvert` 直接算位图坐标。

名义倍率小于 100% 时始终抗锯齿：源纹理生成低通 mip 金字塔，再用三线性采样，使大幅缩小时的滤波范围随倍率变化。100% 保持像素对齐；超过 100% 且低于 200% 时强制平滑，200% 及以上才由 `enableZoomSmoothing` 决定。平滑的静态图用 GPU Lanczos2，视频用线性滤波，关闭平滑则用最近邻。阈值统一由 `useSmoothSampling()` 判断，GPU、CPU 回退、超大图与播放器共用。规则也适用于动图和实况显示，不再等静止后才改善画质。透明图先预乘 alpha 再生成 mip/滤波，最后合成到屏幕空间的棋盘格，避免透明像素的隐藏 RGB 形成彩边；CPU 解码/编辑数据仍保持直通 alpha。

缓存命中的切图过渡使用新旧两张屏幕尺寸的 GPU 快照，180ms 缓动并做轻量运动模糊；上下/左右、双方向与连续切图均在主循环异步推进，不阻塞消息处理。resize、其它视图操作和 CPU 兼容路径取消过渡并恢复当前图；缓存未命中或快照创建失败直接切图。快照不含 ImGui，结束立即释放；`test_gpu_rendering.py` 验证两轴双方向的中间画面、落位和 resize。

开启旋转动画时同样在 GPU 上用 180ms 角度/中心插值，连续旋转从当前角度接续；棋盘保持屏幕坐标，结束恢复精确的 90°/100% 采样。主循环继续处理消息，resize、其它视图操作和关闭动画会立即进入终态。CPU 旋转画布只在 GPU 不可用时兜底。

超出设备纹理尺寸/资源能力时使用 CPU 兼容路径；`ImageResampler` 对需要平滑的可视区域加 25% 余量生成块，放大用 Lanczos4，缩小用 `INTER_AREA`。已重采样到屏幕密度的块只做 1:1 采样，避免再次固定 2×2 平均而模糊。

长边超过 16384 的静态图在解码和 ICC 处理后、发布缓存前生成长边约为原图 1/4、1/16 等比例的面积平均显示层级，额外像素约为原图的 1/15。GPU 选取仍有足够采样密度的层级，仅上传可见区域及 25% 余量。覆盖当前视野时复用纹理，由 GPU 完成缩放、旋转和 mip 滤波。CPU/WARP 画布使用相同的层级选择和原图几何。

边长超过 16384 且不少于 64 Mi 像素的 8 位 BGR 静态图，在显示层级准备后尝试使用 Snappy 无损压缩。瓦片为 256×256 像素，右侧和底部按实际尺寸保存，每 16 块共用一次内存分配。先抽样估算收益，压缩完成后按实际字节再核对一次，两次都需低于原位图字节数的 72%。纹理尺寸内的图像、动画、透明或 HDR 图像、矢量图与收益不足的图像使用常规位图缓存。

压缩瓦片与显示层级常驻内存。视口需要原尺寸像素时，GPU 路径只还原当前裁剪区，软件画布从同一批瓦片取样后执行原有的缩放滤波。总缓存预算计入压缩数据、显示层级和每张图最多 64 MiB 的已解压瓦片。编辑、打印和复制需要连续位图时从内存后台还原完整像素，重新交给原有工具。批处理继续通过 `myLoader()` 单独解码。首次打开仍完整解码，峰值取决于格式解码器以及短时并存的像素和压缩缓冲。

- 块走 `sourceLeft/Top/Width/Height` 与 `sourcePreRotated` 通道，按屏幕对齐以 1:1 采样。旋转 1 是逆时针 90°，须与原采样路径一致。
- 缓存键包含 `sourceToken`、源图信息与完整视图；只用位图裸指针会因释放后地址复用而误用上一张的块。
- 放大前先裁出所需源区域，边缘保留采样余量，再 `warpAffine`。OpenCV 非最近邻仿射内部的 remap 对尺寸有 `< SHRT_MAX` 限制，整幅超宽图直接输入会抛异常。
- 捕获 `cv::Exception`，不因增强画质功能退出程序。`--resample-test` 覆盖 33000×40 的超宽图与逐像素对齐，`test_gpu_rendering.py` 验证实际窗口缩小抗锯齿、放大设置、100%、透明棋盘与超宽裁剪。
- `enableZoomSmoothing` 正向存储：1 表示开启、0 表示关闭，首次启动默认开启；只控制 200% 及以上的放大采样。低于 200% 强制平滑，100% 保持点对点。

缩略图的本地兜底先解析 JXL 基本信息；不透明、非动图、边长超过 16384 且超过 64 Mi 像素时，不为缩略图再次完整解码。Shell 缩略图仍可使用；没有可用 Shell 缩略图时先显示占位，打开原图后用最小显示层级补上失败记录。补图只接收长边不超过 1024 的位图，UI 不做文件 I/O；沿用已有条目的元数据，不能复活清理/失效后的记录。缩略图先缩小再补 BGRA，避免额外的全幅四通道副本。

## SVG

`VectorImage` 持有 lunasvg 文档，按缩放动态光栅化；全幅长边上限 4096，稳定后刷新，超过能力时按可视区域生成高清块。全幅仍用于鸟瞰、缩略图、打印与批处理。

- lunasvg 输出为预乘 ARGB32（内存 B,G,R,A），手动反预乘成直通 alpha；直接 `convertToRGBA()` 会交换红蓝字节。`<text>` 渲染前注册系统字体。
- 预处理顺序保持：处理 `<switch>`（不支持 foreignObject / Extensibility）→ 收集 CSS 变量 → 折叠 `var()` / `light-dark()`。选亮色分支使缓存结果不随 UI 主题变化，保留 draw.io 的 `<text>` 兜底。
- 高清块直接位于旋转后的名义空间，采样端不再重复旋转。复用只检查当前可视区域是否被旧块覆盖，不把新增余量也纳入判断；越界那一帧先退回全幅，停稳后刷新，切图释放上一张的高清块。
- 当前 lunasvg 支持 mask、pattern、marker、clipPath、嵌套 SVG、渐变和普通 text；忽略 filter 效果但保留图元，textPath 不渲染。`--svg-test` 记录这些能力边界；若升级补齐支持，应同步调整断言和文档，而不是保留“必须不支持”的规则。

## 色彩管理

`ColorManager` 使用 lcms2，源 ICC 从解码分支或 Exiv2 补读。各路径目标不同：

| 路径 | 目标 |
| --- | --- |
| 查看器 / 编辑 / 打印，经 `ImageDatabase::loader()` | 当前显示器 ICC，缺失时 sRGB |
| 批量输出，经 `BatchProcessor::loadImage()` | 固定 sRGB，结果不取决于当前显示器 |
| `ThumbnailService` 本地兜底 | 目前不做 ICC，后台不读显示器状态 |

批量输出的 OpenCV 编码链路不写入 ICC，若丢掉标签却保留 P3/AdobeRGB 数值会改变颜色，故必须先转 sRGB。缩略图若新增 ICC，需连持久缓存键/失效策略一起设计，不能只在解码后加一次转换。

恒等变换直接跳过；就地转换保留 alpha（`cmsFLAGS_COPY_ALPHA`），大图并行与串行须逐字节一致。Display P3 的超饱和颜色转 sRGB 可能剪裁为同一个红色；用 `--color-test` 已知值判断，不能因图案消失就绕过色彩管理。

## HDR 显示

`HdrImage` 保留三类图像数据：

- Ultra HDR JPEG 保留 MPF / GContainer 增益图和原色域基础图。元数据优先读 ISO 21496-1 二进制 APP2，回退 Adobe `hdrgm` XMP。着色器根据显示器白点以上的亮度余量兑现增益，再经 ICC 原色矩阵转入线性 Rec.709。显示器 ICC 在独立的 SDR 位图上应用。
- 静态 PNG、AVIF、HEIC、JPEG XL、TIFF 在降位深前解析 PQ 标记，来源包括 PNG cICP、容器色彩属性、JPEG XL 像素输出的色彩描述和 ICC `cicp` 标签。解码器输出保留原始精度，再按 ST 2084 转成线性值，scRGB 的 1.0 对应 80 nit。PQ 绝对亮度独立于 Windows 的 SDR 白点。PNG / AVIF / JPEG XL 动画沿用普通帧链路。
- Radiance 使用 OpenCV 的原深度结果，OpenEXR 使用静态 FFmpeg 解码器的浮点平面。相对线性源中超过 SDR 白点的像素保留到 GPU，线性 1.0 按系统 SDR 白点缩放。带透明度的线性 HDR 像素预乘 alpha，线性分层和 GPU mip 采样均使用预乘值。

PQ 和相对线性 HDR 的 SDR 位图按亮度压缩高光并编码为 sRGB。PQ 使用 BT.2408 的 203 nit 参考白，SDR 位图带独立 sRGB 标签，供关闭 HDR 时的显示、编辑、打印和批量输出使用。长边超过 8192 的线性 HDR 图在后台生成面积平均层级并计入缓存预算，GPU 只上传所需层级的可见块，100% 及以上裁取原图像素。原图的尺寸、方向和视图几何保持一致。

`D3D11App` 通过 `IDXGIOutput6::GetDesc1` 与 `DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL` 检测当前显示器 HDR 状态、峰值亮度与 SDR 白点亮度。仅在设置项 `enableHdrDisplay`（默认启用）开启、当前显示器启用 Windows HDR 且当前图为有效 HDR 图像时，主交换链先 `ResizeBuffers` 切至 `DXGI_FORMAT_R16G16B16A16_FLOAT` 再设置 `DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709`（scRGB 线性）。`GpuCanvasRenderer` 按图像类型合成 scRGB。ImGui 浮层先绘制到离屏 `B8G8R8A8_UNORM` 纹理，再按 SDR 白点亮度线性叠加。HDR 下查看器控件使用不透明底色，避免明亮图像穿透边缘按钮、鸟瞰、预览带和信息面板。切回 SDR 图像、关闭开关、CPU 画布或拖到 SDR 显示器时自动恢复 `B8G8R8A8_UNORM`。回归命令为 `--probe --hdr-test [样本文件...]`。

## 实况照片

`loadMotionPhoto` / `loadLivp` 将静态图放在 `primaryFrame`，完整媒体容器放在 `videoSource`，播放时由 `MediaPlayer` 解码一次，不预解成所有视频帧。

LIVP 解包后按静态图内容选择 JPEG / HEIF 解码器，条目扩展名只在内容未知时兜底；存在 `.jpg` 条目实际存放 HEIC 的设备输出。EXIF 方向与 ICC 读取跟随实际解码格式，避免 HEIF 已应用旋转后再次旋转；不带视频的包同样保留静态图 ICC。专项回归为 `python -I tools/test_livp_decode.py --real-file <只读LIVP文件>`，覆盖错名条目、stored / deflate、EXIF 方向、静态/带视频包、像素及原视频字节。

视频提取按以下途径查找，不能缺少无可靠 XMP 长度时的兜底：

1. 按 `Item:Length` / `MicroVideoOffset` 反推尾部起点，在附近用 MP4 `ftyp` 盒校正；厂商可能另带尾块。
2. 同目录同名的 `.mov` / `.mp4` 侧车文件。
3. 带明确实况标记的文件中查尾部 MP4：品牌排除 HEIF/AVIF，盒链必须见到 `moov` 并延伸至文件尾（容许小厂商尾块）。普通 HEIC 本身也有 `ftyp`，不能据此误切视频。

导出视频使用 `VideoSource::data` 的完整容器字节和原扩展名，原子写出，不转码。实况播放一次后回静态；空格在播放中切回静态并标记已播放，在静态时主动从头播放。显示尺寸/编码尺寸与降采样语义见 [媒体播放](media-playback.md#解码与硬件加速)。

GPU 呈现失败重开软解时先暂停，再 seek；原播放状态仅在目标帧交付、两路落位完成后恢复，停止/切图清除待恢复标记。

## EXIF 与图内文字

静态 JPEG、PNG、WebP、HEIC、HEIF 可以在切图或退出前将查看器四向旋转合成到 EXIF Orientation。更新使用 Exiv2 内存 IO（HEIF 则原位改已有 TIFF Orientation SHORT），最后经 `writeFileAtomically()` 替换；失败保留原文件并中止离开。动图、实况、HDR、MPF/Ultra HDR、含 irot/imir/clap 或附属图像的 HEIF、缺少既有可原位更新方向标签的 HEIF 及畸形容器不写入。HEIF 仅在 EXIF 是唯一几何方向时应用其方向标签；含容器变换时继续由 libheif 处理，避免重复旋转。PNG / WebP 与符合条件的 HEIF 静态图会在解码时应用写回方向；动画仍不把单帧方向套到整组帧。无界面回归为 `--rotation-save-test`。

`exifParse::formatExifValue()` 按标签号处理已知摄影格式，未知标签退回通用显示，不把厂商私有值强行翻译；曝光时间分母按数值计算，不能照搬原分数的分母。

EXIF 字段词典只维护标准键名到 `UIStringId` 的映射，已知字段和 `Exif.SubImageN` / `Exif.Thumbnail` 分组前缀统一随十一种界面语言切换；保留子图编号、字段分隔点，未知或厂商私有字段保留原始键名。主图字段排在子图与缩略图之前，回归由 `--exif-test` 构造分组元数据验证。XMP/IPTC 的分组标题及长值截断说明也取自资源目录，元数据原值不翻译。

UserComment 的字符集前缀与正文分别处理。UTF-16 先认 BOM，无 BOM 时尝试两种端序并以文本可信度评分，文件端序只作平局参考；Exiv2 返回的字节序不一定与 TIFF 头一致。无前缀且中间含零字节的正文也需考虑 UTF-16。回归为 `--exif-test`。

`TextRenderer` 用系统字体与 stb_truetype 绘制图像中的文字，按真实字形度量排版并缓存字形；字体数据按路径在进程内共享，实例仍为界面线程专用。ImGui 负责 UI 文字，不把其职责重新塞进 TextRenderer。

PCX 头部允许坐标原点处的单像素图。PFM 两端均识别 LF/CRLF 头部，大小端仅影响浮点字节序，扫描线恒为自底向上；scale 必须有限且非零，专用校验失败不再交给通用解码器重新接受。SVG 嗅探在 64 KiB 内跳过 XML 声明、注释和 DOCTYPE，核对真实 svg 根元素边界。单层 3D DDS 交付静态图。HEIF ICC 限 16 MiB；XMP、IPTC 文本各限 16 MiB，并跳过超大单值。PNG 文本只接受规范中的压缩标志和方法。

## 大图释放与像素处理

ImageAssetCache 的替换、淘汰和清空把最后的资产引用移出锁区，待 preload/cache 锁释放后再析构；条数、字节预算、外部持有判断和条件变量通知沿用原规则。

GPU 的透明预乘按行并行，全不透明 BGRA 复用原图；CPU 的 CV_8UC4 金字塔与缩小使用上方的直通 alpha 面积采样。PackedImage 直接把压缩结果写入 chunk 工作区，减少瓦片副本；压缩触发仍按总像素数判断。JPEG 的 Motion Photo/HDR 标记只在首个 SOS 前的元数据与有界厂商尾块中查找。

常规图层合成使用整数 Normal 快速路径，色调转换使用插值查表，并复用已经解码的颜色。KRA/ORA 优先读首个 stored mimetype，兼容包仍回退中央目录，正式提取继续校验 CRC。Aseprite gamma 使用 256 项 LUT，同一动画的灰度 ICC 变换只创建一次；BLP 减少 split/merge 和逐像素行地址计算。EXIF 的 UTF-16 先在字节视图比较端序，再解码一次；PNG 提示词提取在 Exiv2 对象销毁并解锁后执行。
