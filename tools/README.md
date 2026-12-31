# 开发工具导航

[开发流程](../docs/development.md) · [验证指南](../docs/testing.md) · [构建与依赖](../docs/build.md) · [调试与排障](../docs/debugging.md)

优先使用 `python -I tools/validate.py`，需要编译加 `--profile release`，需要隔离的常用无界面自检加 `--profile smoke`。专项工具仍独立调用，用例选择与完整参数由验证指南维护。

## 工具分类

| 类别 | 入口 / 命名 |
| --- | --- |
| 日常验证与工具自身回归 | [validate.py](validate.py)、[test_dev_workflow.py](test_dev_workflow.py) |
| 工程与约定 | `gen_vs_project_files.py --check`、`check_source_invariants.ps1`；反向验证单独运行 `verify_source_invariant_checks.ps1` |
| 综合、真实语料与专项审计 | `test_refactor_audit.py`、`test_optimization_audit.py`、`test_low_audit.py`、`test_real_corpus*.py`、`test_music_corpus.py` |
| 图像、解码、保存 | `test_additional_formats.py`、`test_*decode*.py`、`test_icon_decode.py`、`test_psd_decode.py`、`test_large_image.py`、`test_jpeg_quality.py`、`test_rotation_save.py` |
| 播放、GPU、窗口节拍 | `test_player*.py/ps1`、`test_music_player.py`、`test_gpu_rendering.py`、`test_software_rendering.py`、`test_frame_pacer.py/cpp`、`test_display_pacing.py`、`test_live_resize.py` |
| 界面、输入、设置、批处理 | `test_viewer*.py`、`test_navigation.ps1`、`test_settings_storage.py`、`test_native_modal_windows.py`、`test_ime_input.py`、`test_editor_text.ps1`、`test_batch*.py` 等，按验证指南选择 |
| 生命周期、竞态与诊断 | `test_thread_sanitizer.py`、`test_native_verifier.py`、`fixtures/native_verifier`、`catch_crash.ps1`、`diagnostics/collect_env_report.ps1` |
| 测试共享实现 | `settings_fixture.py`（设置夹具）、`gui_modal.py`（模态输入）；部分脚本通过显式文件加载复用 `test_gpu_rendering.py` 等模块 |
| 生成语料与截图辅助 | `gen_testdata.py`、`gen_icon_probe.py`、`capture_window.ps1`、`list_windows.ps1`、`check_subtitle_text.py` |
| 依赖恢复与重建 | `install_dependency_bundle.py`、`build-*.ps1`、`dependencies` 中的版本清单、ports/triplets、`*.patch` |
| Python 测试依赖 | [requirements-dev.txt](requirements-dev.txt)；日常静态入口和 smoke 不需要这两项第三方 Python 包 |

分类是阅读入口，不代表同类脚本都需要运行。`test_refactor_audit.py` 默认不执行源码反向验证，只有显式 `--verify-invariants` 才临时改写源码；没有选中任何验证用例时失败。

## 新增或维护工具

- 独立脚本从自身路径解析仓库，Python 使用 `python -I`；共享模块按现有显式加载方式复用，不要求调用者添加 PYTHONPATH。
- Python 新代码使用标准库优先，确需第三方包时更新依赖声明；PowerShell 保留 UTF-8 BOM 与 PowerShell 7 守卫。
- 给行为改动保留可重跑命令，验证实际退出码、报告或像素；新检查必须有能够触发失败的用例。源码不变量的破坏用例仍维护在既有反向验证脚本中。
- 生成文件与报告写入新 TEMP 目录。真实语料只读，GUI 在独立 exe/设置副本下串行执行；通用截图工具不自动提供隔离。
- 在验证指南中记录所需设备、外部工具和是否操作 GUI；命令归属变化同步本导航及相应手册，不在用户 README 中堆放实现或回归细节。
