#!/usr/bin/env python3
"""Tests for tools/check_boundary.py, on a throwaway git repository.

Run: python tests/tools/test_check_boundary.py
"""

from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tools"))

import check_boundary  # noqa: E402

MAIN = """int setup() {
	int a = 1;
	return a;
}

void show() {
	display_server->show_window();
}
"""


def git(repo: Path, *args: str) -> str:
    return subprocess.run(["git", *args], cwd=repo, check=True, capture_output=True, text=True).stdout.strip()


class BoundaryTests(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.repo = Path(self.tmp.name)
        git(self.repo, "init", "-q")
        git(self.repo, "config", "user.email", "test@example.invalid")
        git(self.repo, "config", "user.name", "test")
        (self.repo / "main").mkdir()
        (self.repo / "main" / "main.cpp").write_text(MAIN, newline="\n")
        (self.repo / "scene").mkdir()
        (self.repo / "scene" / "node.cpp").write_text("void f() {}\n", newline="\n")
        (self.repo / "editor").mkdir()
        (self.repo / "editor" / "dock.cpp").write_text("void g() {}\n", newline="\n")
        git(self.repo, "add", ".")
        git(self.repo, "commit", "-q", "-m", "base")
        self.base = git(self.repo, "rev-parse", "HEAD")

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def write_main(self, text: str) -> None:
        (self.repo / "main" / "main.cpp").write_text(text, newline="\n")

    def check(self) -> list[str]:
        return check_boundary.check(self.repo, self.base)

    def test_editor_files_are_free(self) -> None:
        (self.repo / "editor" / "dock.cpp").write_text("void g() { int changed = 1; }\n", newline="\n")
        (self.repo / "editor" / "new_file.cpp").write_text("void h() {}\n", newline="\n")
        self.assertEqual(self.check(), [])

    def test_runtime_file_fails(self) -> None:
        (self.repo / "scene" / "node.cpp").write_text("void f() { int x = 2; }\n", newline="\n")
        problems = self.check()
        self.assertEqual(len(problems), 1)
        self.assertIn("scene/node.cpp", problems[0])

    def test_allowed_tools_enabled_block(self) -> None:
        self.write_main(MAIN.replace(
            "\tdisplay_server->show_window();\n",
            "#ifdef TOOLS_ENABLED\n\tif (rah_background) {\n\t\tmove_off_screen();\n\t}\n#endif\n\tdisplay_server->show_window();\n"))
        self.assertEqual(self.check(), [])

    def test_block_without_flag_fails(self) -> None:
        self.write_main(MAIN.replace(
            "\tdisplay_server->show_window();\n",
            "#ifdef TOOLS_ENABLED\n\tmove_off_screen();\n#endif\n\tdisplay_server->show_window();\n"))
        problems = self.check()
        self.assertTrue(any("doesn't test rah_background" in p for p in problems), problems)

    def test_changed_existing_line_fails(self) -> None:
        self.write_main(MAIN.replace("int a = 1;", "int a = 2;"))
        problems = self.check()
        self.assertTrue(any("removes or changes an existing line" in p for p in problems), problems)

    def test_added_line_outside_block_fails(self) -> None:
        self.write_main(MAIN.replace("\treturn a;\n", "\tbool rah_background = false;\n\treturn a;\n"))
        problems = self.check()
        self.assertTrue(any("outside an allowed TOOLS_ENABLED block" in p for p in problems), problems)

    def test_else_branch_fails(self) -> None:
        self.write_main(MAIN.replace(
            "\tdisplay_server->show_window();\n",
            "#ifdef TOOLS_ENABLED\n\tif (rah_background) {\n\t\tmove_off_screen();\n\t}\n#else\n\tother();\n#endif\n\tdisplay_server->show_window();\n"))
        problems = self.check()
        self.assertTrue(problems, "an added #else branch must fail")

    def windows_display_server(self, added: str) -> Path:
        """Commit a stand-in for the Windows display server, then add `added` to its style function."""
        path = self.repo / "platform" / "windows" / "display_server_windows.cpp"
        path.parent.mkdir(parents=True)
        base = "void style(DWORD &r_style_ex) {\n\tr_style_ex |= WS_EX_APPWINDOW;\n}\n"
        path.write_text(base, newline="\n")
        git(self.repo, "add", ".")
        git(self.repo, "commit", "-q", "-m", "display server")
        self.base = git(self.repo, "rev-parse", "HEAD")
        path.write_text(base.replace("}\n", added + "}\n"), newline="\n")
        return path

    def test_windows_display_server_is_an_exception_file(self) -> None:
        self.windows_display_server(
            "#ifdef TOOLS_ENABLED\n\tstatic const bool rah_background = read_flag();\n"
            "\tif (rah_background) {\n\t\tr_style_ex |= WS_EX_TOOLWINDOW;\n\t}\n#endif\n")
        self.assertEqual(self.check(), [])

    def test_windows_display_server_block_without_flag_fails(self) -> None:
        self.windows_display_server("#ifdef TOOLS_ENABLED\n\tr_style_ex |= WS_EX_TOOLWINDOW;\n#endif\n")
        problems = self.check()
        self.assertTrue(any("doesn't test rah_background" in p for p in problems), problems)

    def test_windows_display_server_changed_line_fails(self) -> None:
        path = self.windows_display_server("")
        path.write_text(path.read_text().replace("WS_EX_APPWINDOW", "WS_EX_TOOLWINDOW"), newline="\n")
        problems = self.check()
        self.assertTrue(any("removes or changes an existing line" in p for p in problems), problems)

    def test_other_platform_file_fails(self) -> None:
        path = self.repo / "platform" / "windows" / "os_windows.cpp"
        path.parent.mkdir(parents=True)
        path.write_text("#ifdef TOOLS_ENABLED\nbool rah_background = true;\n#endif\n", newline="\n")
        problems = self.check()
        self.assertTrue(any("not editor-only and not on the exception list" in p for p in problems), problems)

    def test_rah_module_is_free(self) -> None:
        (self.repo / "modules" / "rah").mkdir(parents=True)
        (self.repo / "modules" / "rah" / "rah_registry.cpp").write_text("void r() {}\n", newline="\n")
        self.assertEqual(self.check(), [])

    def test_reference_module_fails(self) -> None:
        (self.repo / "modules" / "rah_reference").mkdir(parents=True)
        (self.repo / "modules" / "rah_reference" / "register_types.cpp").write_text("void r() {}\n", newline="\n")
        problems = self.check()
        self.assertEqual(len(problems), 1)
        self.assertIn("modules/rah_reference/register_types.cpp", problems[0])
        self.assertIn("reference", problems[0])

    def test_reference_friend_line_fails(self) -> None:
        # An editor header is otherwise free to change; the reference friend line is not.
        (self.repo / "editor" / "dock.cpp").write_text(
            "class Dock {\n\tfriend struct RAHReferenceAccess;\n};\nvoid g() {}\n", newline="\n")
        problems = self.check()
        self.assertEqual(len(problems), 1)
        self.assertIn("editor/dock.cpp", problems[0])
        self.assertIn("RAHReferenceAccess", problems[0])


if __name__ == "__main__":
    unittest.main(verbosity=2)
