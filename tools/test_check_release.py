"""Regression tests for the release check. All input lives in memory."""

import io
import unittest
import zipfile
from contextlib import redirect_stderr, redirect_stdout
from unittest.mock import MagicMock, patch

import check_release as check


# Keep the test source itself releasable.
PRIVATE = "private-marker"
DRIVE = "Q:" + "\\" + PRIVATE
PDB = DRIVE + "\\symbols.pdb"


def archive(name="payload", data=b"ok", comment=b"", member_comment=b"", extra=b""):
    stream = io.BytesIO()
    with zipfile.ZipFile(stream, "w", zipfile.ZIP_DEFLATED) as package:
        package.comment = comment
        info = zipfile.ZipInfo(name)
        info.comment = member_comment
        info.extra = extra
        package.writestr(info, data, compress_type=zipfile.ZIP_DEFLATED)
    return stream.getvalue()


class ReleaseTests(unittest.TestCase):
    def run_check(self, args, expected):
        log = io.StringIO()
        with redirect_stderr(log), redirect_stdout(log):
            self.assertEqual(check.main(args), expected)
        self.assertNotIn(PRIVATE, log.getvalue())
        self.assertTrue(log.getvalue().strip())
        return log.getvalue()

    def test_real_paths(self):
        for path in (DRIVE, PDB.replace("\\", "/"), PDB.replace("\\", "\\\\"),
                     "/" + "home/" + PRIVATE, "Users" + "\\" + PRIVATE,
                     "/Users" + "/" + PRIVATE, "/" + "q/" + PRIVATE + "/file",
                     "/mnt/" + "q/" + PRIVATE + "/file", "\\\\" + PRIVATE + "\\docs",
                     "file:" + "///" + "home/" + PRIVATE):
            with self.subTest(path=path), self.assertRaises(check.Leak):
                check.check_bytes(("source=" + path).encode(), "test")

    def test_debug_records(self):
        for encoding in ("ascii", "utf-16-le", "utf-16-be"):
            for pad in (b"", b"\xff"):
                for path in (PDB, "Q:" + "\\root.pdb", "/" + "home/" + PRIVATE + "/source.cpp"):
                    data = b"RSDS" + bytes(20) + pad + path.encode(encoding) + b"\0\0"
                    with self.subTest(encoding=encoding, pad=pad), self.assertRaises(check.Leak):
                        check.check_bytes(data, "test")

    def test_safe_inputs(self):
        for data in (b"res:" + b"//a" + b"/file.gd", b"user:" + b"//settings.json",
                     b"https:" + b"//example.org/" + b"a/b",
                     rb"[A-Za-z]:[\\/] /(?:home|users)/ \\bextends\\s+",
                     b"MZ\0\xffQ:" + b"/\x04\x00", b"\0Q:" + b"/abc\x00\xaf",
                     b"\xffQ:" + b"/abc\xfe", b"relative/path/file.pdb", b"//server/share/example"):
            check.check_bytes(data, "test")
        for source in (__file__, check.__file__):
            check.check_bytes(check.Path(source).read_bytes(), "source")

    def test_zip_metadata_and_nested_contents(self):
        with patch.object(check.Path, "read_bytes", return_value=archive(data=archive())):
            self.run_check([PRIVATE], 0)
        value = PDB.encode()
        extra = b"\xfe\xca" + len(value).to_bytes(2, "little") + value
        for package in (archive(name=PDB), archive(comment=value), archive(member_comment=value),
                        archive(extra=extra), archive(data=archive(data=value))):
            with patch.object(check.Path, "read_bytes", side_effect=[archive(), package]):
                self.assertIn("ZIP 2", self.run_check(["ok", PRIVATE], 1))

    def test_unreadable_inputs(self):
        with patch.object(check.subprocess, "check_output", return_value=b""):
            self.run_check([], 2)
        with patch.object(check.Path, "read_bytes", side_effect=OSError(PRIVATE)):
            self.run_check([PRIVATE], 2)
        for data in (b"invalid", archive("broken.zip", b"invalid")):
            with patch.object(check.Path, "read_bytes", return_value=data):
                self.run_check([PRIVATE], 2)

    def test_git_index(self):
        oid = b"a" * 40
        header = b"100644 " + oid + b" 0\t"
        for name, data, expected in ((b"tab\tand\nnewline", b"clean", 0),
                                     (DRIVE.encode(), b"clean", 1),
                                     (b"file", PDB.encode(), 1),
                                     (b"file", archive(data=PDB.encode()), 1),
                                     (b"file", None, 2)):
            batch = MagicMock()
            batch.wait.return_value = 0
            frame = oid + b" blob " + str(len(data or b"")).encode() + b"\n"
            batch.stdout = io.BytesIO(frame + data + b"\n" if data else oid + b" missing\n")
            with patch.object(check.subprocess, "check_output", return_value=header + name + b"\0") as listing, \
                    patch.object(check.subprocess, "Popen") as popen, \
                    patch.object(check.Path, "read_bytes", side_effect=AssertionError):
                popen.return_value.__enter__.return_value = batch
                self.run_check([], expected)
                self.assertIn("-z", listing.call_args.args[0])
                self.assertIn("--batch", popen.call_args.args[0])
                batch.stdin.write.assert_called_once_with(oid + b"\n")


if __name__ == "__main__":
    unittest.main()
