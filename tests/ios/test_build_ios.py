"""Unit tests for tools/build_ios.py helpers. They need no Xcode and no capstone:
    python3 -m unittest discover -s tests/ios -v
"""
import os
import shutil
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(HERE, "tools"))
import build_ios  # noqa: E402

PROBE64 = os.path.join(HERE, "tests", "ipados64", "data", "probe64.exe")
LOADER32 = os.path.join(HERE, "tests", "ipados", "data", "loader-test.exe")


class CStringTest(unittest.TestCase):
    CASES = ['plain', 'quote " and \\ backslash', "new\nline\ttab", "??=trigraph?", "Café ñ 日本", "", "x64/App.exe"]

    def test_literal_is_ascii(self):
        for s in self.CASES:
            lit = build_ios.c_str(s)
            self.assertTrue(lit.startswith('"') and lit.endswith('"'))
            self.assertTrue(all(0x20 <= ord(c) < 0x7f for c in lit), lit)

    @unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
    def test_compiles_back_to_the_same_bytes(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = os.path.join(tmp, "t.c")
            with open(src, "w") as f:
                f.write("#include <stdio.h>\nint main(void) {\n")
                for s in self.CASES:
                    f.write(f"    fputs({build_ios.c_str(s)}, stdout); putchar(0);\n")
                f.write("    return 0;\n}\n")
            exe = os.path.join(tmp, "t")
            subprocess.run(["cc", "-std=c11", "-Wall", "-Werror", src, "-o", exe], check=True, capture_output=True)
            out = subprocess.run([exe], check=True, capture_output=True).stdout
        self.assertEqual(out.split(b"\0")[:-1], [s.encode("utf-8") for s in self.CASES])


class NamesTest(unittest.TestCase):
    def test_app_names(self):
        for ok in ("MyGame", "My Game", "Game-2_x"):
            self.assertEqual(build_ios.check_name(ok), ok)
        for bad in ("", ".", "..", "a/b", "a:b", "a\nb"):
            with self.assertRaises(SystemExit):
                build_ios.check_name(bad)

    def test_bundle_ids(self):
        for ok in ("local.daisy.MyGame", "com.example.my-game"):
            self.assertEqual(build_ios.check_bundle_id(ok), ok)
        for bad in ("nodots", "local.daisy.My Game", "local..x", 'a.b"c', "local.daisy.Game_1"):
            with self.assertRaises(SystemExit):
                build_ios.check_bundle_id(bad)

    def test_file_stem(self):
        self.assertEqual(build_ios.file_stem("My Game: Deluxe!"), "MyGameDeluxe")
        self.assertEqual(build_ios.file_stem("!!!"), "App")


class ExecutableTest(unittest.TestCase):
    def test_is_pe64(self):
        self.assertTrue(build_ios.is_pe64(PROBE64))
        self.assertFalse(build_ios.is_pe64(LOADER32))
        self.assertFalse(build_ios.is_pe64(__file__))

    def test_find_exe(self):
        with tempfile.TemporaryDirectory() as game:
            for rel in ("Game.exe", "x64/Game.exe", "Redist/Other.exe", "a/b/Deep.exe"):
                os.makedirs(os.path.join(game, os.path.dirname(rel)), exist_ok=True)
                open(os.path.join(game, rel), "wb").close()
            self.assertEqual(build_ios.find_exe(game, "game.exe"), os.path.join(game, "Game.exe"))
            self.assertEqual(build_ios.find_exe(game, "X64\\GAME.EXE"), os.path.join(game, "x64", "Game.exe"))
            self.assertEqual(build_ios.find_exe(game, "deep.exe"), os.path.join(game, "a", "b", "Deep.exe"))
            for missing in ("x86/Game.exe", "Other.exe", "None.exe"):
                with self.assertRaises(SystemExit):
                    build_ios.find_exe(game, missing)


class JobsTest(unittest.TestCase):
    def test_build_jobs(self):
        self.assertEqual(build_ios.build_jobs(1), 1)
        self.assertGreaterEqual(build_ios.build_jobs(1000), 1)
        os.environ["DAISY_JOBS"] = "3"
        try:
            self.assertEqual(build_ios.build_jobs(1000), 3)
        finally:
            del os.environ["DAISY_JOBS"]


if __name__ == "__main__":
    unittest.main()
