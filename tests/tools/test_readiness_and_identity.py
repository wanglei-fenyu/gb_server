"""安全、离线的就绪判定与进程身份识别用例（不启动/不停止任何真实服务）。

运行：python -m unittest discover -s tests/tools -v
"""
from __future__ import annotations

import importlib
import os
import socket
import sys
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools"))

readiness = importlib.import_module("readiness")
quick_start = importlib.import_module("quick_start")


def rows(*labels: str) -> list[dict]:
    return [{"label": label, "ports": {"tcp": 11100 + i, "kcp": 12100 + i}}
            for i, label in enumerate(labels)]


class CheckTests(unittest.TestCase):
    def test_ready_requires_listener_owned_by_recorded_pid(self):
        table = {(socket.AF_INET, "127.0.0.1", 11100): 4242}
        r = readiness.check(rows("svc"), {"svc": {"pid": 4242}}, "",
                            table=table, alive=lambda pid: True, identity=lambda e: True)
        self.assertTrue(r[0].ready)

    def test_foreign_listener_is_busy_not_ready(self):
        table = {(socket.AF_INET, "127.0.0.1", 11100): 9999}
        r = readiness.check(rows("svc"), {"svc": {"pid": 4242}}, "",
                            table=table, alive=lambda pid: True, identity=lambda e: True)
        self.assertFalse(r[0].ready)
        self.assertIs(r[0].state, readiness.State.BUSY)
        self.assertEqual(r[0].owner_pid, 9999)

    def test_exited_process_is_terminal(self):
        r = readiness.check(rows("svc"), {"svc": {"pid": 4242}}, "",
                            table={}, alive=lambda pid: False, identity=lambda e: True)
        self.assertIs(r[0].state, readiness.State.EXITED)

    def test_reused_pid_identity_mismatch_is_not_ready(self):
        table = {(socket.AF_INET, "127.0.0.1", 11100): 4242}
        r = readiness.check(rows("svc"), {"svc": {"pid": 4242}}, "",
                            table=table, alive=lambda pid: True, identity=lambda e: False)
        self.assertFalse(r[0].ready)

    def test_udp_kcp_port_is_not_required_as_tcp_listener(self):
        # 只有 tcp 端口本应有监听；kcp(UDP) 不在 TCP 表里也不能判失败
        table = {(socket.AF_INET, "127.0.0.1", 11100): 4242}
        r = readiness.check(rows("svc"), {"svc": {"pid": 4242}}, "",
                            table=table, alive=lambda pid: True, identity=lambda e: True)
        self.assertTrue(r[0].ready)

    def test_unknown_when_system_table_unavailable(self):
        r = readiness.check(rows("svc"), {"svc": {"pid": 4242}}, "",
                            table=None, alive=lambda pid: True, identity=lambda e: True)
        self.assertIs(r[0].state, readiness.State.UNKNOWN)
        self.assertFalse(r[0].ready)


class EnsureTests(unittest.TestCase):
    def test_retries_exited_process_and_keeps_busy_reported(self):
        svc_rows = rows("a", "b")
        entries = {"a": {"pid": 1}, "b": {"pid": 2}}
        state = {"a_pid": 1, "spawned": 0}

        def table_fn():
            # a 的端口由新 pid 监听；b 的端口被外部进程占用
            return {(socket.AF_INET, "127.0.0.1", 11100): state["a_pid"],
                    (socket.AF_INET, "127.0.0.1", 11101): 7777}

        def alive(pid):
            return pid != 1  # 旧 a 已退出

        def spawn(row):
            state["spawned"] += 1
            state["a_pid"] = 50
            return {"pid": 50, "exe": "/bin/true"}

        saved = []
        results = readiness.ensure(
            svc_rows, entries, Path("unused"),
            spawn=spawn, save=saved.append,
            timeout=0.05, retries=2, adv="",
            table_fn=table_fn, alive=alive, identity=lambda e: True)
        by_label = {r.label: r for r in results}
        self.assertEqual(state["spawned"], 1)
        self.assertIn("a", by_label)
        self.assertTrue(by_label["a"].ready)
        # BUSY 的 b 不能被“重试结果覆盖丢失”，必须仍以 BUSY 报告
        self.assertIn("b", by_label)
        self.assertIs(by_label["b"].state, readiness.State.BUSY)
        self.assertEqual(saved and saved[-1]["a"]["pid"], 50)

    def test_busy_port_is_never_stopped_or_retried(self):
        stopped = []
        results = readiness.ensure(
            rows("svc"), {"svc": {"pid": 4242}}, Path("unused"),
            spawn=lambda row: self.fail("busy port must not be retried"),
            save=lambda data: None,
            timeout=0.05, retries=2, adv="",
            table_fn=lambda: {(socket.AF_INET, "127.0.0.1", 11100): 5555},
            alive=lambda pid: True, identity=lambda e: True,
            stop=lambda e: stopped.append(e) or True)
        self.assertIs(results[0].state, readiness.State.BUSY)
        self.assertEqual(stopped, [])


class IdentityTests(unittest.TestCase):
    def test_current_process_identity_roundtrip(self):
        pid = os.getpid()
        token = quick_start._linux_identity(pid) if not quick_start.IS_WIN else quick_start._win_identity(pid)
        self.assertIsNotNone(token)
        self.assertTrue(quick_start._process_identity({"pid": pid, "process_identity": token}))
        wrong = token + 1 if isinstance(token, int) else token + "x"
        self.assertFalse(quick_start._process_identity({"pid": pid, "process_identity": wrong}))
        self.assertFalse(quick_start._process_identity({"pid": pid, "process_identity": None, "exe": "/nonexistent"}))


if __name__ == "__main__":
    unittest.main()
