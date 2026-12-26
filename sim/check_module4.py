"""Opt-in loopback checks with real Mosquitto, FFmpeg and UDP. Run from repo root."""
import socket
import struct
import subprocess
import time
import unittest

import paho.mqtt.client as mqtt

import robomaster_pb2 as pb
from server.demo_broker import DemoBroker
from server.mqtt_publisher import MQTTPublisher
from server.state_manager import StateManager
from server.video_streamer import VideoStreamer


HOST = "127.0.0.1"


class Module4Integration(unittest.TestCase):
    def wait_until(self, check, label, timeout=4):
        end = time.monotonic() + timeout
        while not check():
            if time.monotonic() >= end:
                self.fail(f"Timeout waiting for {label}")
            time.sleep(.01)

    def test_broker(self):
        with socket.socket() as sock:
            sock.bind((HOST, 0))
            port = sock.getsockname()[1]
        broker = DemoBroker(port)
        self.addCleanup(broker.close)
        broker.start()
        state = StateManager()
        publisher = MQTTPublisher(state, broker_port=port)
        self.addCleanup(publisher.stop)
        self.assertTrue(publisher.start())

        # Independent subscriber. Never connect a command probe to the operator's broker.
        messages = []
        peer = mqtt.Client(client_id="module4-local-probe")
        peer.reconnect_delay_set(.2, .2)
        topics = ("GameStatus",) + publisher.OBSERVED
        peer.on_connect = lambda client, *_: client.subscribe([(t, 1) for t in topics])

        def receive(client, userdata, message):
            messages.append(getattr(pb, message.topic).FromString(message.payload))

        peer.on_message = receive
        peer.connect(HOST, port)
        peer.loop_start()
        self.addCleanup(peer.loop_stop)
        self.addCleanup(peer.disconnect)

        def send(message):
            info = peer.publish(message.DESCRIPTOR.name, message.SerializeToString(), qos=1)
            info.wait_for_publish(2)
            self.assertTrue(info.is_published())

        def expect(kind, **fields):
            self.wait_until(lambda: any(isinstance(msg, kind) and all(
                msg.HasField(k) and getattr(msg, k) == v for k, v in fields.items())
                for msg in messages), f"{kind.__name__} {fields}")

        self.wait_until(lambda: publisher.subscribed_at, "initial SUBACK")
        state.set_match_stage(3, 0)
        expect(pb.GameStatus, current_stage=3, stage_countdown_sec=0)
        send(pb.SentryCtrlCommand(command_id=8))
        self.wait_until(lambda: state.get_state()["gate"]["rejected"] == 1, "lock")
        state.set_match_stage(4)
        expect(pb.GameStatus, current_stage=4)
        send(pb.SentryCtrlCommand(command_id=7))
        expect(pb.SentryCtrlResult, command_id=7, result_code=0)
        send(pb.DartCommand(target_id=5, open=True))
        expect(pb.DartSelectTargetStatusSync, target_id=5, open=1)
        self.assertEqual(state.get_state()["blind"]["blue"], 0)
        publisher.publish_event(9, state.dart_hit("red", 5))
        expect(pb.Event, event_id=9, param="1,5")
        send(pb.AssemblyCommand(operation=0, difficulty=4))
        expect(pb.TechCoreMotionStateSync, basic_state=2)
        state.assembly_action("ready")
        expect(pb.TechCoreMotionStateSync, basic_state=3, remain_time_all=45)
        send(pb.AssemblyCommand(operation=2))
        self.wait_until(lambda: state.get_state()["assembly"]["phase"] == "idle", "cancel")
        send(pb.RobotPerformanceSelectionCommand(shooter=2))
        expect(pb.RobotPerformanceSelectionSync, shooter=2, chassis=1, sentry_control=0)
        self.assertFalse(any(isinstance(m, pb.SentryCtrlResult) and m.command_id == 8 for m in messages))
        broker.restart()
        self.wait_until(lambda: not publisher.connected, "disconnect")
        messages.clear()
        self.wait_until(lambda: publisher.connections >= 2 and publisher.subscribed_at, "new SUBACK", 7)
        recovery = (publisher.subscribed_at - broker.ready_at) * 1000
        self.assertTrue(0 <= recovery <= 1000, recovery)
        expect(pb.GameStatus, current_stage=4)
        send(pb.SentryCtrlCommand(command_id=9))
        expect(pb.SentryCtrlResult, command_id=9, result_code=0)
        print(f"[check] MQTT commands, lock, replies and restart OK, simulator SUBACK {recovery:.1f} ms")

    def test_video(self):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(sock.close)
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 * 1024 * 1024)
        sock.bind((HOST, 0))
        sock.settimeout(.2)
        video = VideoStreamer(HOST, sock.getsockname()[1])
        self.addCleanup(video.stop)
        video.start()
        video.start_1080p60()
        self.wait_until(lambda: video.sent or video.error, "FFmpeg libx265", 50)
        self.assertFalse(video.error, video.error)
        frames = []
        chunks = {}
        first, last = None, None
        end = time.monotonic() + 5
        while len(frames) < 181 and time.monotonic() < end:
            packet = sock.recv(65535)
            self.assertTrue(9 <= len(packet) <= 1400)
            frame, part, size = struct.unpack(">HHI", packet[:8])
            parts = chunks.setdefault(frame, {})
            parts[part] = packet[8:]
            if len(parts) == (size + 1391) // 1392:
                data = b"".join(parts[i] for i in range(len(parts)))
                self.assertEqual(len(data), size)
                del chunks[frame]
                frames.append(data)
                last = time.monotonic()
                if first is None:
                    first = last
        self.assertEqual(len(frames), 181)
        fps = (len(frames) - 1) / (last - first)
        self.assertTrue(57 <= fps <= 63, fps)
        video.set_loss(True)
        time.sleep(3)
        stats = video.get_status()
        loss = stats["dropped"] / stats["attempted"]
        self.assertEqual(stats["sent"] + stats["dropped"], stats["attempted"])
        self.assertEqual(stats["errors"], 0)
        self.assertTrue(.03 < loss < .07, stats)
        video.set_loss(False)
        self.wait_until(lambda: video.sent >= 300, "video recovery")
        self.assertEqual(video.dropped, 0)
        video.stop_streaming()
        # Decode the actual reassembled wire data and check its dimensions and frame rate.
        decode = subprocess.run([video._ffmpeg(), "-hide_banner", "-xerror", "-f", "hevc",
                                 "-i", "-", "-f", "null", "-"], input=b"".join(frames),
                                stderr=subprocess.PIPE, timeout=30)
        log = decode.stderr.decode(errors="replace")
        self.assertEqual(decode.returncode, 0, log)
        self.assertIn("1920x1080", log)
        self.assertIn("60 fps", log)
        print(f"[check] HEVC 1080p60, UDP {fps:.2f} FPS, loss {stats['dropped']}/"
              f"{stats['attempted']} = {loss:.2%}, injection off OK")


if __name__ == "__main__":
    unittest.main(verbosity=2)
