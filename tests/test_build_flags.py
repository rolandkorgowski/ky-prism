"""Compiler warnings never stop an install.

A newer compiler on a rolling distribution (GCC 16 on Arch/Omarchy) reports
new warnings, often false positives inside library headers. Development
builds (./run.sh build, test) keep them as errors; ./run.sh install must not.
"""
from pathlib import Path
import re
import subprocess
import tempfile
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

    def test_a_too_old_compiler_gets_a_clear_message(self):
        for name in ('CMakeLists.txt', 'publication/templates/CMakeLists.txt'):
            cmake = (ROOT / name).read_text(encoding='utf-8')
            check = cmake.index('CMAKE_CXX_COMPILER_VERSION VERSION_LESS 11')
            # Before anything is searched for or compiled.
            self.assertLess(check, cmake.index('find_package('), name)
            self.assertIn('CXX=g++-13 ./run.sh install', cmake)

    def run_build(self, action, compiler='g++ 13', fails='', enabled=True):
        """run.sh's configure_and_build with a recorded cmake; its calls."""
        script = (ROOT / 'run.sh').read_text(encoding='utf-8')
        function = script[script.index('configure_and_build() {'):]
        function = function[:function.index('\n}\n') + 3]
        root = self.root
        (root / 'build').mkdir(exist_ok=True)
        (root / 'cxx').write_text(f'#!/bin/sh\necho "{compiler}"\n')
        (root / 'cmake').write_text(
            '#!/bin/sh\necho "$*" >> "$LOG"\n'
            'case "$*" in\n'
            f'  *--build*) grep -q NVJPEG=OFF "$LOG" || [ -z "{fails}" ] || exit 1 ;;\n'
            '  *) echo "CMAKE_HOME_DIRECTORY:INTERNAL=$ROOT" > "$ROOT/build/CMakeCache.txt" ;;\n'
            'esac\n')
        for name in ('cxx', 'cmake'):
            (root / name).chmod(0o755)
        (root / 'build/nvjpeg-build.json').write_text('{"enabled":%s}\n' % str(enabled).lower())
        log = root / 'log'
        log.write_text('')
        env = {'PATH': f'{root}:/usr/bin:/bin', 'LOG': str(log), 'ROOT': str(root),
               'CXX': str(root / 'cxx')}
        done = subprocess.run(
            ['sh', '-euc', f'root="{root}"; jobs() {{ echo 1; }}; say() {{ :; }}\n{function}\n'
                           f'configure_and_build {action}'], env=env)
        return done.returncode, log.read_text().splitlines()

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def test_another_compiler_starts_the_build_directory_anew(self):
        fresh = lambda **how: '--fresh' in self.run_build('install', **how)[1][0]
        self.assertFalse(fresh(), 'nothing was built yet')
        self.assertFalse(fresh(), 'the same compiler')
        self.assertTrue(fresh(compiler='g++ 16'), 'after an update of the system')
        self.assertFalse(fresh(compiler='g++ 16'))

    def test_the_card_module_never_stops_an_install(self):
        code, calls = self.run_build('install', fails='yes')
        self.assertEqual(code, 0)
        self.assertEqual(sum('--build' in call for call in calls), 2)
        self.assertTrue(any('-DPRISM_WITH_NVJPEG=OFF' in call for call in calls))
        # A developer sees the failure, and so does who has no such module.
        self.assertNotEqual(self.run_build('build', fails='yes')[0], 0)
        self.assertNotEqual(self.run_build('install', fails='yes', enabled=False)[0], 0)


if __name__ == '__main__':
    unittest.main()
