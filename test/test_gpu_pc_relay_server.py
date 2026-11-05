#!/usr/bin/env python3
"""gpu_pc_relay_server.py のコントローラー部分の単体テスト（標準ライブラリのみ。実機・SSH・ネットワーク不要）

  python3 -m unittest -v test_gpu_pc_relay_server

起床後の猶予（min_awake_seconds）、保留スリープ、新しいリクエストによる取り消し、
WoLの再送、API起動待ち、TCP接続による生存確認などを確認する。
"""

import asyncio
import os
import socket
import tempfile
import time
import unittest
from unittest import mock

import gpu_pc_relay_server as r


class FakePC:
    """GPU PC の代わり。ssh の疎通は up、スリープ指示の回数は sleep_calls で表す"""

    def __init__(self):
        self.up = True
        self.sleep_calls = 0
        self.last_cmd = None


class FakeResult:
    returncode = 0
    stderr = ""


def make_controller(min_awake=0.4, sleep_mode="relay"):
    cfg = r.Config()
    cfg.ssh_user = "u"
    cfg.min_awake_seconds = min_awake  # テストのため、小数秒も指定できる
    cfg.sleep_mode = sleep_mode
    cfg.max_keepalive_seconds = 0
    pc = FakePC()
    ctrl = r.GPUPCController(cfg)
    ctrl._probe_sync = lambda: pc.up
    ctrl._probe_api_sync = lambda: True
    ctrl.set_awake(True)  # 起床時刻 = 今

    def fake_run(*args, **kwargs):
        pc.sleep_calls += 1
        pc.last_cmd = args[0]
        pc.up = False  # スリープ指示を受けて停止する
        return FakeResult()

    patcher = mock.patch.object(r.subprocess, "run", fake_run)
    patcher.start()
    return ctrl, pc, patcher


async def wait_until(cond, timeout=3.0):
    deadline = time.time() + timeout
    while not cond():
        if time.time() > deadline:
            raise AssertionError("condition not met in time")
        await asyncio.sleep(0.01)


class DeferredSleepTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.patchers = []

    def tearDown(self):
        for p in self.patchers:
            p.stop()

    def make(self, **kw):
        ctrl, pc, patcher = make_controller(**kw)
        self.patchers.append(patcher)
        return ctrl, pc

    async def test_sleep_deferred_until_min_awake(self):
        ctrl, pc = self.make(min_awake=0.4)
        start = time.time()
        outcome = await ctrl.request_sleep()
        self.assertEqual(outcome, "done")
        self.assertGreaterEqual(time.time() - start, 0.35, "猶予が終わる前にスリープした")
        self.assertEqual(pc.sleep_calls, 1)

    async def test_not_deferred_after_grace(self):
        ctrl, pc = self.make(min_awake=0.1)
        await asyncio.sleep(0.15)
        start = time.time()
        self.assertEqual(await ctrl.request_sleep(), "done")
        self.assertLess(time.time() - start, 0.5)
        self.assertEqual(pc.sleep_calls, 1)

    async def test_no_grace_when_zero(self):
        ctrl, pc = self.make(min_awake=0)
        self.assertEqual(await ctrl.request_sleep(), "done")
        self.assertEqual(pc.sleep_calls, 1)

    async def test_already_asleep_is_immediate(self):
        ctrl, pc = self.make(min_awake=3600)
        ctrl.set_awake(False)
        self.assertEqual(await ctrl.request_sleep(), "done")
        self.assertEqual(pc.sleep_calls, 0)

    async def test_sleep_ssh_records_new_host_keys(self):
        # 生存確認が ssh でなくなったので、初回接続のホスト鍵は、スリープ指示の ssh が記録する
        ctrl, pc = self.make(min_awake=0)
        self.assertEqual(await ctrl.request_sleep(), "done")
        cmd = pc.last_cmd
        self.assertIn("StrictHostKeyChecking=accept-new", cmd)
        self.assertIn("BatchMode=yes", cmd)
        self.assertEqual(cmd[-2], "u@kubuntu.lan")
        self.assertEqual(cmd[-1], "sudo systemctl suspend || sudo systemctl sleep")

    async def test_canceled_by_new_request(self):
        ctrl, pc = self.make(min_awake=5)
        task = asyncio.create_task(ctrl.request_sleep())
        await wait_until(lambda: ctrl.has_pending_sleep)

        ctrl.begin_request()  # GPU PC を使う新しいリクエスト
        try:
            outcome = await asyncio.wait_for(task, 2)
        finally:
            ctrl.end_request()
        self.assertEqual(outcome, "canceled")
        self.assertEqual(pc.sleep_calls, 0, "取り消し後にスリープ指示が送られた")
        self.assertFalse(ctrl.has_pending_sleep)
        self.assertTrue(ctrl.is_awake)

    async def test_canceled_by_wake(self):
        ctrl, pc = self.make(min_awake=5)
        task = asyncio.create_task(ctrl.request_sleep())
        await wait_until(lambda: ctrl.has_pending_sleep)

        status, _ = await r.admin_wake(ctrl)
        self.assertEqual(status, 200)
        self.assertEqual(await asyncio.wait_for(task, 2), "canceled")
        self.assertEqual(pc.sleep_calls, 0)

    async def test_concurrent_requests_share_one_pending_sleep(self):
        ctrl, pc = self.make(min_awake=0.3)
        outcomes = await asyncio.gather(*(ctrl.request_sleep() for _ in range(3)))
        self.assertEqual(outcomes, ["done"] * 3)
        self.assertEqual(pc.sleep_calls, 1)

    async def test_client_disconnect_keeps_pending_sleep(self):
        # curl -m で投げっぱなしにしても、猶予が終わればスリープする
        ctrl, pc = self.make(min_awake=0.5)
        task = asyncio.create_task(ctrl.request_sleep())
        await wait_until(lambda: ctrl.has_pending_sleep)
        task.cancel()  # クライアントの切断に相当
        with self.assertRaises(asyncio.CancelledError):
            await task
        self.assertTrue(ctrl.has_pending_sleep)
        await wait_until(lambda: pc.sleep_calls == 1)

    async def test_idle_sleep_respects_min_awake(self):
        ctrl, pc = self.make(min_awake=0.4)
        await asyncio.sleep(0.05)
        self.assertFalse(await ctrl.sleep_if_idle(), "猶予中にアイドルスリープした")
        await asyncio.sleep(0.45)
        self.assertTrue(await ctrl.sleep_if_idle())
        self.assertEqual(pc.sleep_calls, 1)

    async def test_grace_restarts_after_reawake(self):
        ctrl, _ = self.make(min_awake=0.3)
        await asyncio.sleep(0.35)
        self.assertEqual(ctrl.grace_remaining(), 0)
        ctrl.set_awake(False)
        ctrl.set_awake(True)  # 寝て、また起きた（監視が検知した場合も同じ経路）
        self.assertGreater(ctrl.grace_remaining(), 0.2)

    async def test_awake_seconds(self):
        ctrl, _ = self.make(min_awake=10)
        await asyncio.sleep(0.1)
        self.assertGreaterEqual(ctrl.awake_seconds(), 0.1)
        ctrl.set_awake(False)
        self.assertIsNone(ctrl.awake_seconds())


class AdminTests(unittest.IsolatedAsyncioTestCase):
    def setUp(self):
        self.patchers = []

    def tearDown(self):
        for p in self.patchers:
            p.stop()

    def make(self, **kw):
        ctrl, pc, patcher = make_controller(**kw)
        self.patchers.append(patcher)
        return ctrl, pc

    async def test_sleep_returns_502_with_message_when_canceled(self):
        ctrl, _ = self.make(min_awake=5)
        task = asyncio.create_task(r.admin_sleep(ctrl))
        await wait_until(lambda: ctrl.has_pending_sleep)
        ctrl.begin_request()
        try:
            status, body = await asyncio.wait_for(task, 2)
        finally:
            ctrl.end_request()
        self.assertEqual(status, 502)
        self.assertIn("canceled", body["error"])

    async def test_sleep_200_after_grace(self):
        ctrl, _ = self.make(min_awake=0.2)
        status, body = await r.admin_sleep(ctrl)
        self.assertEqual((status, body["message"]), (200, "GPU PC is asleep"))

    async def test_sleep_409_when_in_flight_even_during_grace(self):
        ctrl, pc = self.make(min_awake=5)
        ctrl.begin_request()
        try:
            status, _ = await r.admin_sleep(ctrl)
        finally:
            ctrl.end_request()
        self.assertEqual(status, 409)
        self.assertEqual(pc.sleep_calls, 0)

    async def test_sleep_501_in_external_mode(self):
        ctrl, pc = self.make(min_awake=0, sleep_mode="external")
        status, _ = await r.admin_sleep(ctrl, force=True)
        self.assertEqual(status, 501)
        self.assertFalse(await ctrl.sleep_if_idle())
        self.assertEqual(pc.sleep_calls, 0)

    async def test_status_fields(self):
        ctrl, _ = self.make(min_awake=30)
        status, body = r.admin_status(ctrl.config, ctrl)
        self.assertEqual(status, 200)
        self.assertEqual(body["min_awake_seconds"], 30)
        self.assertFalse(body["sleep_pending"])
        self.assertGreaterEqual(body["awake_seconds"], 0)
        ctrl.set_awake(False)
        self.assertIsNone(r.admin_status(ctrl.config, ctrl)[1]["awake_seconds"])


