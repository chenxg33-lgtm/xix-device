"""Sends this computer's CPU, memory and GPU load to the desk display on the local network, and
plays the display's microphone into a virtual sound cable.

Windows only, standard library only. Sends load percentages, the computer's name and whether there
is a sound cable, nothing else.

Programs can record the microphone when VB-CABLE (https://vb-audio.com/Cable/) is installed: choose
"CABLE Output" as the microphone and switch the microphone on, on the display.

  pythonw pc_stats.py            run in the background
  python  pc_stats.py --verbose  print what is sent
  python  pc_stats.py --install  start at every sign-in (current user) and start now
  python  pc_stats.py --remove   undo --install

Broadcasts until the display answers, then sends to it directly.
"""

import argparse
import ctypes
import os
import re
import select
import socket
import struct
import subprocess
import sys
import threading
import time
from ctypes import wintypes
from pathlib import Path

PORT = 18600
LOCAL_PORT = 18601  # for the wake word trainer on this computer, see Relay
MIC_MAGIC = b"xixmic1\0"
MIC_BYTES = 640  # 20 ms of 16 kHz 16-bit mono
CABLE = "CABLE Input"
INTERVAL = 2.0
LOST_AFTER = 15.0
NO_WINDOW = 0x08000000
RUN_KEY = r"Software\Microsoft\Windows\CurrentVersion\Run"
RUN_NAME = "XixPcStats"


def message(cpu, memory, gpu):
    return ("xixpc1 %d %d %d" % (cpu, memory, gpu)).encode("ascii")


class Cpu:
    """Busy share since the last call. Kernel time as Windows reports it includes idle time."""

    def __init__(self):
        self.last = self.times()

    @staticmethod
    def times():
        idle, kernel, user = wintypes.FILETIME(), wintypes.FILETIME(), wintypes.FILETIME()
        ctypes.windll.kernel32.GetSystemTimes(
            ctypes.byref(idle), ctypes.byref(kernel), ctypes.byref(user))
        return [(t.dwHighDateTime << 32) | t.dwLowDateTime for t in (idle, kernel, user)]

    def load(self):
        now = self.times()
        idle, kernel, user = (b - a for a, b in zip(self.last, now))
        self.last = now
        return cpu_load(idle, kernel, user)


def cpu_load(idle, kernel, user):
    total = kernel + user
    return min(100, max(0, round(100 * (total - idle) / total))) if total > 0 else 0


class MemoryStatus(ctypes.Structure):
    _fields_ = [("dwLength", ctypes.c_uint32), ("dwMemoryLoad", ctypes.c_uint32)] + [
        (name, ctypes.c_uint64)
        for name in ("total", "free", "total_page", "free_page", "total_virtual", "free_virtual",
                     "free_extended")
    ]


def memory_load():
    status = MemoryStatus(dwLength=ctypes.sizeof(MemoryStatus))
    ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(status))
    return int(status.dwMemoryLoad)


class PowerStatus(ctypes.Structure):
    _fields_ = [(name, ctypes.c_uint8) for name in ("ac", "battery", "percent", "saver")] + [
        ("life", ctypes.c_uint32), ("full_life", ctypes.c_uint32)]


def on_battery():
    status = PowerStatus()
    ctypes.windll.kernel32.GetSystemPowerStatus(ctypes.byref(status))
    return status.ac == 0


def gpu_load(line):
    """The busiest GPU of one nvidia-smi answer, -1 when it cannot tell."""
    values = [int(v) for v in line.split() if v.isdigit()]
    return min(100, max(values)) if values else -1


class Gpu(threading.Thread):
    """Asks nvidia-smi off the main loop, because it can take a second."""

    def __init__(self):
        super().__init__(daemon=True)
        self.load = -1

    def run(self):
        while True:
            # Asking wakes a sleeping laptop GPU, so leave it alone on battery.
            if on_battery():
                self.load = -1
                time.sleep(30)
                continue
            try:
                done = subprocess.run(
                    ["nvidia-smi", "--query-gpu=utilization.gpu", "--format=csv,noheader,nounits"],
                    capture_output=True, text=True, timeout=10, creationflags=NO_WINDOW)
                self.load = gpu_load(done.stdout)
            except FileNotFoundError:
                self.load = -1
                return
            except (OSError, subprocess.SubprocessError):
                self.load = -1
            time.sleep(INTERVAL)


def introduction(cable, name):
    name = re.sub(r"[^A-Za-z0-9-]", "", name)[:16] or "PC"
    return ("xixpc2 %d %s" % (cable, name)).encode("ascii")


