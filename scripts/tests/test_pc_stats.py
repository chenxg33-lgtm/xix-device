import socket
import struct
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

    def test_introduction(self):
        self.assertEqual(pc_stats.introduction(True, "My PC_1"), b"xixpc2 1 MyPC1")
        self.assertEqual(pc_stats.introduction(False, "\u7535\u8111"), b"xixpc2 0 PC")

    def test_plays_the_microphone(self):
        class Output:
            blocks, left, closed = [], 0, False

            def waiting(self):
                return self.left

            def write(self, data):
                self.blocks.append(data)

            def close(self):
                self.closed = True

        def packet(sequence):
            return struct.pack("<8sI", pc_stats.MIC_MAGIC, sequence) + bytes([sequence % 256]) * 640

        output = Output()
        output.blocks = []
        mic = pc_stats.MicPlayer(output)
        played = lambda: [block[0] for block in output.blocks]  # noqa: E731
        mic.packet(b"noise", 0.0)
        mic.packet(packet(7), 0.0)
        self.assertEqual(played(), [0] * mic.LEAD + [7])
        output.left = 4
        mic.packet(packet(8), 0.02)
        mic.packet(packet(8), 0.03)  # repeated
        mic.packet(packet(10), 0.04)  # one lost
        self.assertEqual(played()[mic.LEAD + 1:], [8, 0, 10])
        output.left = mic.LIMIT
        mic.packet(packet(11), 0.06)
        self.assertEqual(len(output.blocks), mic.LEAD + 4)
        output.left = 4
        mic.packet(packet(1), 3.0)  # the display restarted
        self.assertEqual(played()[mic.LEAD + 4:], [1])
        mic.tick(4.0)
        self.assertFalse(output.closed)
        mic.tick(5.5)
        self.assertTrue(output.closed)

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
            # Windows also delivers the broadcast to a loopback address.
            received = display.recv(64)
            self.assertEqual(display.recv(64) if received == b"a" else received, b"b")
            link.send(b"c", 102.0 + pc_stats.LOST_AFTER + 1)
            self.assertIsNone(link.display)
        sock.close()


if __name__ == "__main__":
    unittest.main()
