# 开发流程

[文档导航](README.md) · [工具导航](../tools/README.md) · [构建与依赖](build.md) · [验证指南](testing.md)

## 目录与职责

| 位置 | 维护内容 |
| --- | --- |
| 根目录 | 用户 README、许可证、解决方案、Release 构建入口和跨任务协作规则 |
| `JarkViewer/src` / `JarkViewer/include` | 查看器实现及头文件；模块归属由工程生成器的 `OWN_GROUPS` 与 VS 筛选器维护，定位见架构导航 |
| `JarkViewer/vendor` / `JarkViewer/include` / `JarkViewer/lib` | 第三方源码、头文件与本机静态库；版本、功能、补丁和恢复入口见构建文档 |
| `JarkThumbnailProvider` | Shell 扩展工程；共享源码保持显式跨工程引用 |
| `tools` | 验证入口、专项测试、共享测试辅助模块及依赖构建工具，分类见工具导航 |
| `tools/dependencies` / `tools/fixtures` / `tools/diagnostics` | 依赖锁定与清单、专项测试夹具、环境诊断 |
| `docs` / `docs/history` | 按主题维护的当前手册 / 有版本背景的历史审计 |
| `x64` / `temp` / `.venv` | 本机构建产物 / 临时工作区 / 可选 Python 环境，均不提交；测试报告仍放系统 TEMP |

现有脚本之间有直接导入，测试文档也引用具体路径。按工具导航组织入口，新增同类工具沿用现有位置；确需移动时同步导入、命令、链接和工程生成器。第三方目录不套用自有代码的批量格式化。

AGENTS.md 只保留日常规则，本页维护开发步骤，testing.md 维护模块回归选择，tools/README.md 维护工具分类。新增约定先确定归属，其余位置使用链接。

## 第一次准备

需要 Git、Python 3.12 或更新版本、PowerShell 7。先运行静态检查，无需 MSVC、静态库、Pillow/numpy、GUI、FFmpeg 或真实语料：

```powershell
python -I tools/validate.py
```

编译前按构建文档准备 MSVC、Windows SDK 与匹配的静态库。需要 GUI/像素回归时安装测试依赖；可以在 `.venv` 中执行，激活后仍使用 `python -I`：

```powershell
python -I -m venv .venv
./.venv/Scripts/Activate.ps1
python -I -m pip install -r tools/requirements-dev.txt
python -I -m pip freeze
```

依赖文件约束支持的主版本，实际安装版本以 `pip freeze` 为准，专项报告应保留该结果。命令行 FFmpeg/ffprobe、PresentMon、WSL、Application Verifier、WinDbg 等仅在对应专项需要时准备，不作为静态检查的前提。

## 每轮修改与验证

先检查 `git status --short`，保留已有修改，再按任务阅读相关开发手册。源码定位遵循 AGENTS.md 的 CodeGraph 规则。修改文件名或模块归属后，运行工程生成器并审阅两个工程的差异。

| 改动范围 | 最小验证入口 | 后续验证 |
| --- | --- | --- |
| 文档、注释、测试脚本、开发工具 | `python -I tools/validate.py` | 工具行为变化追加有实际失败场景的验证 |
| C++、资源、工程、依赖、构建逻辑 | `python -I tools/validate.py --profile release` | 按验证指南运行受影响模块 |
| 希望顺带验证常用无界面自检 | `python -I tools/validate.py --profile smoke` | 仍按变更范围补充专项 |
| 源码不变量检查逻辑 | 完成构建后单独运行 `pwsh tools/verify_source_invariant_checks.ps1` | 确认原文件按字节还原；新增检查配套破坏用例 |
| GUI、硬件、真实语料、性能 | 按验证指南选择脚本 | GUI 串行；性能测量在所有构建结束后进行 |

入口可以从任意工作目录调用，内部统一使用仓库根目录。三个层级逐层包含：

- `static`：检查 Python AST、依赖 JSON、Markdown 本地链接及标题锚点、PowerShell 语法、两个工程列表、源码不变量和开发工具的失败场景。不会导入 GUI 测试模块，不编译程序，不原地破坏源码。
- `release`：静态检查后检查依赖库是否存在并执行现有 Release 构建。存在检查不等于版本/哈希验证，依赖恢复仍以固定清单及安装工具为准。
- `smoke`：Release 构建后，在 TEMP 的独立 exe 副本中串行运行缓存、频谱、排序、重采样、压缩位图、对比几何、导航和颜色自检。显式提供每项 `--out`，同时检查退出码及非空报告中的失败/跳过信息；不操控桌面输入。

验证遇到失败立即停止后续阶段，退出非零。不会自动降级、重写工程文件或执行反向验证。无界面自检只覆盖这些已执行的入口，不能据此宣布 GUI、媒体、真实语料或第三方库全部通过。

## 报告与交付

默认创建唯一 TEMP 目录，开头打印位置。也可指定尚不存在的目录：

```powershell
python -I tools/validate.py --profile smoke --out "$env:TEMP/jv-validation-new"
```

`report.json` 保存层级、时间、Git HEAD、开始时的工作区状态、Python/pwsh 版本、实际命令、退出码、耗时与日志位置；完成构建后记录 exe SHA-256。各阶段日志和探针报告同目录保存。存在旧目录时拒绝覆盖，所有报告目录必须位于系统 TEMP。

交付说明写明具体改动、验证命令和实际结果，列出因缺少工具、设备或语料而未验证的范围。提交前审阅 `git diff --check` 与 `git diff`，不包含本机设置、缓存、库、构建产物或测试报告。PR 模板只提示这些必要信息。

## 持续集成

[Development checks](../.github/workflows/development.yml) 在 push、PR 和手动触发时使用 Windows + Python 3.12 + PowerShell 7 运行同一静态入口，失败时也上传现有日志和报告。CI 没有匹配静态库，不编译 Release，不运行反向验证、GUI 或真实语料；这部分仍需本地验证。没有路径过滤，避免遗漏跨文档与工程的一致性检查。

本轮结构与流程审计的依据和处理结果见 [2026-12 开发流程审计](history/2026-12-development-audit.md)。
