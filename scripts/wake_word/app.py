"""Records a household saying the wake word, tunes the network to them and hands it to the board.

Opens a page in the browser. Everything stays on this computer: the page is only served to this
computer, and recordings go nowhere else. The board installs a network only after a tap on it.

    python app.py [--data FOLDER] [--no-browser]

Needs numpy, and scripts/pc_stats running. package.py makes a program that needs neither Python nor
an installation.
"""
import argparse
import http.server
import json
import os
import pathlib
import secrets
import sys
import threading
import time
import webbrowser

import numpy as np

import model
import session as recording
import tune
from board import Board

HERE = pathlib.Path(getattr(sys, "_MEIPASS", pathlib.Path(__file__).parent))
WORD = "艾瑞斯"
PORT = 18602
# Without a page the program ends. Browsers let a page in the background ask once a minute only.
UNWATCHED_SECONDS = 180


def default_data():
    return pathlib.Path(os.environ.get("LOCALAPPDATA", pathlib.Path.home())) / "IrisWakeWord"


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    # On Windows this would let a second copy take the port of the first.
    allow_reuse_address = os.name != "nt"


class App:
    def __init__(self, data, board):
        self.recordings = pathlib.Path(data) / "recordings"
        self.models = pathlib.Path(data) / "models"
        self.board = board
        self.lock = threading.RLock()
        self.session = None
        self.message = ""
        self.level = 0
        self.training = None  # {"share", "stop"}
        self.offered = None
        self.unwatched = 0  # seconds since the page last asked

    def second(self):
        """Called every second; False once the page has been closed for a while.

        Counting instead of comparing times: the computer may have been asleep.
        """
        with self.lock:
            self.unwatched = 0 if self.training else self.unwatched + 1
            return self.unwatched <= UNWATCHED_SECONDS

    # Recording

    def record(self, who):
        with self.lock:
            if self.session or self.training:
                return
            self.board.read()
            self.board.last = None
            self.message = ""
            self.session = recording.Session(WORD, who, self.recordings)
            self.board.recording = True

    def stop_recording(self, message=""):
        with self.lock:
            self.session = None
            self.board.recording = False
            self.level = 0
            self.message = message

    def listen(self):
        """Runs all the time; moves the recording on."""
        while True:
            time.sleep(0.05)
            with self.lock:
                if not self.session:
                    continue
                sound = self.board.read()
                if len(sound):
                    self.level = min(100, int(np.abs(sound.astype(np.int32)).max() / 60))
                    self.session.feed(sound)
                    if self.session.done:
                        self.stop_recording(f"录完了，谢谢 {self.session.who}。"
                                            "可以关掉板子的麦克风，再点「开始训练」。")

    # Training

    def train(self):
        with self.lock:
            if self.session or self.training:
                return
            self.message = ""
            self.training = {"share": 0.0, "stop": False}
        threading.Thread(target=self._train, daemon=True).start()

    def _train(self):
        state = self.training

        def progress(share):
            state["share"] = share
            return not state["stop"]

        try:
            layers, _ = model.load(HERE / "base.xwn")
            with np.load(HERE / "base.npz") as base:
                tuned, threshold, report = tune.tune(
                    layers, dict(base), *recording.recordings(self.recordings), progress)
            report["who"] = recording.people(self.recordings)
            report["when"] = time.strftime("%Y-%m-%d %H:%M")
            report["good"] = report["after"]["found"] >= report["before"]["found"]
            self.models.mkdir(parents=True, exist_ok=True)
            name = time.strftime("%Y%m%d-%H%M%S")
            model.save(self.models / f"{name}.xwn", tuned, threshold)
            (self.models / f"{name}.json").write_text(
                json.dumps(report, ensure_ascii=False, indent=1), encoding="utf-8")
            message = "训练好了，看看下面的结果再装。"
        except InterruptedError:
            message = "已停止，没有改动任何东西。"
        except ValueError:
            message = "能用的录音还不够，先录一遍再训练。"
        except Exception as error:  # shown to the user, who has no console
            message = f"训练出错：{error}"
        with self.lock:
            self.training, self.message = None, message

    def results(self):
        found = []
        for path in sorted(self.models.glob("*.json"), reverse=True)[:10]:
            if path.with_suffix(".xwn").is_file():
                found.append({"id": path.stem, **json.loads(path.read_text(encoding="utf-8"))})
        return found

    def install(self, name):
        path = self.models / f"{name}.xwn"
        # Only names that are listed, never a path.
        if any(result["id"] == name for result in self.results()):
            self.offered = name
            self.board.offer(path.read_bytes())

    def state(self):
        with self.lock:
            self.unwatched = 0
            return {
                "word": WORD, "board": self.board.connected, "mic": self.board.mic,
                "level": self.level, "message": self.message,
                "people": recording.people(self.recordings),
                "session": self.session.state() if self.session else None,
                "training": round(self.training["share"] * 100) if self.training else None,
                "results": self.results(),
                "install": {"state": self.board.install, "percent": self.board.percent,
                            "id": self.offered},
            }

    def act(self, action, body):
        if action == "record":
            self.record(str(body.get("who", "")))
        elif action == "stop":
            self.stop_recording("停下了，已录的都留着。")
        elif action == "train":
            self.train()
        elif action == "stop-training":
            if self.training:
                self.training["stop"] = True
        elif action == "install":
            self.install(str(body.get("id", "")))
        elif action == "withdraw":
            self.board.withdraw()
        elif action == "forget":
            with self.lock:
                if not self.session and not self.training:
                    recording.forget(self.recordings, str(body.get("who", "")))
                    self.message = "已删掉。已经训练好的结果里还有这份声音，要重新训练一次。"
        else:
            return False
        return True


