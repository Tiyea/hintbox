import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

HELPER = Path(__file__).resolve().parents[1] / "hintbox-focused-pids"


class FocusTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        fake = Path(self.temp.name) / "hyprctl"
        fake.write_text(
            "#!/bin/sh\n"
            '[ "$*" = "activewindow -j" ] || exit 3\n'
            'printf "%s" "$MOCK_WINDOW"\n'
        )
        fake.chmod(0o700)
        self.window = dict(mapped=True, hidden=False, pid=42, address="0x1af",
                           **{"class": "Brave Browser"}, at=[-100, 2], size=[800, 600])

    def query(self, data):
        env = {**os.environ, "PATH": self.temp.name + ":" + os.environ["PATH"],
               "MOCK_WINDOW": data}
        return subprocess.run(["python3", str(HELPER)], env=env, text=True,
                              capture_output=True, check=False)

    def test_returns_exact_active_window(self):
        job = self.query(json.dumps(self.window))
        self.assertEqual(job.returncode, 0)
        self.assertEqual(job.stdout, "42\tBrave Browser\t-100\t2\t800\t600\t0x1af\n")

    def test_no_active_window_gives_no_candidate(self):
        for state in ("{}", "", "{", "[]", "null"):
            with self.subTest(state=state):
                job = self.query(state)
                self.assertEqual((job.returncode, job.stdout), (1, ""))

    def test_rejects_ambiguous_or_malformed_window(self):
        for key, value in (("hidden", True), ("mapped", False), ("pid", 0),
                           ("address", "unknown"), ("class", "tab\tin\tclass"),
                           ("size", [-1, 640]), ("at", ["-10", 2])):
            with self.subTest(key=key):
                job = self.query(json.dumps({**self.window, key: value}))
                self.assertEqual((job.returncode, job.stdout), (1, ""))


if __name__ == "__main__":
    unittest.main()