class MicPlayer:
    """Turns numbered packets into a steady stream for an output of 20 ms blocks."""

    LEAD = 8  # blocks of silence that hide uneven arrival over Wi-Fi
    LIMIT = 25  # more than this waiting is delay; the two clocks drift apart slowly
    SILENCE = bytes(MIC_BYTES)

    def __init__(self, output):
        self.output = output
        self.last = None
        self.heard = 0.0

    def packet(self, data, now):
        if len(data) != 12 + MIC_BYTES or not data.startswith(MIC_MAGIC):
            return
        (sequence,) = struct.unpack_from("<I", data, 8)
        fresh = self.last is None or now - self.heard > 1
        if not fresh and 0 <= self.last - sequence < 50:
            return  # late or repeated
        missing = 0 if fresh else sequence - self.last - 1
        self.last, self.heard = sequence, now
        waiting = self.output.waiting()
        if waiting >= self.LIMIT:
            return
        silent = self.LEAD if waiting == 0 else missing if 0 < missing <= 5 else 0
        for _ in range(silent):
            self.output.write(self.SILENCE)
        self.output.write(data[12:])

    def tick(self, now):
        if self.last is not None and now - self.heard > 2:
            self.last = None
            self.output.close()


class WaveFormat(ctypes.Structure):
    _pack_ = 1
    _fields_ = [("tag", ctypes.c_uint16), ("channels", ctypes.c_uint16),
                ("rate", ctypes.c_uint32), ("bytes_per_second", ctypes.c_uint32),
                ("block", ctypes.c_uint16), ("bits", ctypes.c_uint16), ("extra", ctypes.c_uint16)]


class WaveHeader(ctypes.Structure):
    _fields_ = [("data", ctypes.c_void_p), ("length", ctypes.c_uint32),
                ("recorded", ctypes.c_uint32), ("user", ctypes.c_size_t),
                ("flags", ctypes.c_uint32), ("loops", ctypes.c_uint32),
                ("next", ctypes.c_void_p), ("reserved", ctypes.c_size_t)]


class WaveOutCaps(ctypes.Structure):
    _pack_ = 1
    _fields_ = [("manufacturer", ctypes.c_uint16), ("product", ctypes.c_uint16),
                ("version", ctypes.c_uint32), ("name", ctypes.c_wchar * 32),
                ("formats", ctypes.c_uint32), ("channels", ctypes.c_uint16),
                ("reserved", ctypes.c_uint16), ("support", ctypes.c_uint32)]


class CableOutput:
    """The playing end of the virtual sound cable, opened while there is something to play."""

    DONE = 1

    def __init__(self):
        self.winmm = ctypes.WinDLL("winmm")
        handle, size = ctypes.c_void_p, ctypes.c_uint32
        self.winmm.waveOutOpen.argtypes = [
            ctypes.POINTER(handle), size, ctypes.POINTER(WaveFormat), ctypes.c_size_t,
            ctypes.c_size_t, size]
        self.winmm.waveOutGetDevCapsW.argtypes = [
            ctypes.c_size_t, ctypes.POINTER(WaveOutCaps), size]
        for name in ("waveOutPrepareHeader", "waveOutUnprepareHeader", "waveOutWrite"):
            getattr(self.winmm, name).argtypes = [handle, ctypes.POINTER(WaveHeader), size]
        self.winmm.waveOutReset.argtypes = self.winmm.waveOutClose.argtypes = [handle]
        self.handle = None
        self.blocks = []  # (header, buffer), oldest first

    def find(self):
        for index in range(self.winmm.waveOutGetNumDevs()):
            caps = WaveOutCaps()
            if (self.winmm.waveOutGetDevCapsW(index, ctypes.byref(caps), ctypes.sizeof(caps)) == 0
                    and caps.name.startswith(CABLE)):
                return index
        return None

    def waiting(self):
        while self.blocks and self.blocks[0][0].flags & self.DONE:
            header, _ = self.blocks.pop(0)
            self.winmm.waveOutUnprepareHeader(
                self.handle, ctypes.byref(header), ctypes.sizeof(header))
        return len(self.blocks)

    def write(self, data):
        if self.handle is None and not self.open():
            return
        buffer = ctypes.create_string_buffer(data, len(data))
        header = WaveHeader(data=ctypes.addressof(buffer), length=len(data))
        size = ctypes.sizeof(header)
        if self.winmm.waveOutPrepareHeader(self.handle, ctypes.byref(header), size) != 0:
            self.close()
            return
        self.blocks.append((header, buffer))
        if self.winmm.waveOutWrite(self.handle, ctypes.byref(header), size) != 0:
            self.close()  # the cable was removed; the next packet looks for it again

    def open(self):
        index = self.find()
        if index is None:
            return False
        handle = ctypes.c_void_p()
        layout = WaveFormat(1, 1, 16000, 32000, 2, 16, 0)
        if self.winmm.waveOutOpen(ctypes.byref(handle), index, ctypes.byref(layout), 0, 0, 0) != 0:
            return False
        self.handle = handle
        return True

    def close(self):
        if self.handle is None:
            return
        self.winmm.waveOutReset(self.handle)
        for header, _ in self.blocks:
            self.winmm.waveOutUnprepareHeader(
                self.handle, ctypes.byref(header), ctypes.sizeof(header))
        self.blocks.clear()
        self.winmm.waveOutClose(self.handle)
        self.handle = None


