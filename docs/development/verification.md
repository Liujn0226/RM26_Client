# 验证说明

本页给出新贡献者和发布维护者可直接执行的验证入口。每次结果都应绑定被测提交、平台和依赖
版本，适用范围以记录中的环境为准。

## 普通改动

```bash
cmake --preset release
cmake --build --preset release
ctest --preset release --output-on-failure
git diff --check
```

修改协议、网络、模拟器或发布路径时，再执行：

```bash
python3 tools/release/check_sim_protobuf_runtime.py
python3 -m unittest discover -s tools/release/tests -p 'test_*.py' -v
python3 -m unittest discover -s sim/tests -t sim -p 'test_*.py' -v
node --test sim/tests/test_map_geometry.js
```

## Windows 主图传全屏复测

先构建带测试的 Release 版本。需要 Windows 桌面、Mosquitto 和带 libx265 的 FFmpeg。
在仓库根目录用 PowerShell 运行。每条命令单独运行，测试时保持窗口在前台。

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\tools\test-video.ps1 -Seconds 30
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\tools\test-video.ps1 -Seconds 30 -Renderer raster
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\tools\test-video.ps1 -Seconds 30 -Decoder dxva2
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\tools\test-video.ps1 -Seconds 30 -VerboseVideo
```

脚本自动启动独立的本机 Broker 和主窗口，通过本机随机 UDP 端口按 60 FPS 循环发送 120 帧
1920×1080 HEVC 测试图。无需另外启动日常客户端、模拟器或发包脚本。默认从 vcpkg 或 PATH
查找 FFmpeg，首次生成并缓存样片。也可用 `-Sample` 指定同格式的 120 帧样片，每帧带 AUD。
Mosquitto 自定义路径可用 `$env:RM_MOSQUITTO_EXE` 指定。

该脚本运行测试程序。Windows 下优先使用 D3D11VA 解码。后三条分别对照传统绘制、DXVA2 解码、
详细日志。先核对日志中的 `renderer`、`hardware_active` 和 `backend`，确认实际使用的路径。
测试结束后查看 `build\release\video-bench` 内的日志。

只需逐帧绘制时间时，运行脚本可加 `-RenderLog`。正式客户端可在启动前设置
`$env:RM_VIDEO_RENDER_LOG = '1'`，并执行 `Remove-Item Env:RM_VERBOSE_VIDEO_LOG -ErrorAction SilentlyContinue`。
每次对比用新客户端进程，避免多次播放之间的停顿计入帧率。每秒的 `[VideoPerf]` 无需开启详细日志。
`RM_VIDEO_DATAGRAM_LOG=0` 强制关闭逐包记录，`1` 强制开启，未设置时跟随详细日志。
通过 `[VideoLog]` 核对逐包开关，通过 `RM26_RENDER_ACTUAL` 核对 Qt 渲染后端。

| 字段 | 含义 |
| --- | --- |
| `receive_fps` | 每秒完成 UDP 分片重组的帧数 |
| `decode_fps` | 每秒解码器输出的帧数，含积压时跳过后续转换的帧 |
| `output_fps` | 每秒转换为 RGB 图像的帧数 |
| `paint_fps` | 每秒完成绘制的新视频帧数。RHI 在提交后计数，Qt Quick 在渲染回调中计数。重复重绘不计入 |
| `max_paint_gap_ms` | 本次采样中相邻两次新画面绘制之间的最大间隔 |
| `queue_drops`、`ui_drops` | 解码队列丢弃的帧数和界面替换掉的待显示帧数，均为累计值 |

`BENCH` 给出全程平均值。短测后可用 `-Seconds 600` 长测。默认仅测量，可附加 `-MinFps 59`
让平均绘制帧率低于 59 时测试失败。59 是示例阈值。还要检查低帧采样和最大绘制间隔，
平均值可能掩盖局部卡顿。绘制计数不能测量显示器实际刷新或相机到屏幕的全链路延迟。

日常运行客户端时，可另开 PowerShell 在仓库根目录查看实时日志。

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\tools\watch-video.ps1
```

如需临时切回原绘制方式，在启动客户端的同一窗口先运行 `$env:RM_VIDEO_RENDERER = 'raster'`。
清除该变量后重启客户端即可恢复默认设置。

### 正式客户端的逐帧复测

在正式客户端启动前设置下列环境变量，在同一 PowerShell 窗口启动 Release 客户端。保持客户端在前台，
登录机器人后切到操作界面。待图传监听就绪，再从另一窗口向 UDP 3334 持续发送 120 秒 1080p60 HEVC。
每次只测一段连续视频，停止发送后等两秒，正常退出客户端，最后在仓库根目录执行统计命令。

