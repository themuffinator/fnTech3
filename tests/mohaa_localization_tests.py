"""Medal of Honor: localization table parser and LV_ConvertString tests."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest
import zipfile

from compiler_support import compiler_target_args

ROOT = Path(__file__).resolve().parents[1]
RETAIL_PAK0 = Path(r'E:\Games\Medal of Honor Allied Assault\main\Pak0.pk3')


class MohaaLocalizationTests(unittest.TestCase):
    def _run_cpp(self, code, args=()):
        compiler = shutil.which('clang++') or shutil.which('g++')
        if not compiler:
            self.skipTest('C++17 compiler required')
        target = compiler_target_args(compiler)
        if os.name == 'nt' and not target:
            target = ['-DFNTECH3_Q3_ONLY']
        with tempfile.TemporaryDirectory() as directory:
            folder = Path(directory)
            cpp = folder / 'loc_test.cpp'
            exe = folder / 'loc_test.exe'
            cpp.write_text(code, encoding='utf-8')
            built = subprocess.run(
                [compiler, *target, '-std=c++17', '-D_CRT_SECURE_NO_WARNINGS',
                 '-I', str(ROOT), str(cpp), '-o', str(exe)],
                cwd=ROOT, capture_output=True, text=True, timeout=60,
            )
            self.assertEqual(built.returncode, 0, built.stdout + built.stderr)
            ran = subprocess.run([str(exe), *args], cwd=ROOT, capture_output=True, text=True, timeout=30)
            self.assertEqual(ran.returncode, 0, ran.stdout + ran.stderr)
            return ran.stdout

    def test_parser_placeholders_controls_and_overflow_bounds(self):
        code = r'''
#include "code/compat/mohaa_localization.hpp"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

int main() {
    fntech3::mohaa::LocalizationTable table;
    table.Parse(R"(
        // { "Commented Out" "Should Not Load" }
        /* block comment { "Also Ignored" "Nope" } */
        { "" "" }
        { "Game Auto Saved" "Spiel automatisch gespeichert" }
        { "Game Auto Saved" "Duplicate Should Be Ignored" }
        { "Your hard drive is full. Unable to save game." "Your hard drive is full, unable to save game." }
        { "Found &&& ammo" "&&& Munition gefunden" }
        { "&&& killed &&&!" "&&& hat &&& besiegt!" }
        { "Malformed extra" "Recovered" unexpected_token }
        { "After Malformed" "Nach Fehler" }
    )");

    assert(table.EntryCount() == 6);
    assert(std::string(table.ConvertString("Commented Out")) == "Commented Out");
    assert(std::string(table.ConvertString("Game Auto Saved")) == "Spiel automatisch gespeichert");
    // Leading and trailing control bytes preserved verbatim (HUD message codes 1..5, newlines).
    assert(std::string(table.ConvertString("\x03Game Auto Saved\n")) == "\x03Spiel automatisch gespeichert\n");
    // Whitespace normalization.
    assert(std::string(table.ConvertString("Game   Auto\tSaved")) == "Spiel automatisch gespeichert");
    // 1 placeholder and 2 placeholders.
    assert(std::string(table.ConvertString("Found 45 ammo")) == "45 Munition gefunden");
    assert(std::string(table.ConvertString("\x02Alpha killed Bravo!\n")) == "\x02Alpha hat Bravo besiegt!\n");
    // Recovery after malformed extra token.
    assert(std::string(table.ConvertString("After Malformed")) == "Nach Fehler");
    // Ring of static buffers keeps multiple consecutive results distinct.
    const char *a = table.ConvertString("Game Auto Saved");
    const char *b = table.ConvertString("After Malformed");
    assert(std::string(a) == "Spiel automatisch gespeichert");
    assert(std::string(b) == "Nach Fehler");
    // Null / empty / control-only inputs pass safely.
    assert(table.ConvertString(nullptr) == nullptr);
    assert(std::string(table.ConvertString("")) == "");
    assert(std::string(table.ConvertString("\x01\n")) == "\x01\n");
    // Oversized output (> 1024 bytes) falls back cleanly to input without truncating or overflowing.
    std::string huge = "Found " + std::string(1100, '9') + " ammo";
    assert(table.ConvertString(huge.c_str()) == huge.c_str());

    puts("MOHAA localization unit tests passed");
    return 0;
}
'''
        out = self._run_cpp(code)
        self.assertIn('MOHAA localization unit tests passed', out)

    def test_retail_localization_file_parses_completely(self):
        if not RETAIL_PAK0.is_file():
            self.skipTest('Retail Pak0.pk3 not present')
        with zipfile.ZipFile(RETAIL_PAK0) as z:
            raw = z.read('global/localization.txt')
        code = r'''
#include "code/compat/mohaa_localization.hpp"
#include <cassert>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

int main(int argc, char **argv) {
    assert(argc == 2);
    std::ifstream in(argv[1], std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    fntech3::mohaa::LocalizationTable table;
    table.Parse(ss.str());
    assert(table.EntryCount() >= 500);
    assert(std::string(table.ConvertString("Your hard drive is full. Unable to save game."))
        == "Your hard drive is full, unable to save game.");
    assert(std::string(table.ConvertString("Game Auto Saved")) == "Game Auto Saved");
    printf("entries=%zu\n", table.EntryCount());
    return 0;
}
'''
        with tempfile.TemporaryDirectory() as directory:
            loc = Path(directory) / 'localization.txt'
            loc.write_bytes(raw)
            out = self._run_cpp(code, args=(str(loc),))
            self.assertIn('entries=', out)


if __name__ == '__main__':
    unittest.main()