class Relay:
    """Lets the wake word trainer (scripts/wake_word) on this computer talk to the display, which
    only listens to one program. It hears what the display sends while it keeps saying hello."""

    ALLOWED = (b"xixmdl1 offer ", b"xixmdl2\0", b"xixrec1")

    def __init__(self, port=LOCAL_PORT):
        self.client, self.heard = None, 0.0
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            self.sock.bind(("127.0.0.1", port))
            self.sock.setblocking(False)
        except OSError:  # taken; everything else still works
            self.sock.close()
            self.sock = None

    def take(self, now):
        """What the trainer wants to send to the display."""
        out = []
        while self.sock:
            try:
                data, address = self.sock.recvfrom(2048)
            except BlockingIOError:
                break
            except OSError:  # the trainer was closed
                continue
            self.client, self.heard = address, now
            if data.startswith(self.ALLOWED):
                out.append(data)
        return out

    def give(self, data, now):
        if self.sock and self.client and now - self.heard < 5:
            try:
                self.sock.sendto(data, self.client)
            except OSError:
                pass


class Link:
    """Finds the display by broadcasting from every local address, then talks to it alone."""

    def __init__(self, mic=None, relay=None):
        self.mic = mic
        self.relay = relay
        self.sockets = {}
        self.display = None  # (socket, address)
        self.heard = 0.0
        self.scanned = 0.0

    def scan(self):
        try:
            found = set(socket.gethostbyname_ex(socket.gethostname())[2])
        except OSError:
            found = set()
        for address in set(self.sockets) - found:
            self.sockets.pop(address).close()
        for address in found - set(self.sockets):
            sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            try:
                sock.setsockopt(socket.SOL_SOCKET, socket.SO_BROADCAST, 1)
                sock.bind((address, 0))
                sock.setblocking(False)
                self.sockets[address] = sock
            except OSError:
                sock.close()

    def listen(self, now):
        for sock in self.sockets.values():
            while True:
                try:
                    data, address = sock.recvfrom(2048)
                except OSError:  # nothing waiting, or "port unreachable" from an old address
                    break
                if data == b"xixdesk1" and address[1] == PORT:
                    self.display, self.heard = (sock, address), now
                elif not self.display or address != self.display[1]:
                    continue
                elif self.mic:
                    self.mic.packet(data, now)
                if self.relay:
                    self.relay.give(data, now)

    def wait(self, seconds):
        """Plays what arrives until it is time to send again."""
        end = time.monotonic() + seconds
        while (left := end - time.monotonic()) > 0:
            if not self.sockets:
                time.sleep(left)
                return
            waiting = list(self.sockets.values())
            if self.relay and self.relay.sock:
                waiting.append(self.relay.sock)
            select.select(waiting, [], [], min(left, 0.5))
            now = time.monotonic()
            self.listen(now)
            for data in self.relay.take(now) if self.relay else ():
                if self.display:
                    self.send(data, now)
            if self.mic:
                self.mic.tick(now)

    def send(self, data, now):
        self.listen(now)
        if self.display and now - self.heard > LOST_AFTER:
            self.display = None
        if self.display is None and now - self.scanned > 10:
            self.scan()
            self.scanned = now
        targets = [self.display] if self.display else [
            (sock, ("255.255.255.255", PORT)) for sock in self.sockets.values()]
        for sock, address in targets:
            try:
                sock.sendto(data, address)
            except OSError:
                if self.display:
                    self.display = None


def only_instance():
    ctypes.windll.kernel32.CreateMutexW(None, False, "Local\\" + RUN_NAME)
    return ctypes.windll.kernel32.GetLastError() != 183  # ERROR_ALREADY_EXISTS


def install():
    import winreg

    python = Path(sys.executable).with_name("pythonw.exe")
    script = Path(__file__).resolve()
    with winreg.CreateKey(winreg.HKEY_CURRENT_USER, RUN_KEY) as key:
        winreg.SetValueEx(key, RUN_NAME, 0, winreg.REG_SZ, f'"{python}" "{script}"')
    subprocess.Popen([str(python), str(script)], creationflags=NO_WINDOW, close_fds=True)


def remove():
    import winreg

    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, RUN_KEY, 0, winreg.KEY_SET_VALUE) as key:
            winreg.DeleteValue(key, RUN_NAME)
    except FileNotFoundError:
        pass


def run(verbose):
    if not only_instance():
        return
    cable = CableOutput()
    cpu, gpu, link = Cpu(), Gpu(), Link(MicPlayer(cable), Relay())
    gpu.start()
    while True:
        link.wait(INTERVAL)
        data = message(cpu.load(), memory_load(), gpu.load)
        link.send(data, time.monotonic())
        link.send(introduction(cable.find() is not None, socket.gethostname()), time.monotonic())
        if verbose:
            print(data.decode(), "->", link.display[1][0] if link.display else "broadcast",
                  flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--install", action="store_true")
    group.add_argument("--remove", action="store_true")
    group.add_argument("--verbose", action="store_true")
    args = parser.parse_args()
    if os.name != "nt":
        sys.exit("Windows only")
    if args.install:
        install()
    elif args.remove:
        remove()
    else:
        run(args.verbose)


if __name__ == "__main__":
    main()