```powershell
$env:RM_VIDEO_RENDER_LOG = '1'
$env:RM_VIDEO_DATAGRAM_LOG = '0'
Remove-Item Env:RM_VERBOSE_VIDEO_LOG -ErrorAction SilentlyContinue
$env:RM_QT_QUICK_BACKEND = 'd3d11'
$env:RM_VIDEO_RENDERER = 'texture'
$env:RM_HEVC_BACKEND = 'd3d11va'
Start-Process .\build\release\Release\RoboMasterClient2025.exe -WorkingDirectory .\build\release\Release
```

```powershell
python tools/report-video.py
```

脚本默认查找最新的客户端日志，也可在命令末尾指定 runtime.log 的完整路径。先核对输出路径。
全程绘制帧率按首末次绘制之间的间隔计算。用发送端总帧数另行核对首尾丢帧。
逐帧记录的 wake_us 是首个唤醒请求到 GUI 响应的时间，sync_us 是 GUI 响应到取最新帧的时间，
draw_us 是绘制或提交耗时，单位均为微秒。-1 表示本次绘制没有可配对的通知。
等待中图片可能被替换，以上三项不能直接相加作为单帧总延迟。

Windows 的 Qt 6.7 及以上版本安装了匹配的 Qt6GuiPrivate 且使用 D3D11 时，
默认优先复用 QRhiWidget 纹理，日志显示 renderer=texture path=rhi。缺少相关头文件时仍可用
Qt Quick 路径。设置 RM_VIDEO_RENDERER=quick 可单独对照旧纹理路径。
多显卡电脑可在启动前用 RM_D3D11_ADAPTER 指定 FFmpeg D3D11VA 设备序号，默认由系统选择。
以首张硬件帧日志中的 device 和 hardware_active 为准。此变量不决定 Qt 的渲染设备。

### Windows 操作界面可见性检查

用彩条视频进入操作界面，确认彩条持续变化，准星、血量和小地图同时可见。
打开再关闭设置，用 Ctrl+T 切到战术地图再返回，确认画面继续更新。
仅有解码和绘制 FPS 无法证明视频在 HUD 下可见。

可在已配置 Qt 与 vcpkg 运行库的 PowerShell 中单独执行以下测试。
测试短暂置顶主窗口，注入两帧排列不同的彩条，在前台读取窗口区域的实际颜色，不保存截图。
需使用已解锁的 Windows 桌面，运行时保持窗口无遮挡。

```powershell
$env:PATH = "$PWD\build\release\Release;$env:PATH"
$env:QT_QPA_PLATFORM = 'windows'
$env:QSG_RHI_BACKEND = 'd3d11'
$env:RM_VIDEO_RENDERER = 'texture'
$env:RM_TEST_VIDEO_COMPOSITION = '1'
try {
    & .\build\release\tests\Release\test_mainwindow_tactical_hotkey_integration.exe testOperationVideoComposition
} finally {
    Remove-Item Env:RM_TEST_VIDEO_COMPOSITION -ErrorAction SilentlyContinue
}
```

## 公开配置与发布快照

```bash
python3 tools/release/check_example_config.py
python3 tools/release/check_docs.py
python3 tools/release/check_packaging_readiness.py
python3 tools/release/check_runtime_resources.py
python3 tools/release/check_version_contract.py
python3 tools/release/check_media_metadata.py
python3 tools/release/check_public_readiness.py
```

这些检查读取 Git 索引中的快照。发布前应先在导出目录执行 `git add --all`，再运行同一组命令，
防止未跟踪文件或本地差异干扰结论。许可证和素材快照变更后必须重新复核，不应通过删除检查规则
或沿用旧摘要绕过门禁。

## 验证范围

Quality 工作流在 Ubuntu 24.04 上执行仓库检查、QML 检查、客户端构建、CTest、发布工具测试和
模拟器测试。工作流的实际结果可在仓库 Actions 页面查看；本地运行同一命令时，应同时记录操作
系统、编译器、Qt、CMake 和其他关键依赖版本。

Windows、Linux 桌面长期运行、真实裁判系统、网络抖动和现场动作需要在对应环境中单独验证。
素材授权仅覆盖 [ASSET_LICENSES.md](../../ASSET_LICENSES.md) 登记的固定快照，素材变化后应重新复核。

## 提交验证证据

Issue 或 Pull Request 中至少写明：被测提交、操作系统、编译器、Qt 与 CMake 版本、实际命令、结果以及
未验证项。视频链路还应记录输入编码、分辨率、帧率和异常条件；现场问题应在获得授权后保留发送端与
接收端证据，并在公开前脱敏。