# ------------------------------------------------------------------
# 起動処理: WoL の再送・API 起動待ち
# ------------------------------------------------------------------

class WakeFlowTests(unittest.IsolatedAsyncioTestCase):
    """時刻で SSH / API の応答を切り替える偽の GPU PC を使って、起動処理の動きを確認する"""

    def make(self, ssh_at=0.0, api_at=0.0, boot_timeout=3.0, wol_interval=0.1, wait_for_api=True):
        cfg = r.Config()
        cfg.ssh_user = "u"
        cfg.boot_timeout_seconds = boot_timeout
        cfg.wol_interval_seconds = wol_interval
        cfg.wait_for_api = wait_for_api
        ctrl = r.GPUPCController(cfg)
        ctrl._boot_poll = 0.02
        self.t0 = time.time()
        self.wol = []
        ctrl._probe_sync = lambda: time.time() - self.t0 >= ssh_at
        ctrl._probe_api_sync = lambda: time.time() - self.t0 >= api_at
        ctrl._send_wol_sync = lambda: self.wol.append(time.time() - self.t0)
        return ctrl

    async def test_wol_is_resent_until_reachable(self):
        ctrl = self.make(ssh_at=0.45, wol_interval=0.1)
        self.assertTrue(await ctrl.wake_gpu_pc())
        self.assertGreaterEqual(len(self.wol), 3, f"再送されていない: {self.wol}")
        self.assertLessEqual(len(self.wol), 7)
        self.assertTrue(ctrl.is_awake)

    async def test_no_resend_when_interval_is_zero(self):
        ctrl = self.make(ssh_at=0.3, wol_interval=0)
        self.assertTrue(await ctrl.wake_gpu_pc())
        self.assertEqual(len(self.wol), 1)

    async def test_no_wol_when_already_reachable(self):
        ctrl = self.make(ssh_at=0)
        self.assertTrue(await ctrl.wake_gpu_pc())
        self.assertEqual(self.wol, [], "起動済みなのにWoLを送った")

    async def test_times_out_and_returns_false(self):
        ctrl = self.make(ssh_at=999, boot_timeout=0.35, wol_interval=0.1)
        self.assertFalse(await ctrl.wake_gpu_pc())
        self.assertGreaterEqual(len(self.wol), 3)
        self.assertFalse(ctrl.is_awake)
        self.assertFalse(ctrl.is_waking, "失敗後も起動処理中のままになっている")

    async def test_wol_failure_on_first_send_fails_fast(self):
        ctrl = self.make(ssh_at=999, boot_timeout=5)

        def boom():
            raise ValueError("bad MAC")
        ctrl._send_wol_sync = boom
        start = time.time()
        self.assertFalse(await ctrl.wake_gpu_pc())
        self.assertLess(time.time() - start, 1.0, "MAC不正などの設定ミスで、待ち続けている")

    async def test_waits_for_api_after_ssh(self):
        ctrl = self.make(ssh_at=0.05, api_at=0.4)
        start = time.time()
        self.assertTrue(await ctrl.wake_gpu_pc())
        self.assertGreaterEqual(time.time() - start, 0.35, "APIが応答する前に起動完了とした")
        self.assertEqual(len(self.wol), 1, "SSHが開いたあとにWoLを再送している")
        self.assertTrue(ctrl._api_wait_done)

    async def test_wait_for_api_disabled(self):
        ctrl = self.make(ssh_at=0.05, api_at=999, wait_for_api=False)
        start = time.time()
        self.assertTrue(await ctrl.wake_gpu_pc())
        self.assertLess(time.time() - start, 0.4)

    async def test_api_never_ready_proceeds_after_boot_timeout(self):
        ctrl = self.make(ssh_at=0.05, api_at=999, boot_timeout=0.4)
        start = time.time()
        self.assertTrue(await ctrl.wake_gpu_pc())
        self.assertGreaterEqual(time.time() - start, 0.35)
        # 待つのをやめた後のリクエストは、もう待たない
        start = time.time()
        self.assertTrue(await ctrl.wake_gpu_pc())
        self.assertLess(time.time() - start, 0.1)

    async def test_hot_path_waits_for_api_within_boot_window(self):
        # 監視がPCの起動を検知したが、APIはまだ（電源ボタンで起こした場合など）
        ctrl = self.make(api_at=0.3, boot_timeout=3.0)
        ctrl.set_awake(True)
        start = time.time()
        self.assertTrue(await ctrl.wake_gpu_pc())
        self.assertGreaterEqual(time.time() - start, 0.25)
        start = time.time()
        self.assertTrue(await ctrl.wake_gpu_pc())
        self.assertLess(time.time() - start, 0.1)

    async def test_hot_path_does_not_wait_after_boot_window(self):
        ctrl = self.make(api_at=999, boot_timeout=1.0)
        ctrl.set_awake(True)
        ctrl._awake_since = time.time() - 10  # 起床から十分に時間がたっている（APIが落ちているだけ）
        start = time.time()
        self.assertTrue(await ctrl.wake_gpu_pc())
        self.assertLess(time.time() - start, 0.1, "起動窓を過ぎたのに待っている")

    async def test_concurrent_wakers_share_one_boot(self):
        ctrl = self.make(ssh_at=0.3, wol_interval=0.1)
        results = await asyncio.gather(*(ctrl.wake_gpu_pc() for _ in range(4)))
        self.assertEqual(results, [True] * 4)
        self.assertLessEqual(len(self.wol), 6, f"起動処理が重複している: {self.wol}")


