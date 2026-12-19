"""Compiler warnings never stop an install.

A newer compiler on a rolling distribution (GCC 16 on Arch/Omarchy) reports
new warnings, often false positives inside library headers. Development
builds (./run.sh build, test) keep them as errors; ./run.sh install must not.
"""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]


class BuildFlags(unittest.TestCase):
    def test_werror_only_through_the_option(self):
        cmake = (ROOT / 'CMakeLists.txt').read_text(encoding='utf-8')
        self.assertIn('option(PRISM_WERROR ', cmake)
        self.assertRegex(cmake, r'option\(PRISM_WERROR "[^"]*" OFF\)', 'off unless asked for')
        for number, line in enumerate(cmake.splitlines(), 1):
            if '-Werror' not in line:
                continue
            allowed = line.strip() == 'set(PRISM_WERROR_FLAG -Werror)' or '$<BOOL:${PRISM_WERROR}>' in line
            self.assertTrue(allowed, f'CMakeLists.txt:{number}: -Werror outside PRISM_WERROR: {line.strip()}')
        self.assertNotIn('-Werror', ' '.join(re.findall(r'CMAKE_CXX_FLAGS[^\n]*', cmake)))

    def test_install_builds_without_werror(self):
        script = (ROOT / 'run.sh').read_text(encoding='utf-8')
        self.assertIn('-DPRISM_WERROR="$werror"', script)
        self.assertIn('if [ "$1" = install ] || [ "${PRISM_WERROR:-1}" = 0 ]; then werror=OFF; fi', script)


if __name__ == '__main__':
    unittest.main()
