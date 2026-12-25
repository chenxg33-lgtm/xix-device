import socket
import sys
import time
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "pc_stats"))
import pc_stats  # noqa: E402


class PcStatsTest(unittest.TestCase):
    def test_loads(self):
        self.assertEqual(pc_stats.message(23, 61, -1), b"xixpc1 23 61 -1")
        self.assertEqual(pc_stats.cpu_load(75, 80, 20), 25)
        self.assertEqual(pc_stats.cpu_load(0, 0, 0), 0)
        self.assertEqual(pc_stats.gpu_load("7\n42\n"), 42)
        self.assertEqual(pc_stats.gpu_load("[N/A]\n"), -1)

    def test_finds_loses_and_finds_the_display(self):
        display = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        display.bind(("127.0.0.1", 0))
        display.settimeout(2)
        self.addCleanup(display.close)
        port = display.getsockname()[1]
        link = pc_stats.Link()
        with mock.patch.object(pc_stats, "PORT", port), mock.patch.object(
                pc_stats.socket, "gethostbyname_ex", return_value=("", [], ["127.0.0.1"])):
            link.send(b"a", 100.0)
            self.assertIsNone(link.display)
            (sock,) = link.sockets.values()
            display.sendto(b"noise", sock.getsockname())
            display.sendto(b"xixdesk1", sock.getsockname())
            time.sleep(0.05)
            link.send(b"b", 102.0)
            self.assertEqual(link.display[1], ("127.0.0.1", port))
            self.assertEqual(display.recv(64), b"b")
            link.send(b"c", 102.0 + pc_stats.LOST_AFTER + 1)
            self.assertIsNone(link.display)
        sock.close()


if __name__ == "__main__":
    unittest.main()