class MonitorTests(unittest.TestCase):
    def make(self):
        cfg = r.Config()
        cfg.ssh_user = "u"
        ctrl = r.GPUPCController(cfg)
        self.ssh_up = True
        self.api_up = False
        ctrl._probe_sync = lambda: self.ssh_up
        ctrl._probe_api_sync = lambda: self.api_up
        return ctrl

    def test_detects_wake_and_then_api(self):
        ctrl = self.make()
        ctrl._check_once()
        self.assertTrue(ctrl.is_awake)
        self.assertFalse(ctrl._api_wait_done)
        self.api_up = True
        ctrl._check_once()
        self.assertTrue(ctrl._api_wait_done)

    def test_detects_pc_going_to_sleep(self):
        ctrl = self.make()
        ctrl._check_once()
        self.ssh_up = False
        ctrl._check_once()
        self.assertFalse(ctrl.is_awake)
        self.assertFalse(ctrl._api_wait_done)

    def test_does_not_probe_api_when_wait_is_disabled(self):
        ctrl = self.make()
        ctrl.config.wait_for_api = False
        ctrl._probe_api_sync = lambda: self.fail("APIを確認してはいけない")
        ctrl._check_once()
        self.assertTrue(ctrl.is_awake)

    def test_skips_while_waking(self):
        ctrl = self.make()
        with ctrl._lock:
            ctrl._waking = True
        ctrl._check_once()
        self.assertFalse(ctrl.is_awake, "起動処理中に、監視が状態を書き換えた")

    def test_set_awake_resets_api_state(self):
        ctrl = self.make()
        ctrl.set_awake(True)
        ctrl._api_wait_done = True
        ctrl.set_awake(False)
        self.assertFalse(ctrl._api_wait_done)
        ctrl.set_awake(True)
        self.assertFalse(ctrl._api_wait_done)


# ------------------------------------------------------------------
# TCP接続による生存確認 / WoL パケット
# ------------------------------------------------------------------

