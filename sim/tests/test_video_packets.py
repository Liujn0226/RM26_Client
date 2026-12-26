"""Run from the repository root with python -m unittest discover -s sim/tests -p test_video_packets.py."""
import struct
import unittest
from unittest.mock import Mock

from sim.server.video_streamer import VideoStreamer
from tools.video_sender import video_packets


class VideoPacketsTest(unittest.TestCase):
    def test_both_senders(self):
        for size in (1, 1391, 1392, 1393, 2784, 5000):
            with self.subTest(size=size):
                source = (bytes(range(256)) * 20)[:size]
                sim = VideoStreamer()
                sim.sock.close()
                sim.target_ip, sim.port = "127.0.0.1", 3334
                sim.frame_id, sim.sock, sim._log = 65535, Mock(), Mock()
                sim._send_frame(source)
                self.assertEqual(sim.frame_id, 0)
                packets = [call.args[0] for call in sim.sock.sendto.call_args_list]
                self.assertEqual(packets, list(video_packets(65535, source)))
                self.assertEqual(len(packets), (size + 1391) // 1392)
                for i, packet in enumerate(packets):
                    self.assertLessEqual(len(packet), 1400)
                    self.assertEqual(struct.unpack(">HHI", packet[:8]), (65535, i, size))
                self.assertEqual(b"".join(p[8:] for p in packets), source)
                if size == 5000:
                    self.assertEqual(list(map(len, packets)), [1400, 1400, 1400, 832])

    def test_frame_number_wrap(self):
        self.assertEqual(next(video_packets(65536, b"x")), bytes.fromhex("000000000000000178"))
        self.assertEqual(next(video_packets(65537, b"x"))[:2], b"\x00\x01")