def make_handler(app, token, port):
    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *args):
            pass

        def answer(self, code, body=b"", kind="application/json"):
            self.send_response(code)
            self.send_header("Content-Type", f"{kind}; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Security-Policy",
                             "default-src 'self' 'unsafe-inline'; frame-ancestors 'none'")
            self.end_headers()
            self.wfile.write(body)

        def allowed(self):
            """Other pages in the same browser must not be able to reach this one."""
            return (self.headers.get("Host") == f"127.0.0.1:{port}"
                    and secrets.compare_digest(self.headers.get("X-Token", ""), token))

        def do_GET(self):
            if self.path.split("?")[0] == "/" and self.headers.get("Host") == f"127.0.0.1:{port}":
                self.answer(200, (HERE / "page.html").read_bytes(), "text/html")
            elif self.path == "/api/state" and self.allowed():
                self.answer(200, json.dumps(app.state(), ensure_ascii=False).encode())
            else:
                self.answer(403 if self.path.startswith("/api/") else 404)

        def do_POST(self):
            size = int(self.headers.get("Content-Length") or 0)
            if not self.allowed() or size > 4096:
                self.answer(403)
                return
            try:
                body = json.loads(self.rfile.read(size) or b"{}")
            except ValueError:
                body = None
            known = isinstance(body, dict) and app.act(self.path.removeprefix("/api/"), body)
            self.answer(200 if known else 400, b"{}")

    return Handler


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--data", default=default_data())
    parser.add_argument("--no-browser", action="store_true")
    args = parser.parse_args()
    board = Board()
    app = App(args.data, board)
    token = secrets.token_urlsafe(16)
    data = pathlib.Path(args.data)
    data.mkdir(parents=True, exist_ok=True)
    note = data / "address.txt"
    try:
        server = Server(("127.0.0.1", PORT), None)
    except OSError:
        # Already running: show its page again.
        if note.is_file() and not args.no_browser:
            webbrowser.open(note.read_text(encoding="utf-8"))
        return
    server.RequestHandlerClass = make_handler(app, token, PORT)
    address = f"http://127.0.0.1:{PORT}/#{token}"
    note.write_text(address, encoding="utf-8")
    board.start()
    threading.Thread(target=app.listen, daemon=True).start()
    if args.no_browser:
        print(address, flush=True)
    else:
        webbrowser.open(address)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    while app.second():
        time.sleep(1)
    app.stop_recording()
    server.shutdown()


if __name__ == "__main__":
    main()
