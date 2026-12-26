# RM26 模拟器

RM26 模拟器是自定义客户端的独立协议对端，用于在没有赛事引擎和机器人硬件时复现比赛
状态、赛事命令、地图数据和视频输入。它不属于生产客户端的运行时依赖。

## 数据链路

```mermaid
flowchart LR
    Web["Web 控制台"] --> API["FastAPI + Socket.IO"]
    API --> State["StateManager<br/>状态与比赛推进"]
    State --> MQTT["MQTT Publisher"]
    State --> UDP["UDP Sender"]
    State --> Video["Video Streamer"]
    MQTT --> Client["RM26 Qt Client"]
    UDP --> Client
    Video --> Client
    Client -->|"CommonCommand"| MQTT
```

正式入口是 `server/main.py`，`server.py` 只保留旧命令兼容。`run_sim.sh` 最终以
`python -m server.main` 启动服务。

## 环境要求

- Python 3.11 或更高版本
- Python Protobuf `6.33.5` 或更高的 `6.x` 版本
- Mosquitto 或兼容的 MQTT Broker
- FFmpeg（仅视频相关功能需要）
- Node.js 18 或更高版本（仅运行前端几何测试需要）

## 安装

在仓库根目录执行：

```bash
python3 -m venv sim/.venv
source sim/.venv/bin/activate
python -m pip install --upgrade pip setuptools wheel
python -m pip install -e sim
```

Windows PowerShell 使用：

```powershell
py -3.11 -m venv sim/.venv
sim/.venv/Scripts/Activate.ps1
python -m pip install --upgrade pip setuptools wheel
python -m pip install -e sim
```

不要使用 `sudo pip` 或 `--break-system-packages` 安装依赖。

## 启动

```bash
./sim/run_sim.sh
```

默认只启动协议服务，Web 地址为 `http://127.0.0.1:8000`；需要模拟视频图传时，通过
`--video-only` 或 `--video-file` 显式启用。启动脚本只会停止自己创建的子进程；Web 端口已被
占用时会直接报错，不会替用户结束占用端口的程序。

| 参数 | 作用 |
| --- | --- |
| `--no-video` | 禁用独立视频发送器，只启动协议服务 |
| `--video-only` | 只启动独立视频发送器，通常与 `--video-file` 一起使用 |
| `--video-file <path>` | 指定视频文件并启用独立视频发送器 |
| `--web-port <port>` | 设置 Web 端口，并在启动前检查实际端口是否可用 |
| `--target-ip <ip>` | 设置 UDP 和视频发送目标，默认 `127.0.0.1` |
| `--mqtt-host <host>` / `--mqtt-port <port>` | 设置 MQTT Broker，默认使用本机 |
| `--current-robot-id <id>` | 设置模拟器当前机器人视角 |
| `--enable-receiver` / `--enable-udp-sender` | 显式启用兼容 UDP 接收或发送链路 |

只启动协议服务：

```bash
./sim/run_sim.sh --no-video
```

只使用指定文件模拟视频图传：

```bash
./sim/run_sim.sh --video-only --video-file /path/to/demo.mp4
```

模拟器与客户端应显式使用同一组 Broker 地址、端口和机器人 ID。通过环境变量覆盖配置时，
请同时检查客户端的 `config.json`。正式入口 `run_sim.sh` 默认使用 `3333`；只有直接执行
`python -m server.main` 时，服务端自身的 MQTT 默认值才是 `1883`。两种启动方式不要混用默认端口。

## 2027 联调台（模块四第一部分）

在 Windows 上完成上面的依赖安装后，从仓库根目录启动。需要本机安装 Mosquitto，
并提供支持 libx265 的 FFmpeg。若 FFmpeg 已在 PATH 中，可省略设置路径的那一行。

```powershell
Set-Location E:\RM26_Client
$env:RM_SIM_FFMPEG = 'E:\rm\vcpkg\installed\x64-windows\tools\ffmpeg\ffmpeg.exe'
.\sim\.venv\Scripts\python.exe .\sim\server.py --managed-broker --mqtt-port 3333 --web-port 8000 --current-robot-id 1
```

打开 <http://127.0.0.1:8000>，等待顶部显示“MQTT 已订阅”。客户端使用相同的 MQTT
地址、端口和机器人 ID。若 3333 已被占用，可将双方端口都改为 18883。托管模式只在本机
回环地址启动自己的 Mosquitto，按 Ctrl+C 退出时一并清理。若要使用已有 Broker，去掉
`--managed-broker`，此时断网和样例上行按钮禁用。手动测试前先停止并复位一键赛事演示。

