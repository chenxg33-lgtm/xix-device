"""Records the user saying the wake word, with large prompts that can be read from across the room.

Windows, standard library only. Switch the board's microphone on first, then run:

    python record.py --out C:/somewhere/private

The board's USB microphone is used when it is there, otherwise the Wi-Fi one ("CABLE Output").
Nothing is recorded before "Start" is pressed. Each prompt becomes one 16 kHz mono WAV file.
Recordings are personal: never commit them.
"""
import argparse
import array
import ctypes
import pathlib
import re
import sys
import time
import wave

RATE = 16000
BLOCK = RATE // 20  # 50 ms
DEVICES = ("Iris Desk Mic", "CABLE Output")
DONE = 1  # WHDR_DONE
QUIET_PEAK = 300  # a prompt that never got louder than this was not heard


def prompts(word):
    """(group, seconds, headline, hint) in the order they are shown."""
    plan = [
        ("near", 10, "坐在平时的位置，正常说"),
        ("far", 8, "站远一点，两三米外"),
        ("fast", 5, "说快一点，随口一喊"),
        ("soft", 5, "小声一点"),
    ]
    steps = [(name, 3.0, word, f"{hint}（{i + 1}/{count}）")
             for name, count, hint in plan for i in range(count)]
    steps.append(("talk", 60.0, "随便聊一分钟", "说什么都行，别说到这个名字"))
    steps.append(("room", 15.0, "安静 15 秒", "不用说话，录一下房间的声音"))
    return steps


class WaveFormat(ctypes.Structure):
    _pack_ = 1
    _fields_ = [("tag", ctypes.c_uint16), ("channels", ctypes.c_uint16),
                ("rate", ctypes.c_uint32), ("bytes_per_second", ctypes.c_uint32),
                ("block_align", ctypes.c_uint16), ("bits", ctypes.c_uint16),
                ("extra", ctypes.c_uint16)]


class WaveInCaps(ctypes.Structure):
    _pack_ = 1
    _fields_ = [("manufacturer", ctypes.c_uint16), ("product", ctypes.c_uint16),
                ("version", ctypes.c_uint32), ("name", ctypes.c_wchar * 32),
                ("formats", ctypes.c_uint32), ("channels", ctypes.c_uint16),
                ("reserved", ctypes.c_uint16)]


class WaveHeader(ctypes.Structure):
    _fields_ = [("data", ctypes.c_void_p), ("length", ctypes.c_uint32),
                ("recorded", ctypes.c_uint32), ("user", ctypes.c_size_t),
                ("flags", ctypes.c_uint32), ("loops", ctypes.c_uint32),
                ("next", ctypes.c_void_p), ("reserved", ctypes.c_size_t)]