class ProbeTests(unittest.TestCase):
    def test_tcp_probe_follows_port_state(self):
        listener = socket.socket()
        listener.bind(("127.0.0.1", 0))
        listener.listen(1)
        port = listener.getsockname()[1]
        cfg = r.Config()
        cfg.gpu_host = "127.0.0.1"
        cfg.ssh_port = port
        cfg.api_port = port
        ctrl = r.GPUPCController(cfg)
        ctrl._probe_timeout = 1.0
        try:
            self.assertTrue(ctrl._probe_sync())
            self.assertTrue(ctrl._probe_api_sync())
        finally:
            listener.close()
        self.assertFalse(ctrl._probe_sync())
        self.assertFalse(ctrl._probe_api_sync())

    def test_probe_does_not_spawn_processes(self):
        cfg = r.Config()
        cfg.gpu_host = "127.0.0.1"
        ctrl = r.GPUPCController(cfg)
        ctrl._probe_timeout = 0.2
        with mock.patch.object(r.subprocess, "run", side_effect=AssertionError("ssh を起動してはいけない")):
            self.assertFalse(ctrl._probe_sync())

    def test_wol_packet_is_a_magic_packet(self):
        receiver = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        receiver.bind(("127.0.0.1", 0))
        receiver.settimeout(2)
        port = receiver.getsockname()[1]
        cfg = r.Config()
        cfg.mac_address = "00:11:22:33:44:55"
        cfg.wol_broadcast = f"127.0.0.1:{port}"
        ctrl = r.GPUPCController(cfg)
        try:
            with mock.patch.object(r, "HAS_WOL", False):
                ctrl._send_wol_sync()
            data, _ = receiver.recvfrom(2048)
        finally:
            receiver.close()
        mac = bytes.fromhex("001122334455")
        self.assertEqual(data, b"\xff" * 6 + mac * 16)


class WakeConfigTests(unittest.TestCase):
    def test_defaults(self):
        cfg = r.Config()
        self.assertEqual(cfg.boot_timeout_seconds, 120)
        self.assertEqual(cfg.wol_interval_seconds, 10)
        self.assertTrue(cfg.wait_for_api)
        self.assertEqual(cfg.wol_broadcast, "255.255.255.255:9")

    def test_load(self):
        with tempfile.NamedTemporaryFile("w", suffix=".yaml", delete=False) as f:
            f.write("gpu_pc:\n  boot_timeout_seconds: 45\n  wol_interval_seconds: 5\n"
                    "  wait_for_api: false\n  wol_broadcast: 192.168.1.255:7\n")
        try:
            cfg = r.Config(f.name)
        finally:
            os.unlink(f.name)
        self.assertEqual((cfg.boot_timeout_seconds, cfg.wol_interval_seconds), (45, 5))
        self.assertFalse(cfg.wait_for_api)
        self.assertEqual(r.parse_host_port(cfg.wol_broadcast, 9), ("192.168.1.255", 7))

    def test_parse_host_port(self):
        self.assertEqual(r.parse_host_port("192.168.1.255", 9), ("192.168.1.255", 9))
        self.assertEqual(r.parse_host_port("192.168.1.255:7", 9), ("192.168.1.255", 7))

    def test_validation(self):
        cfg = r.Config()
        cfg.ssh_user = "u"
        cfg.validate()
        for attr, value in (("boot_timeout_seconds", 0), ("wol_interval_seconds", -1), ("wol_broadcast", "x:99999")):
            bad = r.Config()
            bad.ssh_user = "u"
            setattr(bad, attr, value)
            with self.assertRaises(ValueError, msg=attr):
                bad.validate()

    def test_ssh_user_is_only_required_in_relay_mode(self):
        cfg = r.Config()
        with self.assertRaises(ValueError):
            cfg.validate()  # relay モード（既定）では必須
        cfg.sleep_mode = "external"
        cfg.validate()  # 生存確認はTCP接続なので、PC側に任せるモードでは不要


class ConfigTests(unittest.TestCase):
    def test_default_and_load(self):
        self.assertEqual(r.Config().min_awake_seconds, 120)
        with tempfile.NamedTemporaryFile("w", suffix=".yaml", delete=False) as f:
            f.write("relay:\n  min_awake_seconds: 45\n")
        try:
            cfg = r.Config(f.name)
        finally:
            os.unlink(f.name)
        self.assertEqual(cfg.min_awake_seconds, 45)

    def test_negative_is_invalid_and_zero_is_allowed(self):
        cfg = r.Config()
        cfg.ssh_user = "u"
        cfg.min_awake_seconds = 0
        cfg.validate()
        cfg.min_awake_seconds = -1
        with self.assertRaises(ValueError):
            cfg.validate()


if __name__ == "__main__":
    unittest.main()
