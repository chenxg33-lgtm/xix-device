"""The wake word trainer, and that it agrees with the firmware about what a network hears."""
import http.client
import json
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest
import zlib
from pathlib import Path
from unittest import mock

try:
    import numpy as np
except ImportError:
    raise unittest.SkipTest("numpy is not installed")

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "scripts/wake_word"), str(ROOT / "scripts/pc_stats")]
import app as trainer  # noqa: E402
import features  # noqa: E402
import model  # noqa: E402
import pc_stats  # noqa: E402
import session  # noqa: E402
import tune  # noqa: E402
from board import Board  # noqa: E402

RATE = features.RATE
LOUDNESS = """
#include <cstdio>
#include "audio/wake_words/wake_net.h"
int main(int, char** arg) {
    Loudness loudness;
    int16_t block[WakeNet::kHop];
    FILE* file = fopen(arg[1], "rb");
    while (fread(block, sizeof(block), 1, file) == 1) loudness.Feed(block);
    const auto levels = loudness.Measure();
    printf("%d %f %f", Loudness::Called(levels), levels.sound, levels.room);
}
"""

NATIVE = r"""
#include "audio/wake_words/wake_net.h"
#include <cstdio>
#include <vector>
std::vector<char> Read(const char* path) {
    std::vector<char> data;
    FILE* file = fopen(path, "rb");
    for (int c; (c = fgetc(file)) != EOF;) data.push_back(c);
    fclose(file);
    return data;
}
int main(int, char** argv) {
    auto model = Read(argv[1]), sound = Read(argv[2]);
    WakeNet net;
    if (!net.Load(reinterpret_cast<uint8_t*>(model.data()), model.size())) return 1;
    auto samples = reinterpret_cast<int16_t*>(sound.data());
    float score;
    for (size_t at = 0; at + WakeNet::kHop <= sound.size() / 2; at += WakeNet::kHop)
        if (net.Feed(samples + at, &score)) printf("%.5f\n", score);
}
"""


def random_network(rng, width=8):
    def layer(kind, *shape):
        outputs = shape[1] if kind == model.DEPTHWISE else shape[0]
        return model.quantize(kind, rng.normal(0, 0.3, shape), rng.normal(0, 0.1, outputs))

    return [layer(model.CONV, width, 5, features.BANDS),
            layer(model.DEPTHWISE, 7, width), layer(model.POINTWISE_ADD, width, 1, width),
            layer(model.POINTWISE, 4, 1, width), layer(model.POINTWISE, 1, 1, 4)]


def say(rng, seconds=session.READY + session.SAY, start=1.5, length=0.9, volume=2000):
    """A tone in place of a name, said into a quiet room."""
    sound = rng.normal(0, 40, int(seconds * RATE))
    at = np.arange(int(length * RATE))
    begin = int(start * RATE)
    sound[begin:begin + len(at)] += volume * np.sin(at * 0.2)
    return sound.astype(np.int16)


class NetworkTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name)
        self.rng = np.random.default_rng(0)

    def test_file_round_trip(self):
        layers = random_network(self.rng)
        model.save(self.folder / "a.xwn", layers, 3.5)
        loaded, threshold = model.load(self.folder / "a.xwn")
        self.assertEqual(threshold, 3.5)
        for before, after in zip(layers, loaded, strict=True):
            np.testing.assert_array_equal(before.weight, after.weight)
            np.testing.assert_array_equal(before.bias, after.bias)

    @unittest.skipUnless(shutil.which("g++"), "needs a C++ compiler")
    def test_firmware_gives_the_same_scores(self):
        (self.folder / "main.cc").write_text(NATIVE)
        program = self.folder / "native"
        subprocess.run(["g++", "-std=c++20", "-O2", f"-I{ROOT / 'main'}", "-o", program,
                        self.folder / "main.cc", ROOT / "main/audio/wake_words/wake_net.cc"],
                       check=True)
        layers = random_network(self.rng)
        model.save(self.folder / "a.xwn", layers, 0)
        sound = say(self.rng, seconds=4)
        sound.astype("<i2").tofile(self.folder / "a.raw")
        native = subprocess.run([program, self.folder / "a.xwn", self.folder / "a.raw"],
                                capture_output=True, text=True, check=True).stdout.split()
        # The firmware's first frame ends with its second block of samples.
        first = 2 * features.HOP - features.FFT
        expected = model.run(layers, features.features(sound[first:]))[0, :, 0]
        self.assertGreater(len(expected), 50)
        np.testing.assert_allclose(np.array(native, float), expected[:len(native)], atol=2e-3)
        self.assertLessEqual(abs(len(native) - len(expected)), 1)
        # Cut short or changed files are refused.
        data = (self.folder / "a.xwn").read_bytes()
        for bad in (data[:-4], b"XWN2" + data[4:], data + bytes(4), b""):
            (self.folder / "bad.xwn").write_bytes(bad)
            self.assertEqual(subprocess.run(
                [program, self.folder / "bad.xwn", self.folder / "a.raw"]).returncode, 1)

    @unittest.skipUnless(shutil.which("g++"), "needs a C++ compiler")
    def test_loudness_over_the_room(self):
        (self.folder / "main.cc").write_text(LOUDNESS)
        program = self.folder / "loudness"
        subprocess.run(["g++", "-std=c++20", "-O2", f"-I{ROOT / 'main'}", "-o", program,
                        self.folder / "main.cc", ROOT / "main/audio/wake_words/wake_net.cc"],
                       check=True)

        def called(sound):
            (self.folder / "a.raw").write_bytes(sound.astype("<i2").tobytes())
            return tuple(map(float, subprocess.run([program, self.folder / "a.raw"], capture_output=True,
                                        text=True, check=True).stdout.split()))

        room = self.rng.normal(300, 40, 8 * features.RATE)  # the microphone has an offset
        now, sound, quiet = called(room)
        self.assertEqual(now, 0)
        self.assertTrue(38 < quiet < sound < 50)
        self.assertEqual(called(room[:features.RATE]), (0, 0, 0))
        # (how loud the room is, how loud the call is, whether it counts)
        for around, level, counts in ((40, 100, 0), (40, 300, 1), (400, 600, 0), (400, 1200, 1)):
            sound = self.rng.normal(300, around, 8 * features.RATE)
            sound[-12000:-5000] += self.rng.normal(0, level, 7000)
            self.assertEqual(called(sound)[0], counts, (around, level))


