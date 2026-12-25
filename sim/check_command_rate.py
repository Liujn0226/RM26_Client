"""在隔离的本机 Broker 上验证重连、消息收发与三道门禁。

在仓库根目录执行 python sim/check_command_rate.py。需要已构建的 release 测试和 Mosquitto。
不连接现有比赛服务器，也不需要手动启动模拟器。
"""
from pathlib import Path
import argparse
import re
import os
import shutil
import socket
import subprocess
import time

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build" / "release"
WINDOWS = os.name == "nt"
TEST = BUILD / "tests" / ("Release/test_mqtt_manager.exe" if WINDOWS else "test_mqtt_manager")


def main() -> int:
    parser = argparse.ArgumentParser(description="在隔离 Broker 上运行完整 MQTT 测试")
    parser.add_argument("--test", type=Path, default=TEST)
    args = parser.parse_args()
    test = args.test.resolve()
    build = next((p for p in test.parents if (p / "CMakeCache.txt").is_file()), BUILD)
    report = (build.parent / "rate-check" / "command-rate.txt"
              if test == TEST else build / "mqtt-check.txt")
    mosquitto = os.getenv("RM_TEST_MOSQUITTO_EXE") or shutil.which("mosquitto")
    if not mosquitto and WINDOWS:
        mosquitto = r"C:\Program Files\mosquitto\mosquitto.exe"
    if not mosquitto or not Path(mosquitto).is_file():
        raise SystemExit("找不到 Mosquitto，请设置 RM_TEST_MOSQUITTO_EXE。")
    if not test.exists():
        raise SystemExit("请先执行 cmake --build --preset release")
    report.parent.mkdir(parents=True, exist_ok=True)
    report.unlink(missing_ok=True)
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        port = sock.getsockname()[1]
    env = dict(os.environ, RM_TEST_MOSQUITTO_EXE=mosquitto,
               RM_TEST_MQTT_PORT=str(port), QT_QPA_PLATFORM="offscreen")
    if WINDOWS:
        cache = (build / "CMakeCache.txt").read_text(encoding="utf-8", errors="replace").splitlines()
        qt_test = next((row.split("=", 1)[1] for row in cache if row.startswith("Qt6Test_DIR:")), "")
        paths = [str(build / test.parent.name)]
        if qt_test and Path(qt_test).is_dir():
            qt = Path(qt_test).parents[2]
            paths.insert(0, str(qt / "bin"))
            env["QT_PLUGIN_PATH"] = str(qt / "plugins")
        env["PATH"] = os.pathsep.join([*paths, env["PATH"]])
    print(f"启动独立的本机 Mosquitto，端口 {port}", flush=True)
    with subprocess.Popen(
        [mosquitto, "-p", str(port)],
        creationflags=subprocess.CREATE_NO_WINDOW if WINDOWS else 0,
    ) as broker:
        try:
            for _ in range(100):
                if broker.poll() is not None:
                    raise SystemExit("临时 Broker 启动失败。")
                try:
                    with socket.create_connection(("127.0.0.1", port), timeout=0.1):
                        break
                except OSError:
                    time.sleep(0.05)
            else:
                raise SystemExit("等待临时 Broker 超时。")
            result = subprocess.run(
                [str(test), "-o", f"{report},txt"],
                cwd=ROOT, env=env, timeout=90, check=False,
            )
        finally:
            if broker.poll() is None:
                broker.terminate()
    print(f"详细报告 {report}")
    if not report.exists():
        raise SystemExit(f"测试程序未生成报告，退出码 {result.returncode}，请检查 Qt 测试库。")
    raw = report.read_bytes()
    try:
        log = raw.decode("utf-8")
    except UnicodeDecodeError:
        # 中文 Windows 上的 QtTest 可能写入本地代码页。
        log = raw.decode("mbcs" if WINDOWS else "utf-8", errors="replace")
        report.write_bytes(log.encode("utf-8"))
    for line in log.splitlines():
        if line.startswith(("FAIL", "PASS", "SKIP", "Totals")) or " RATE_" in line or " RECONNECT_" in line:
            print(line)
    passed, failed, skipped = (len(re.findall("^" + tag, log, re.M)) for tag in ("PASS", "FAIL", "SKIP"))
    print(f"QtTest Passed={passed} Failed={failed} Skipped={skipped} (含初始化和清理)")
    if (result.returncode or failed or skipped or log.count("RECONNECT_RESULT") != 3
            or "RATE_RESULT" not in log or log.count("RATE_INPUT") != 2):
        print("未通过，请查看报告中的 FAIL 或 SKIP。")
        return 1
    print("通过。peak_1s 为任意连续一秒内的收包峰值，map_ms 依次为指挥手和半自动操作手的地图间隔。")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
