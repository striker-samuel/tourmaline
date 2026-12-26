"""GPU-free tests for first-run project setup orchestration."""
from __future__ import annotations

from pathlib import Path
import subprocess
import tempfile
import unittest
from unittest.mock import patch
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tools import setup_wizard


class SetupWizardTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.project = self.root / "Demo"
        self.exe = self.root / "Project.exe"
        self.exe.write_bytes(b"native CLI placeholder")

    def test_project_only_by_default_and_with_legacy_flag(self):
        for extra in ([], ["--mode", "none"]):
            with self.subTest(extra=extra), patch.object(
                    setup_wizard, "create_project", return_value=self.project) as create:
                args = ["--name", "Demo", "--path", str(self.project),
                        "--project-exe", str(self.exe)]
                self.assertEqual(setup_wizard.main(args + extra), 0)
                create.assert_called_once_with("Demo", str(self.project), str(self.exe))

    def test_native_init_creates_project_scaffold(self):
        def native_init(command, **kwargs):
            self.assertEqual(command[1:], ["init", "--project", str(self.project.resolve()),
                                           "--name", "Demo"])
            self.project.mkdir()
            (self.project / "project.tourproj").write_text("guid=native-owned\n")
            return subprocess.CompletedProcess(command, 0, stdout="")

        with patch.object(subprocess, "run", side_effect=native_init) as run:
            project = setup_wizard.create_project("Demo", self.project, self.exe)
        run.assert_called_once()
        self.assertEqual(project, self.project.resolve())
        self.assertTrue((project / "content").is_dir())
        for name in ("project.tourproj", "game.tourrecipe", "README.md", ".gitignore"):
            self.assertTrue((project / name).is_file(), name)

    def test_terminal_only_prompts_for_project_settings(self):
        with patch("builtins.input", side_effect=["Demo", str(self.project), ""]), patch.object(
                setup_wizard, "create_project", return_value=self.project) as create:
            self.assertEqual(setup_wizard.main(["--terminal"]), 0)
            create.assert_called_once_with("Demo", str(self.project), None)

    def test_retired_modes_fail_before_project_creation(self):
        for mode in ("local", "remote"):
            with self.subTest(mode=mode), patch.object(setup_wizard, "create_project") as create, \
                    self.assertRaises(SystemExit) as error:
                setup_wizard.main(["--name", "Demo", "--path", str(self.project), "--mode", mode])
            self.assertEqual(error.exception.code, 2)
            create.assert_not_called()

    def test_missing_native_tool_leaves_destination_untouched(self):
        with self.assertRaisesRegex(setup_wizard.project_init.InitError, "executable"):
            setup_wizard.create_project("Demo", self.project, self.root / "missing.exe")
        self.assertFalse(self.project.exists())


if __name__ == "__main__":
    unittest.main()
