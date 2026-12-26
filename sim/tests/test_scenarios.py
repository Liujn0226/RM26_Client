"""Deterministic tests for the interactive 2027 simulator (no network needed)."""
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, patch

import robomaster_pb2 as pb
from server.mqtt_publisher import MQTTPublisher
from server.state_manager import StateManager
from server.video_streamer import VideoStreamer


class ScenarioTest(unittest.TestCase):
    def setUp(self):
        clock = patch("time.monotonic", return_value=100.0)
        self.now = clock.start()
        self.addCleanup(clock.stop)
        self.state = StateManager()
        self.state.log = Mock()
        self.state.set_match_stage(4)

    def advance(self, seconds):
        self.now.return_value += seconds
        return self.state.get_state()

    def core(self):
        return self.state.get_state()["techCoreMotionState"]

    def start_assembly(self):
        self.state.assembly_action("start")
        self.assertEqual(self.core()["basic_state"], 2)
        self.assertNotIn("remain_time_all", self.core())
        self.advance(10)
        self.state.assembly_action("ready")
        self.assertEqual(self.core()["remain_time_all"], 45)
        self.assertNotIn("remain_time_step", self.core())

    def test_five_seconds_and_pause(self):
        self.state.set_match_stage(3)
        self.assertEqual(self.advance(0.95)["gameStatus"]["stage_countdown_sec"], 5)
        self.state.pause_match()
        self.advance(5)
        self.state.pause_match()
        self.advance(7)
        self.state.resume_match()
        self.assertEqual(self.advance(4)["gameStatus"]["current_stage"], 3)
        self.assertEqual(self.advance(0.1)["gameStatus"]["current_stage"], 4)

    def test_zero_is_still_locked_and_never_replayed(self):
        pub = MQTTPublisher(self.state)
        pub._publish = Mock()
        self.state.set_match_stage(3, 0)
        self.assertEqual(self.advance(10)["gameStatus"]["current_stage"], 3)
        for topic in pub.UPLINKS:
            pub._on_message(None, None, SimpleNamespace(topic=topic, payload=b""))
        self.assertEqual(self.state.get_state()["gate"]["rejected"], len(pub.UPLINKS))
        self.state.set_match_stage(4)
        self.advance(1)
        pub._publish.assert_not_called()
        self.assertEqual(self.state.get_state()["lastSentryCtrlResult"]["command_id"], 0)
        self.state.set_match_stage(3)
        self.assertEqual(self.state.get_state()["gate"]["rejected"], 0)

    def test_hit_is_not_target_selection(self):
        self.state.handle_dart_command(2, True, False, "red")
        self.assertEqual(self.advance(1)["blind"]["blue"], 0)
        for target, remaining in [(1, 10), (2, 15), (3, 18), (2, 20)]:
            self.assertEqual(self.state.dart_hit("red", target), f"1,{target}")
            self.assertEqual(self.advance(0)["blind"]["blue"], remaining)
        self.assertEqual(self.state.dart_hit("blue", 5), "2,5")
        self.state.pause_match()
        self.assertEqual(self.advance(40)["blind"], {"red": 10, "blue": 20})
        self.state.resume_match()
        self.assertEqual(self.advance(11)["blind"], {"red": 0, "blue": 9})
        self.state.set_match_stage(5)
        self.assertEqual(self.advance(0)["blind"]["blue"], 0)

    def test_assembly_role_and_cancel(self):
        self.state.current_robot_id = 3
        with self.assertRaises(ValueError):
            self.state.assembly_action("start")
        self.state.current_robot_id = 101
        self.start_assembly()
        self.state.assembly_action("cancel")
        self.assertNotIn("remain_time_all", self.core())
        self.assertEqual(self.core()["basic_state"], 1)

    def test_total_timeout_excludes_pause(self):
        self.start_assembly()
        self.state.pause_match()
        self.advance(50)
        self.state.resume_match()
        self.advance(44.9)
        self.assertEqual(self.core()["remain_time_all"], 1)
        self.assertIn("总时长超时", self.advance(.2)["assembly"]["result"])
        self.assertNotIn("remain_time_all", self.core())

    def test_earliest_unpaired_deadline_wins(self):
        self.start_assembly()
        self.state.assembly_action("step", 0)
        self.advance(3)
        self.state.assembly_action("step", 0)
        self.assertEqual(self.core()["remain_time_step"], 2)
        self.assertIn("间隔超时", self.advance(2)["assembly"]["result"])
        self.assertNotIn("remain_time_step", self.core())

    def test_pair_steps_and_confirm(self):
        self.start_assembly()
        with self.assertRaises(ValueError):
            self.state.assembly_action("confirm")
        for step in range(4):
            self.state.assembly_action("step", 0)
            if step == 2:
                self.assertNotIn("remain_time_step", self.core())
                self.advance(6)
            else:
                self.assertEqual(self.core()["remain_time_step"], 5)
            self.state.assembly_action("step", 1)
            self.assertNotIn("remain_time_step", self.core())
        self.assertEqual(self.core()["rotate_state"], 1)
        self.state.assembly_action("confirm")
        self.assertEqual(self.core()["remain_time_step"], 5)
        self.state.assembly_action("confirm")
        self.assertEqual(self.advance(0)["assembly"]["result"], "四级装配成功")
        self.assertEqual(self.state.global_logistics_status["red_tech_level"], 4)
        self.assertNotIn("remain_time_all", self.core())

    def test_partial_performance_is_atomic(self):
        change = self.state.set_robot_performance_selection_sync
        change(2, 1, 1)
        change(chassis=2, sentry_control=0)
        with self.assertRaises(ValueError):
            change(shooter=1, chassis=3)
        self.assertEqual(self.state.get_robot_performance_selection_sync(),
                         dict(shooter=2, chassis=2, sentry_control=0))
        self.assertEqual(self.state.get_robot_static_status()["performance_system_chassis"], 2)

    def test_conditional_timer_fields_on_wire(self):
        pub = MQTTPublisher(self.state)
        pub._publish = Mock(return_value=True)

        def encode():
            pub.publish_tech_core_motion_state_sync(self.core())
            return pb.TechCoreMotionStateSync.FromString(pub._publish.call_args.args[1])

        self.assertFalse(encode().HasField("remain_time_all"))
        self.start_assembly()
        self.assertFalse(encode().HasField("remain_time_step"))
        self.state.assembly_action("step", 1)
        self.assertEqual(encode().remain_time_step, 5)
        self.state.assembly_action("step", 0)
        self.assertFalse(encode().HasField("remain_time_step"))

    def test_loss_is_per_packet(self):
        video = VideoStreamer()
        video.sock.close()
        video.sock = Mock()
        video.set_loss(True)
        with patch("server.video_streamer.random.random", side_effect=[0, .05, .049, .9]):
            video._send_frame(bytes(5000))
        self.assertEqual([video.attempted, video.sent, video.dropped], [4, 2, 2])
        self.assertEqual([int.from_bytes(call.args[0][2:4], "big")
                          for call in video.sock.sendto.call_args_list], [1, 3])
        video.set_loss(False)
        video._send_frame(bytes(5000))
        self.assertEqual([video.attempted, video.sent, video.dropped], [4, 4, 0])
