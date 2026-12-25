import array
import importlib.util
import pathlib
import tempfile
import unittest
import wave

PATH = pathlib.Path(__file__).parents[1] / "wake_word" / "record.py"
SPEC = importlib.util.spec_from_file_location("wake_record", PATH)
record = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(record)


class SessionTest(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.TemporaryDirectory()
        self.addCleanup(self.folder.cleanup)
        self.session = record.Session(
            [("near", 1.0, "a", ""), ("room", 1.0, "b", "")], self.folder.name)
        self.loud = array.array("h", [5000] * record.RATE)
        self.silence = array.array("h", [0] * record.RATE)

    def test_one_file_per_prompt(self):
        self.assertIsNone(self.session.feed(self.loud[:100]))
        self.assertEqual(self.session.feed(self.loud), "next")
        self.assertEqual(self.session.feed(self.silence), "next")  # the room may be silent
        self.assertIsNone(self.session.step)
        names = sorted(path.name for path in pathlib.Path(self.folder.name).iterdir())
        self.assertEqual(names, ["001-near.wav", "002-room.wav"])
        with wave.open(str(pathlib.Path(self.folder.name) / names[0])) as sound:
            self.assertEqual((sound.getframerate(), sound.getnchannels()), (record.RATE, 1))
            self.assertEqual(sound.getnframes(), record.RATE + 100)

    def test_silent_prompt_is_repeated_and_then_given_up(self):
        results = [self.session.feed(self.silence) for _ in range(3)]
        self.assertEqual(results, ["again", "again", "stuck"])
        self.assertEqual(self.session.saved, 0)

    def test_names_become_safe_folders(self):
        self.assertEqual(record.folder_name(" 妈妈 "), "妈妈")
        self.assertEqual(record.folder_name("../a:b"), "ab")
        self.assertEqual(record.folder_name(""), "someone")


if __name__ == "__main__":
    unittest.main()
