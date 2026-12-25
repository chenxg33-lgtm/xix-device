"""Leads one person through the recordings and keeps what is good enough to learn from."""
import json
import pathlib
import re
import shutil
import time
import wave

import numpy as np

from features import RATE
from tune import speech_bounds

READY, SAY = 0.9, 2.6  # seconds: getting ready, and saying it
GROUPS = [
    ("near", 10, "坐在平时的位置，正常说"),
    ("far", 8, "站远一点，两三米外"),
    ("fast", 5, "说快一点，随口一喊"),
    ("soft", 5, "小声一点"),
]


def folder_name(who):
    """A person's name as a folder, whatever was typed."""
    return re.sub(r"[^\w-]", "", who).strip("_")[:20] or "someone"


def check_name(sound):
    """Why a recording of the name is no good, None when it is."""
    bounds = speech_bounds(sound)
    if bounds is None or np.abs(sound).max() < 250:
        return "没听到，再说一遍"
    start, end = bounds
    if end > len(sound) - RATE // 10:
        return "说晚了，看到变绿就说"
    if start < RATE // 10:
        return "说早了，等变绿再说"
    if not 0.3 * RATE <= end - start <= 1.8 * RATE:
        return "只说名字，再来一遍"
    if np.abs(sound).max() > 32000:
        return "太响了，离远一点再说"
    return None


def write_wave(path, sound):
    with wave.open(str(path), "wb") as out:
        out.setnchannels(1)
        out.setsampwidth(2)
        out.setframerate(RATE)
        out.writeframes(np.asarray(sound, "<i2").tobytes())


def read_wave(path):
    with wave.open(str(path), "rb") as source:
        return np.frombuffer(source.readframes(source.getnframes()), "<i2")


class Session:
    """feed() takes sound as it arrives; time is counted in samples, not on a clock."""

    def __init__(self, word, who, root):
        self.who = folder_name(who)
        self.folder = pathlib.Path(root) / self.who / time.strftime("%Y%m%d-%H%M%S")
        self.steps = [(name, SAY, word, f"{hint}（{number + 1}/{count}）")
                      for name, count, hint in GROUPS for number in range(count)]
        self.steps += [("talk", 60.0, "随便聊一分钟", "说什么都行，别说到这个名字"),
                       ("room", 10.0, "安静 10 秒", "不用说话，录一下房间的声音")]
        self.position = self.saved = 0
        self.note = ""
        self.sound = np.empty(0, np.int16)

    @property
    def done(self):
        return self.position >= len(self.steps)

    @property
    def speaking(self):
        return len(self.sound) >= READY * RATE

    def state(self):
        if self.done:
            return {"done": True, "saved": self.saved, "total": len(self.steps)}
        group, seconds, head, hint = self.steps[self.position]
        length = len(self.sound) / RATE - READY
        return {"done": False, "saved": self.saved, "total": len(self.steps), "head": head,
                "hint": hint, "note": self.note, "go": self.speaking,
                "left": max(0, round(seconds - max(0, length))) if seconds > 5 else None}

    def feed(self, sound):
        if self.done or len(sound) == 0:
            return
        self.sound = np.concatenate([self.sound, sound])
        group, seconds, _, _ = self.steps[self.position]
        if len(self.sound) < (READY + seconds) * RATE:
            return
        # The moment before "go" is kept: it shows whether the name was said too early.
        take = self.sound[int((READY - 0.3) * RATE):]
        self.sound = np.empty(0, np.int16)
        self.note = check_name(take) if group not in ("talk", "room") else None
        if self.note:
            return
        self.note = ""
        self.folder.mkdir(parents=True, exist_ok=True)
        self.saved += 1
        self.position += 1
        write_wave(self.folder / f"{self.saved:03d}-{group}.wav", take)
        if self.saved == 1:
            about = {"who": self.who, "when": time.strftime("%Y-%m-%d %H:%M"),
                     "for": "训练唤醒词，只存在这台电脑"}
            (self.folder / "about.json").write_text(
                json.dumps(about, ensure_ascii=False), encoding="utf-8")


def people(root):
    """[{who, names}] of everyone with recordings"""
    root = pathlib.Path(root)
    found = []
    for folder in sorted(root.iterdir()) if root.is_dir() else ():
        names = sum(1 for path in folder.glob("*/*.wav")
                    if path.stem.split("-")[-1] not in ("talk", "room"))
        if folder.is_dir() and names:
            found.append({"who": folder.name, "names": names})
    return found


def recordings(root):
    """(names, others, rooms), everybody's"""
    sorted_out = {"talk": [], "room": []}
    names = []
    for path in sorted(pathlib.Path(root).glob("*/*/*.wav")):
        sorted_out.get(path.stem.split("-")[-1], names).append(read_wave(path))
    return names, sorted_out["talk"], sorted_out["room"]


def forget(root, who):
    folder = pathlib.Path(root) / folder_name(who)
    if folder.is_dir():
        shutil.rmtree(folder)
