"""Sends this computer's CPU, memory and GPU load to the desk display on the local network.

Windows only, standard library only. Reads load percentages and nothing else.

  pythonw pc_stats.py            run in the background
  python  pc_stats.py --verbose  print what is sent
  python  pc_stats.py --install  start at every sign-in (current user) and start now
  python  pc_stats.py --remove   undo --install

Broadcasts until the display answers, then sends to it directly.
"""

import argparse
import ctypes
import os
import socket
import subprocess
import sys
import threading
import time
from ctypes import wintypes
from pathlib import Path

PORT = 18600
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


class Link:
    """Finds the display by broadcasting from every local address, then talks to it alone."""

    def __init__(self):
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
                    data, address = sock.recvfrom(64)
                except OSError:  # nothing waiting, or "port unreachable" from an old address
                    break
                if data == b"xixdesk1" and address[1] == PORT:
                    self.display, self.heard = (sock, address), now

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
    cpu, gpu, link = Cpu(), Gpu(), Link()
    gpu.start()
    while True:
        time.sleep(INTERVAL)
        data = message(cpu.load(), memory_load(), gpu.load)
        link.send(data, time.monotonic())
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
