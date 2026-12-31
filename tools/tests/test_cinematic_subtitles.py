import importlib.util
from pathlib import Path
import tempfile
import unittest


spec = importlib.util.spec_from_file_location(
    "cinematic_subtitles", Path(__file__).resolve().parents[1] / "cinematic_subtitles.py"
)
subtitles = importlib.util.module_from_spec(spec)
spec.loader.exec_module(subtitles)


class Subtitles(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.base = Path(temp.name)
        self.reel = {
            "fps": 48, "preRoll": 84, "settleFrames": 18,
            "shots": [{"frames": 48}, {"frames": 48}],
            "speakerColors": {"LAB": "#ABCD12"},
            "subtitles": [
                {"start": 0.125, "end": 1.25, "speaker": "LAB", "text": "A & B\n<now>"},
                {"start": 1.25, "end": 2, "text": r"{\pos(0,0)}"},
            ],
        }

    def test_delivery_clock_and_plain_text(self):
        file = self.base / "scene.vtt"
        subtitles.export(self.reel, file)
        vtt = file.read_text(encoding="utf-8")
        self.assertIn("00:00:00.125 --> 00:00:01.250\nLAB\nA &amp; B\n&lt;now&gt;", vtt)
        self.assertIn("00:00:01.250 --> 00:00:02.000", vtt)

    def test_styled_track(self):
        file = self.base / "scene.ass"
        subtitles.export(self.reel, file, 16 / 9)
        ass = file.read_text(encoding="utf-8")
        self.assertIn("PlayResX: 1920", ass)
        self.assertIn(r"\c&H12CDAB&}LAB\N", ass)
        self.assertIn(r"A & B\N{\rDialogue}<now>", ass)
        self.assertNotIn(r"{\pos(", ass)
        self.assertEqual(ass.count("Dialogue: 0,"), 2)
        self.assertIn(",1,3.2,2,2,", ass)
        self.reel["subtitleBox"] = True
        subtitles.export(self.reel, file)
        boxed = file.read_text(encoding="utf-8")
        self.assertIn("&H47000000", boxed)
        self.assertIn(",3,1,0,2,", boxed)
        self.assertEqual(boxed.count(r"\xbord14\ybord0"), 4)
        self.assertEqual(boxed.count(r"\N{\fs5\bord0}\h\N"), 2)
        self.assertEqual(boxed.count("Dialogue: 0,"), 2)
        self.reel["subtitleBox"] = "false"
        with self.assertRaises(ValueError):
            subtitles.validate(self.reel)

    def test_invalid_or_unrepresentable(self):
        file = self.base / "scene.ass"
        for change in ({"start": 1}, {"end": 3}, {"start": float("nan")},
                       {"text": " "}, {"speaker": "one\ntwo"}, {"start": 1.999}):
            with self.subTest(change=change), self.assertRaises(ValueError):
                reel = dict(self.reel, subtitles=[
                    self.reel["subtitles"][0], dict(self.reel["subtitles"][1], **change)
                ])
                subtitles.export(reel, file)
        self.assertFalse(file.exists())

    def test_optional_track(self):
        del self.reel["subtitles"]
        file = self.base / "empty.vtt"
        subtitles.export(self.reel, file)
        self.assertEqual(file.read_text(encoding="utf-8"), "WEBVTT\n\n")
