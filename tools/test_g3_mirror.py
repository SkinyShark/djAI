"""Offline device selection tests. Run python3 -m unittest discover -s tools."""
import subprocess
import unittest
from unittest.mock import Mock, patch

import g3_mirror as mirror


class MirrorForwardTests(unittest.TestCase):
    def forward(self, rows, serial=None, rc=0):
        listing = subprocess.CompletedProcess(
            [], rc, "List of devices attached\n" + rows, "server error" if rc else "")
        with patch.object(subprocess, "run", side_effect=[
            listing, subprocess.CompletedProcess([], 0, "", ""),
        ]) as run:
            ok, info = mirror.setup_adb_forward("adb", serial, 15900)
        return ok, info, [call.args[0] for call in run.call_args_list]

    def test_multiple_online_devices_require_serial(self):
        ok, info, calls = self.forward("phone\tdevice\ngoggles\tdevice\n")
        self.assertFalse(ok)
        self.assertIn("--serial", info)
        self.assertEqual(calls, [["adb", "devices"]])

    def test_single_online_device_ignores_offline_and_unauthorized(self):
        ok, info, calls = self.forward("a offline\nb unauthorized\ngoggles device\n")
        self.assertTrue(ok)
        self.assertEqual(info, "goggles")
        self.assertEqual(calls[-1], ["adb", "-s", "goggles", "forward", "tcp:15900", "tcp:5900"])

    def test_explicit_selection_with_two_devices(self):
        ok, info, calls = self.forward("phone device\ngoggles device\n", "goggles")
        self.assertTrue(ok)
        self.assertEqual(info, "goggles")
        self.assertEqual(calls[-1][1:3], ["-s", "goggles"])

    def test_missing_pinned_device_or_failed_listing_never_forwards(self):
        for serial, rc in [("goggles", 0), (None, 1)]:
            with self.subTest(serial=serial, rc=rc):
                ok, _, calls = self.forward("phone device\ngoggles offline\n", serial, rc)
                self.assertFalse(ok)
                self.assertEqual(len(calls), 1)

    def test_shutdown_without_forward_leaves_other_sessions_alone(self):
        controller = mirror.MirrorController(Mock(no_adb=False), None, None, "adb")
        controller.client = mirror.MirrorClient(
            "127.0.0.1", 15900, False, 30, 84, controller.stats, Mock(), "adb")
        with patch.object(mirror, "setup_adb_forward", return_value=(False, "waiting")), \
             patch.object(mirror, "remove_adb_forward") as remove:
            controller.client.start()
            controller.shutdown()
            remove.assert_not_called()

    def test_stop_during_setup_cleans_up_the_selected_device_once(self):
        client = mirror.MirrorClient(
            "127.0.0.1", 15900, False, 30, 84, mirror.StreamStats(), Mock(), "adb")

        def finish_setup(*args):
            client._stop.set()
            return True, "goggles"

        with patch.object(mirror, "setup_adb_forward", side_effect=finish_setup), \
             patch.object(mirror, "remove_adb_forward") as remove, \
             patch.object(mirror.socket, "create_connection") as connect:
            client._run()
            connect.assert_not_called()
            remove.assert_called_once_with("adb", "goggles", 15900)
