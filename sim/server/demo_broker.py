"""Opt-in, loopback-only Mosquitto owned exclusively by this simulator."""
import os
import shutil
import socket
import subprocess
import tempfile
import threading
import time
from pathlib import Path


class DemoBroker:
    def __init__(self, port):
        self.port = port
        self.process = None
        self.directory = tempfile.TemporaryDirectory(prefix="rm27-broker-")
        self.config = Path(self.directory.name) / "mosquitto.conf"
        self.config.write_text(f"listener {port} 127.0.0.1\nallow_anonymous true\npersistence false\n",
                               encoding="ascii")
        self.exe = shutil.which("mosquitto") or str(
            Path(os.environ.get("ProgramFiles", "C:/Program Files")) / "mosquitto/mosquitto.exe"
        )
        self.lock = threading.Lock()
        self.closed = threading.Event()
        self.status = "未启动"
        self.ready_at = None

    def start(self):
        with self.lock:
            if self.closed.is_set():
                return
            with socket.socket() as probe:
                try:
                    probe.bind(("127.0.0.1", self.port))
                except OSError as exc:
                    raise RuntimeError(f"端口 {self.port} 已占用，请改用空闲端口，不会停止外部服务") from exc
            self.process = subprocess.Popen(
                [self.exe, "-c", str(self.config)], stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL, creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0))
            for _ in range(100):
                if self.process.poll() is not None:
                    break
                try:
                    with socket.create_connection(("127.0.0.1", self.port), timeout=0.05):
                        self.ready_at = time.monotonic()
                        self.status = "运行中"
                        return
                except OSError:
                    time.sleep(0.02)
            self._stop()
            raise RuntimeError("隔离 Broker 未能启动")

    def _stop(self):
        if self.process and self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=2)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        self.process = None
        self.ready_at = None

    def restart(self):
        with self.lock:
            if self.status == "断网中":
                return
            self.status = "断网中"
            self._stop()

        def restore():
            if not self.closed.wait(2):
                try:
                    self.start()
                except (OSError, RuntimeError) as exc:
                    self.status = f"重启失败 · {exc}"

        threading.Thread(target=restore, daemon=True).start()

    def close(self):
        self.closed.set()
        with self.lock:
            self._stop()
            self.directory.cleanup()