class Microphone:
    """Reads a Windows recording device by polling, one block at a time."""

    def __init__(self):
        self.winmm = ctypes.WinDLL("winmm")
        handle, size = ctypes.c_void_p, ctypes.c_uint32
        self.winmm.waveInOpen.argtypes = [
            ctypes.POINTER(handle), size, ctypes.POINTER(WaveFormat), ctypes.c_size_t,
            ctypes.c_size_t, size]
        self.winmm.waveInGetDevCapsW.argtypes = [
            ctypes.c_size_t, ctypes.POINTER(WaveInCaps), size]
        for name in ("waveInPrepareHeader", "waveInUnprepareHeader", "waveInAddBuffer"):
            getattr(self.winmm, name).argtypes = [handle, ctypes.POINTER(WaveHeader), size]
        for name in ("waveInStart", "waveInReset", "waveInClose"):
            getattr(self.winmm, name).argtypes = [handle]
        self.handle = None
        self.blocks = []  # (header, buffer), oldest first

    def find(self):
        names = {}
        for index in range(self.winmm.waveInGetNumDevs()):
            caps = WaveInCaps()
            if self.winmm.waveInGetDevCapsW(index, ctypes.byref(caps), ctypes.sizeof(caps)) == 0:
                names[index] = caps.name
        for wanted in DEVICES:
            for index, name in names.items():
                if wanted in name:
                    return index, name
        return None

    def open(self):
        found = self.find()
        if found is None:
            return None
        layout = WaveFormat(1, 1, RATE, RATE * 2, 2, 16, 0)
        handle = ctypes.c_void_p()
        if self.winmm.waveInOpen(ctypes.byref(handle), found[0], ctypes.byref(layout), 0, 0,
                                 0) != 0:
            return None
        self.handle = handle
        return found[1]

    def start(self):
        for _ in range(20):
            buffer = (ctypes.c_int16 * BLOCK)()
            header = WaveHeader(data=ctypes.addressof(buffer), length=ctypes.sizeof(buffer))
            size = ctypes.sizeof(header)
            self.winmm.waveInPrepareHeader(self.handle, ctypes.byref(header), size)
            self.winmm.waveInAddBuffer(self.handle, ctypes.byref(header), size)
            self.blocks.append((header, buffer))
        if self.winmm.waveInStart(self.handle) != 0:
            raise OSError("the microphone does not start")

    def read(self):
        """Samples recorded since the last call."""
        samples = array.array("h")
        while self.blocks and self.blocks[0][0].flags & DONE:
            header, buffer = self.blocks.pop(0)
            samples.extend(buffer[:header.recorded // 2])
            header.flags &= ~DONE
            if self.winmm.waveInAddBuffer(self.handle, ctypes.byref(header),
                                          ctypes.sizeof(header)) == 0:
                self.blocks.append((header, buffer))
        return samples

    def close(self):
        if self.handle is None:
            return
        self.winmm.waveInReset(self.handle)
        for header, _ in self.blocks:
            self.winmm.waveInUnprepareHeader(
                self.handle, ctypes.byref(header), ctypes.sizeof(header))
        self.blocks.clear()
        self.winmm.waveInClose(self.handle)
        self.handle = None


def peak(samples):
    return max((abs(value) for value in samples), default=0)


def folder_name(who):
    """A person's name as a folder, whatever was typed."""
    return re.sub(r"[^\w-]", "", who).strip("_")[:20] or "someone"


class Session:
    """Cuts the incoming sound into one file per prompt. Prompts that stayed silent come again."""

    def __init__(self, steps, folder):
        self.steps = list(steps)
        self.folder = pathlib.Path(folder)
        self.position = 0
        self.saved = 0
        self.retries = 0
        self.samples = array.array("h")

    @property
    def step(self):
        return self.steps[self.position] if self.position < len(self.steps) else None

    def feed(self, samples):
        """Returns "next", "again" or "stuck" when a prompt ends, otherwise None."""
        if self.step is None:
            return None
        self.samples.extend(samples)
        group, seconds, _, _ = self.step
        if len(self.samples) < seconds * RATE:
            return None
        take, self.samples = self.samples, array.array("h")
        if group != "room" and peak(take) < QUIET_PEAK:
            self.retries += 1
            return "stuck" if self.retries >= 3 else "again"
        self.retries = 0
        self.saved += 1
        self.position += 1
        self.folder.mkdir(parents=True, exist_ok=True)
        with wave.open(str(self.folder / f"{self.saved:03d}-{group}.wav"), "wb") as out:
            out.setnchannels(1)
            out.setsampwidth(2)
            out.setframerate(RATE)
            out.writeframes(take.tobytes())
        return "next"


class Window:
    def __init__(self, word, folder):
        import tkinter

        self.folder = folder
        self.word = word
        self.microphone = Microphone()
        self.session = None
        self.root = tkinter.Tk()
        self.root.title("录唤醒词")
        self.root.configure(bg="black")
        self.root.geometry("1100x640")
        font = "Microsoft YaHei UI"
        self.head = tkinter.Label(self.root, bg="black", fg="white", font=(font, 72))
        self.head.pack(expand=True)
        self.hint = tkinter.Label(self.root, bg="black", fg="#9aa3b2", font=(font, 26))
        self.hint.pack()
        who = tkinter.Frame(self.root, bg="black")
        who.pack(pady=(24, 0))
        tkinter.Label(who, text="谁在录", bg="black", fg="#9aa3b2", font=(font, 18)).pack(
            side="left", padx=12)
        self.who = tkinter.Entry(who, font=(font, 18), width=12)
        self.who.insert(0, "我")
        self.who.pack(side="left")
        self.meter = tkinter.Canvas(self.root, height=16, bg="#222", highlightthickness=0)
        self.meter.pack(fill="x", padx=80, pady=30)
        self.button = tkinter.Button(self.root, text="开始", font=(font, 20), command=self.toggle)
        self.button.pack(pady=(0, 30))
        self.root.protocol("WM_DELETE_WINDOW", self.quit)
        self.show("准备好了吗", "先在板子上打开麦克风，再点「开始」")

    def show(self, head, hint):
        self.head.config(text=head)
        self.hint.config(text=hint)

    def toggle(self):
        if self.session is not None:
            self.finish("停下了", f"已录 {self.session.saved} 段，点「开始」会从头录一份新的")
            return
        name = self.microphone.open()
        if name is None:
            self.show("没找到麦克风", "在板子的「电脑」里点开麦克风，再点「开始」")
            return
        try:
            self.microphone.start()
        except OSError:
            self.microphone.close()
            self.show("麦克风打不开", "可能有别的程序占着，关掉再试")
            return
        self.session = Session(
            prompts(self.word),
            pathlib.Path(self.folder) / folder_name(self.who.get())
            / time.strftime("%Y%m%d-%H%M%S"))
        self.heard_at = time.monotonic()
        self.button.config(text="停止")
        self.prompt()
        self.root.after(50, self.tick)

    def prompt(self):
        _, _, head, hint = self.session.step
        self.show(head, hint)

    def tick(self):
        if self.session is None:
            return
        samples = self.microphone.read()
        if samples:
            self.heard_at = time.monotonic()
            width = self.meter.winfo_width() * min(1.0, peak(samples) / 12000)
            self.meter.delete("all")
            self.meter.create_rectangle(0, 0, width, 16, fill="#5ad78c", width=0)
        elif time.monotonic() - self.heard_at > 3:
            self.finish("没有声音进来", "看看板子的麦克风是不是关了，再点「开始」")
            return
        result = self.session.feed(samples)
        if result == "stuck":
            self.finish("听不到你说话", "看看板子的麦克风是不是关了，再点「开始」")
            return
        if self.session.step is None:
            self.finish("录完了，谢谢", "可以关掉这个窗口，再把板子的麦克风关掉")
            return
        if result is not None:
            self.prompt()
            if result == "again":
                self.hint.config(text="没听到，再说一遍")
            # A short blink shows that the next one is due, even when the words stay the same.
            self.head.config(fg="#5ad78c" if result == "next" else "#f0b04a")
            self.root.after(350, lambda: self.head.config(fg="white"))
        self.root.after(50, self.tick)

    def finish(self, head, hint):
        self.microphone.close()
        self.session = None
        self.button.config(text="开始")
        self.show(head, hint)

    def quit(self):
        self.microphone.close()
        self.root.destroy()


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--out", required=True, help="folder for the recordings")
    parser.add_argument("--word", default="艾瑞斯")
    parser.add_argument("--check", action="store_true",
                        help="only say which microphone would be used, without recording")
    args = parser.parse_args()
    if sys.platform != "win32":
        sys.exit("Windows only")
    if args.check:
        microphone = Microphone()
        found = microphone.find()
        print(f"microphone: {found[1]}" if found else "no microphone found")
        return
    Window(args.word, args.out).root.mainloop()


if __name__ == "__main__":
    main()
