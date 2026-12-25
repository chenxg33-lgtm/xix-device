"""Talks to the board through scripts/pc_stats, which is already connected to it."""
import collections
import socket
import struct
import threading
import time
import zlib

import numpy as np

LOCAL = ("127.0.0.1", 18601)
MIC_MAGIC = b"xixmic1\0"
SAMPLES = 320
CHUNK = 1024


class Board(threading.Thread):
    def __init__(self, address=LOCAL):
        super().__init__(daemon=True)
        self.address = address
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.settimeout(0.2)
        self.lock = threading.Lock()
        self.recording = False  # asks the board to send its microphone over Wi-Fi
        self.model = None
        self.install = "none"  # none, offered, sending, done, failed
        self.percent = 0
        self.seen = self.mic_seen = 0.0
        self.last = None
        self.sound = collections.deque()

    @property
    def connected(self):
        return time.monotonic() - self.seen < 12

    @property
    def mic(self):
        return time.monotonic() - self.mic_seen < 1

    def offer(self, model):
        with self.lock:
            self.model, self.install, self.percent = model, "offered", 0

    def withdraw(self):
        with self.lock:
            self.model, self.install = None, "none"

    def read(self):
        """The samples that arrived since the last call."""
        blocks = []
        while self.sound:
            blocks.append(self.sound.popleft())
        return np.concatenate(blocks) if blocks else np.empty(0, np.int16)

    def send(self, data):
        try:
            self.sock.sendto(data, self.address)
        except OSError:
            pass

    def run(self):
        told = 0.0
        while True:
            now = time.monotonic()
            if now - told >= 1:
                told = now
                self.send(b"xixrec1" if self.recording else b"hello")
                with self.lock:
                    if self.model and self.install in ("offered", "sending"):
                        self.send(b"xixmdl1 offer %d %08x"
                                  % (len(self.model), zlib.crc32(self.model)))
            try:
                data = self.sock.recv(2048)
            except OSError:  # nothing came, or the helper is not running
                time.sleep(0.01)
                continue
            self.handle(data, time.monotonic())

    def handle(self, data, now):
        self.seen = now
        if data.startswith(MIC_MAGIC) and len(data) == 12 + SAMPLES * 2:
            (number,) = struct.unpack_from("<I", data, 8)
            self.mic_seen = now
            if self.recording:
                missing = 0 if self.last is None else number - self.last - 1
                if 0 < missing <= 10:  # lost on the way: keep the timing
                    self.sound.append(np.zeros(missing * SAMPLES, np.int16))
                self.sound.append(np.frombuffer(data, "<i2", SAMPLES, 12))
            self.last = number
        elif data.startswith(b"xixmdl1 "):
            words = data.split()
            with self.lock:
                if self.model is None:
                    return
                if words[1] == b"get" and len(words) == 3 and words[2].isdigit():
                    at = int(words[2])
                    self.install, self.percent = "sending", 100 * at // len(self.model)
                    self.send(b"xixmdl2\0" + struct.pack("<I", at) + self.model[at:at + CHUNK])
                elif words[1] == b"done":
                    self.install, self.percent, self.model = "done", 100, None
                elif words[1] == b"failed":
                    self.install, self.model = "failed", None
