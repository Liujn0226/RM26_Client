"""Publish independent telemetry streams for local HUD freshness acceptance."""

import argparse
from contextlib import suppress
from threading import Event, Lock, Thread
import time

import paho.mqtt.client as mqtt

import robomaster_pb2 as pb


STREAMS = {
    "game": ("GameStatus", 0.2),
    "position": ("RobotPosition", 0.2),
    "health": ("GlobalUnitStatus", 1.0),
    "radar": ("RadarInfoToClient", 0.2),
}
HELP = "start / stop <game|position|health|radar>, hp7, hp9, step, status, quit"


def make_messages(robot_id):
    blue = robot_id >= 100
    red_hp = [101, 103, 104, 107]
    blue_hp = [201, 203, 204, 207]
    red_radar = [(400, 350, 0), (700, 450, 1), (1000, 550, 2), (1300, 650, 0)]
    blue_radar = [(1550, 850, 0), (1850, 950, 1), (2150, 1050, 2), (2450, 1150, 0)]
    radar = pb.RadarInfoToClient()
    entries = red_radar + blue_radar if blue else blue_radar + red_radar
    for x, y, highlight in entries:
        radar.robot_info.add(target_pos_x=x, target_pos_y=y, is_high_light=highlight)
    return {
        "game": pb.GameStatus(current_round=1, total_rounds=3, current_stage=4,
                              stage_countdown_sec=300, is_paused=False, red_score=0, blue_score=0),
        # The engineer has its own marker, outside the radar roster.
        "position": pb.RobotPosition(robot_id=102 if blue else 2, x=22, y=3, yaw=30),
        "health": pb.GlobalUnitStatus(robot_health=blue_hp + red_hp if blue else red_hp + blue_hp),
        "radar": radar,
    }


def step_messages(messages, enabled):
    if enabled["game"]:
        game = messages["game"]
        game.stage_countdown_sec = 300 if game.stage_countdown_sec <= 290 else game.stage_countdown_sec - 1
    if enabled["position"]:
        position = messages["position"]
        position.x = 20 if position.x >= 24 else position.x + 1
    if enabled["health"]:
        health = messages["health"].robot_health
        baseline = 201 if health[0] >= 200 else 101
        health[0] = baseline if health[0] >= baseline + 10 else health[0] + 1
    if enabled["radar"]:
        target = messages["radar"].robot_info[0]
        target.target_pos_y = 350 if target.target_pos_y >= 1050 else target.target_pos_y + 100


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", type=int, default=18883)
    parser.add_argument("--robot", type=int, default=101, help="Client robot ID for perspective")
    args = parser.parse_args()

    messages = make_messages(args.robot)
    enabled = dict.fromkeys(STREAMS, True)
    invalid_hp = None
    invalid_messages = {
        "hp7": pb.GlobalUnitStatus(robot_health=[901] * 7),
        "hp9": pb.GlobalUnitStatus(robot_health=[902] * 9),
    }
    lock = Lock()
    finished = Event()
    connected = Event()
    client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)

    def on_connect(_client, _userdata, _flags, reason_code, _properties):
        if not reason_code.is_failure:
            connected.set()
        else:
            print(f"\nBroker rejected connection ({reason_code})", flush=True)

    def on_disconnect(_client, _userdata, _flags, _reason_code, _properties):
        connected.clear()
        if not finished.is_set():
            print("\nMQTT disconnected. Waiting for Broker.", flush=True)

    def publish_loop():
        due = dict.fromkeys(STREAMS, 0.0)
        while not finished.wait(0.02):
            if not connected.is_set():
                continue
            with lock:
                now = time.monotonic()
                for stream, (topic, interval) in STREAMS.items():
                    if now < due[stream]:
                        continue
                    if enabled[stream]:
                        message = messages[stream]
                    elif stream == "health" and invalid_hp is not None:
                        message = invalid_messages[invalid_hp]
                    else:
                        continue
                    client.publish(topic, message.SerializeToString(), qos=0, retain=False)
                    due[stream] = now + interval

    def show_status():
        states = [f"{stream}={'ON' if active else 'OFF'}" for stream, active in enabled.items()]
        print(" | ".join(states) + f" | invalid_hp={invalid_hp or 'OFF'}", flush=True)

    client.on_connect = on_connect
    client.on_disconnect = on_disconnect
    try:
        client.connect("127.0.0.1", args.port)
    except OSError as error:
        parser.exit(1, f"Cannot connect to Broker on 127.0.0.1:{args.port} ({error})\n")
    client.loop_start()
    publisher = Thread(target=publish_loop)
    try:
        if not connected.wait(5):
            parser.exit(1, "Timed out waiting for MQTT CONNACK\n")
        publisher.start()
        print(f"Publishing on 127.0.0.1:{args.port} for robot {args.robot}", flush=True)
        print(HELP, flush=True)
        show_status()
        with suppress(EOFError, KeyboardInterrupt):
            while True:
                command = input("freshness> ").lower().split()
                if command == ["quit"]:
                    break
                with lock:
                    if len(command) == 2 and command[0] in {"start", "stop"} and command[1] in STREAMS:
                        action, stream = command
                        enabled[stream] = action == "start"
                        if stream == "health":
                            invalid_hp = None
                    elif len(command) == 1 and command[0] in invalid_messages and not enabled["health"]:
                        invalid_hp = command[0]
                    elif command == ["step"]:
                        step_messages(messages, enabled)
                    elif command != ["status"]:
                        print(HELP + "\nUse stop health before hp7 or hp9.", flush=True)
                        continue
                    show_status()
    finally:
        finished.set()
        if publisher.is_alive():
            publisher.join()
        client.disconnect()
        client.loop_stop()


if __name__ == "__main__":
    main()