class SessionTest(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.root = Path(folder.name)
        self.rng = np.random.default_rng(0)

    def test_keeps_good_recordings_and_repeats_the_others(self):
        now = session.Session("名字", " 妈妈/ ", self.root)
        total = int((session.READY + session.SAY) * RATE)
        for bad in (self.rng.normal(0, 40, total).astype(np.int16),   # nothing said
                    say(self.rng, start=0.3), say(self.rng, start=2.7, length=0.8),
                    say(self.rng, length=0.1)):
            now.feed(bad)
            self.assertTrue(now.note)
            self.assertEqual(now.saved, 0)
        for block in np.array_split(say(self.rng), 50):  # as it arrives from the board
            now.feed(block)
        self.assertEqual((now.saved, now.note), (1, ""))
        self.assertEqual(session.people(self.root), [{"who": "妈妈", "names": 1}])
        names, others, rooms = session.recordings(self.root)
        self.assertEqual((len(names), others, rooms), (1, [], []))
        start, end = tune.speech_bounds(names[0])
        self.assertAlmostEqual((end - start) / RATE, 0.9, delta=0.1)
        session.forget(self.root, "妈妈")
        self.assertEqual(session.people(self.root), [])

    def test_names_become_safe_folders(self):
        for typed, folder in (("../a:b", "ab"), ("", "someone"), ("..", "someone")):
            self.assertEqual(session.folder_name(typed), folder)


class BoardTest(unittest.TestCase):
    def test_sound_and_model_pass_through_the_helper(self):
        display = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(display.close)
        display.bind(("127.0.0.1", 0))
        display.settimeout(3)
        relay = pc_stats.Relay(0)
        self.addCleanup(relay.sock.close)
        with mock.patch.object(pc_stats, "PORT", display.getsockname()[1]):
            link = pc_stats.Link(None, relay)
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            self.addCleanup(sock.close)
            sock.bind(("127.0.0.1", 0))
            sock.setblocking(False)
            link.sockets["127.0.0.1"] = sock
            link.display = (sock, display.getsockname())
            link.heard = time.monotonic()
            helper = threading.Thread(target=link.wait, args=(4,), daemon=True)
            helper.start()
            board = Board(relay.sock.getsockname())
            board.recording = True
            board.start()
            data, helper_address = display.recvfrom(2048)
            self.assertEqual(data, b"xixrec1")
            for number in (7, 8, 10):  # 9 is lost
                display.sendto(struct.pack("<8sI", b"xixmic1\0", number)
                               + np.full(320, number, "<i2").tobytes(), helper_address)
            time.sleep(0.3)
            sound = board.read()
            self.assertEqual(sorted(set(sound.tolist())), [0, 7, 8, 10])
            self.assertEqual(len(sound), 4 * 320)
            self.assertTrue(board.connected and board.mic)

            content = bytes(range(256)) * 10
            board.offer(content)
            while not (data := display.recv(2048)).startswith(b"xixmdl1 offer"):
                pass
            self.assertEqual(data, b"xixmdl1 offer 2560 %08x" % zlib.crc32(content))
            got = b""
            while len(got) < len(content):
                display.sendto(b"xixmdl1 get %d" % len(got), helper_address)
                while not (data := display.recv(2048)).startswith(b"xixmdl2\0"):
                    pass
                self.assertEqual(struct.unpack_from("<I", data, 8), (len(got),))
                got += data[12:]
            self.assertEqual(got, content)
            display.sendto(b"xixmdl1 done", helper_address)
            helper.join()
            self.assertEqual(board.install, "done")


class PageTest(unittest.TestCase):
    def test_ends_when_the_page_is_closed(self):
        with tempfile.TemporaryDirectory() as folder:
            app = trainer.App(folder, Board(("127.0.0.1", 9)))
            for _ in range(trainer.UNWATCHED_SECONDS):
                self.assertTrue(app.second())
            app.state()  # the page asks again
            self.assertTrue(app.second())
            app.training = {"share": 0, "stop": False}
            for _ in range(trainer.UNWATCHED_SECONDS * 2):
                self.assertTrue(app.second())
            app.training = None
            self.assertFalse(all(app.second() for _ in range(trainer.UNWATCHED_SECONDS + 1)))

    def test_only_answers_its_own_page(self):
        with tempfile.TemporaryDirectory() as folder:
            app = trainer.App(folder, Board(("127.0.0.1", 9)))
            server = trainer.Server(("127.0.0.1", 0), None)
            port = server.server_address[1]
            server.RequestHandlerClass = trainer.make_handler(app, "secret", port)
            threading.Thread(target=server.serve_forever, daemon=True).start()
            self.addCleanup(server.server_close)
            self.addCleanup(server.shutdown)

            def ask(method, path, headers, body=None):
                connection = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
                connection.request(method, path, body, headers)
                answer = connection.getresponse()
                return answer.status, answer.read()

            self.assertEqual(ask("GET", "/", {})[0], 200)
            self.assertEqual(ask("GET", "/api/state", {})[0], 403)
            self.assertEqual(ask("GET", "/", {"Host": "evil.example"})[0], 404)
            own = {"X-Token": "secret"}
            state = json.loads(ask("GET", "/api/state", own)[1])
            self.assertEqual((state["people"], state["session"]), ([], None))
            self.assertEqual(ask("POST", "/api/record", {}, "{}")[0], 403)
            self.assertEqual(ask("POST", "/api/record", own, '{"who": "a"}')[0], 200)
            self.assertIsNotNone(app.session)
            self.assertEqual(ask("POST", "/api/unknown", own, "{}")[0], 400)
            app.install("../../secret")
            self.assertEqual(app.board.install, "none")


if __name__ == "__main__":
    unittest.main()
