"""2027 裁判场景。调用方持有 StateManager.lock，时间使用未暂停的比赛秒数。"""
import math
import time


class BattleScenarios:
    STEPS = ("放入", "平移", "P 轴旋转", "Q 轴旋转", "确认")
    PAIRED = (0, 1, 3, 4)

    def __init__(self):
        self.clock = 0.0
        self.last_tick = time.monotonic()
        self.playing = False
        self.hits = {"red": 0, "blue": 0}
        self.blind_until = {"red": 0.0, "blue": 0.0}
        self.reset_assembly()

    def reset_assembly(self, result="待装配"):
        self.result = result
        self.phase = "idle"
        self.progress = [0, 0]
        self.deadlines = {}
        self.total_deadline = None
        self.retry_at = 0
        self.core = dict(maximum_difficulty_level=4, basic_state=1, status=1,
                         putin_state=0, move_state=0, rotate_state=0, enemy_core_status=0)

    def tick(self, game):
        now = time.monotonic()
        if self.playing:
            self.clock += max(0, now - self.last_tick)
        self.last_tick = now
        battle = game["current_stage"] == 4
        self.playing = battle and not game["is_paused"]
        if not battle:
            if self.phase != "idle" or self.result != "待装配":
                self.reset_assembly()
            for team in self.hits:
                self.hits[team] = 0
                self.blind_until[team] = 0
        if self.phase != "active":
            return
        if self.clock >= self.total_deadline:
            self.reset_assembly("失败 · 总时长超时")
        elif self.deadlines and self.clock >= min(self.deadlines.values()):
            self.reset_assembly("失败 · 双核心间隔超时")

    def hit(self, attacker, target):
        if not self.playing or attacker not in self.hits or target not in range(1, 6):
            raise ValueError("请在比赛进行中选择有效的命中方和目标")
        victim = "blue" if attacker == "red" else "red"
        count = self.hits[attacker]
        duration = 10 if target >= 4 else (10, 5, 3, 2)[min(3, count)]
        self.hits[attacker] += 1
        self.blind_until[victim] = max(self.clock, self.blind_until[victim]) + duration
        return f"{1 if attacker == 'red' else 2},{target}"

    def assembly(self, action, robot_id, core=None):
        if action == "reset":
            self.reset_assembly()
            return
        if robot_id not in (1, 101) or not self.playing:
            raise ValueError("请使用红方或蓝方 1 号重装，在比赛进行中操作")
        if action == "start":
            if self.phase != "idle" or self.core["enemy_core_status"] or self.core["maximum_difficulty_level"] < 4:
                raise ValueError("当前不能开始四级装配")
            self.reset_assembly("运动中 · 等待到位")
            self.phase = "moving"
            self.core.update(basic_state=2, status=2)
        elif action == "cancel" and self.phase != "idle":
            self.reset_assembly("已取消")
        elif action == "ready" and self.phase == "moving":
            self.phase, self.result = "active", "装配中"
            self.total_deadline = self.clock + 45
            self.core.update(basic_state=3, status=3)
        elif action in ("step", "confirm") and self.phase == "active":
            # 上行确认没有核心编号，按已完成旋转且尚未确认的核心顺序处理。
            if action == "confirm":
                if self.clock < self.retry_at:
                    raise ValueError("确认冷却中")
                if 4 not in self.progress:
                    self.retry_at = self.clock + 1
                    raise ValueError("尚未完成旋转")
                core = self.progress.index(4)
            if core not in (0, 1) or self.progress[core] >= 5:
                raise ValueError("该核心已确认或编号无效")
            step = self.progress[core]
            if step == 4 and self.clock < self.retry_at:
                raise ValueError("确认冷却中")
            self.progress[core] += 1
            if step in self.PAIRED:
                if self.progress[1 - core] > step:
                    self.deadlines.pop(step, None)
                else:
                    self.deadlines[step] = self.clock + 5
            both = min(self.progress)
            self.core.update(putin_state=int(both >= 1), move_state=int(both >= 2),
                             rotate_state=int(both >= 4))
            if both == 5:
                self.reset_assembly("四级装配成功")
        else:
            raise ValueError("装配操作与当前状态不符")

    def snapshot(self):
        def remaining(end):
            return max(0, math.ceil(end - self.clock))

        core = dict(self.core)
        if self.phase == "active":
            core["remain_time_all"] = remaining(self.total_deadline)
            if self.deadlines:
                core["remain_time_step"] = remaining(min(self.deadlines.values()))
        return {
            "techCoreMotionState": core,
            "assembly": {"phase": self.phase, "result": self.result,
                         "next": [(self.STEPS + ("已确认",))[n] for n in self.progress]},
            "blind": {team: remaining(end) for team, end in self.blind_until.items()},
        }