| 场景 | 操作与检查 |
| --- | --- |
| 协议和网页 | 核对 2027 联调台、Broker 地址、订阅状态和 MQTT 收发记录。下方的协议检查器可校验 Python 生成代码。 |
| 阶段和闭锁 | 点“倒计时 5 s”，观察自动进入比赛。再点“保持阶段 3 · 0 s”，等客户端显示闭锁后尝试控制，违规上行应保持 0。点“比赛中”解除。若模拟器收到违规上行，会计数并拒绝执行。 |
| 飞镖致盲 | 在比赛中选择目标，点“红方命中蓝方”，查看 Event 9 和蓝方计时。交换双方再测。仅选靶不会触发致盲。 |
| 四级装配 | 使用重装 1 或 101，点“开始四级”和“核心到位”，从到位开始计 45 秒。依次完成放入、平移、P 轴旋转、Q 轴旋转和确认，每步先 A 后 B。除 P 轴外，同步步骤间隔限 5 秒。另测只放入 A 后等待超时、到位后等待总超时和取消。 |
| 性能体系 | 更改发射机构、底盘或哨兵控制，点“同步性能”，检查 RobotPerformanceSelectionSync 回包。 |
| 哨兵与飞镖 | 比赛中从客户端发指令或在托管模式点两个上行样例，分别核对 SentryCtrlCommand → SentryCtrlResult 和 DartCommand → DartSelectTargetStatusSync。 |
| 主图传 | 点“1080p60 测试图”，等待首次预编码，观察发送 FPS。接收端监听 UDP 3334，单包含 8 字节头最多 1400 字节。 |
| 随机丢包 | 推流时点“开启 5% 随机丢包”，观察丢弃数和比例。每个分片独立随机，短时比例会波动。切换开关会清零统计，关闭后丢弃数应保持 0。 |
| Broker 重连 | 点“断网 2 s 并重启”，等待连接次数增加和恢复订阅，再发一条样例确认回包。网页计时从 Broker 重新可连接到模拟器收到 SUBACK，客户端恢复时间需要单独测。 |

四级装配默认已解锁，网页按钮模拟物理核心到位及动作。Web 样例验证模拟器与 Broker 的收发，
验证真实客户端的闭锁时应从客户端操作。视频 FPS 是发送端统计，显示帧率需看客户端日志。

以下自动验收会单独选择本机空闲端口，运行真实 MQTT 收发、闭锁、Broker 重启和 HEVC
视频收发、解码及丢包检查，无需提前启动模拟器或客户端。两组用例结束应显示 `OK`。

```powershell
.\sim\.venv\Scripts\python.exe .\sim\check_module4.py
```

## 验证

```bash
python3 tools/release/check_sim_protobuf_runtime.py
python3 -m unittest discover -s sim/tests -t sim -p 'test_*.py' -v
node --test sim/tests/test_map_geometry.js
```

`robomaster_pb2.py` 会在导入时校验生成器与运行时版本。两份依赖声明和
生成代码的最低版本必须保持一致。检查器还会临时从 canonical schema 生成 descriptor，拒绝
提交的 pb2 发生语义漂移；不要通过删除版本校验或弱化 descriptor 比较绕过问题。

协议变化后从仓库根目录重新生成：

```bash
python3 tools/release/generate_sim_protobuf.py
python3 tools/release/check_sim_protobuf_runtime.py
```

Python 测试覆盖一键赛事演示的阶段推进、暂停恢复、事件幂等、血量边界、红蓝方视角和手动
覆盖；JavaScript 测试覆盖地图坐标在缩放与高 DPI 场景下的换算。两组测试均从仓库根目录运行，
并接入 Quality CI。涉及 Broker、视频和客户端显示的改动，应补充隔离环境冒烟或完整链路验证。

## 开发约束

- `src/network/proto/robomaster.proto` 是唯一人工维护的 RoboMaster schema；模拟器 pb2 必须由它
  机械生成，不得在 `sim/` 重新建立协议副本。
- Web、MQTT 和 UDP 入口不得各自维护一套比赛命令语义。
- 模块导入不应连接网络或启动后台线程；生命周期应由应用入口统一管理。
- 现场或远程动作默认禁止，只有调用者显式授权后才允许发送。
- 测试数据可以进入仓库，真实 IP、账号、抓包和比赛运行记录不进入公开树。

应用工厂拆分和协议字段审计的维护方向见
[项目路线图](../ROADMAP.md)与[模拟器架构说明](../docs/architecture/simulator.md)。
