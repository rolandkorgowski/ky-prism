"""Compiler warnings never stop an install.

A newer compiler on a rolling distribution (GCC 16 on Arch/Omarchy) reports
new warnings, often false positives inside library headers. Development
builds (./run.sh build, test) keep them as errors; ./run.sh install must not.
"""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class BuildFlags(unittest.TestCase):
    shell = shutil.which('sh')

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
        self.assertRegex(script, r'if \[ "\$1" = install \][^\n]*; then werror=OFF; lenient=1; fi')

    def test_a_too_old_compiler_gets_a_clear_message(self):
        for name in ('CMakeLists.txt', 'publication/templates/CMakeLists.txt'):
            cmake = (ROOT / name).read_text(encoding='utf-8')
            check = cmake.index('CMAKE_CXX_COMPILER_VERSION VERSION_LESS 11')
            # Before anything is searched for or compiled.
            self.assertLess(check, cmake.index('find_package('), name)
            self.assertIn('CXX=g++-13 ./run.sh install', cmake)

    def run_build(self, action, compiler='c++ (X) 13', fails='', enabled=True, others=(), refuses=''):
        """run.sh's configure_and_build with a recorded cmake; its calls.
        `fails` is a shell pattern of "target compiler options" that fail to
        compile, `refuses` one of the options that cannot be configured."""
        root = self.root
        (root / 'build').mkdir(exist_ok=True)
        tools = root / 'bin'
        tools.mkdir(exist_ok=True)
        # Only these: whatever compilers this computer has must not matter.
        for name in ('sh', 'cat', 'grep', 'head', 'sed', 'tr'):
            if not (tools / name).exists():
                (tools / name).symlink_to(self.shell if name == 'sh' else shutil.which(name))
        for name, line in (('c++', compiler), *others):
            (tools / name).write_text(f'#!{tools}/sh\necho "{line}"\n')
        # The target is found with a loop: ${*##pattern} is one string in dash
        # and a list of arguments in bash, which is sh on Arch and Fedora.
        (tools / 'cmake').write_text(
            f'#!{tools}/sh\n'
            'echo "${CXX:-c++} $*" >> "$LOG"\n'
            'target=all; last=; for word in "$@"; do [ "$last" != --target ] || target=$word; last=$word; done\n'
            'case "$*" in\n'
            '  *--build*)\n'
            '    options=$(cat "$ROOT/options")\n'
            f'    case "$target ${{CXX:-c++}} $options" in {fails or "nothing"}) exit 1 ;; esac ;;\n'
            f'  {refuses or "nothing"}) exit 1 ;;\n'
            '  *) echo "CMAKE_HOME_DIRECTORY:INTERNAL=$ROOT" > "$ROOT/build/CMakeCache.txt"; echo "$*" > "$ROOT/options" ;;\n'
            'esac\n')
        for path in tools.iterdir():
            if not path.is_symlink():
                path.chmod(0o755)
        (root / 'build/nvjpeg-build.json').write_text('{"enabled":%s}\n' % str(enabled).lower())
        log = root / 'log'
        log.write_text('')
        done = self.run_functions(f'say() {{ :; }}; configure_and_build {action} || exit 1; echo "$tests"',
                                  LOG=str(log), ROOT=str(root))
        self.assertEqual(done.stderr, '')
        self.tests = done.stdout.strip()
        return done.returncode, log.read_text().splitlines()

    def run_functions(self, command, **env):
        """The functions of run.sh, run by self.shell under the name sh."""
        script = (ROOT / 'run.sh').read_text(encoding='utf-8')
        functions = script[script.index('compiler_line() {'):script.index('nvidia_env() {')]
        tools = self.root / 'bin'
        return subprocess.run(
            [str(tools / 'sh'), '-uc', f'root="{self.root}"; build="$root/build"; jobs() {{ echo 1; }}\n{functions}\n{command}'],
            env={'PATH': str(tools), **env}, capture_output=True, text=True)

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)

    def test_another_compiler_starts_the_build_directory_anew(self):
        fresh = lambda **how: '--fresh' in self.run_build('install', **how)[1][0]
        self.assertFalse(fresh(), 'nothing was built yet')
        self.assertFalse(fresh(), 'the same compiler')
        self.assertTrue(fresh(compiler='c++ (X) 16'), 'after an update of the system')
        self.assertFalse(fresh(compiler='c++ (X) 16'))

    def test_a_good_build_is_one_build(self):
        code, calls = self.run_build('install')
        self.assertEqual((code, len(calls), self.tests), (0, 2, 'all'))

    def test_the_card_module_never_stops_an_install(self):
        fails = '"all "*NVJPEG=AUTO*|prism_nvjpeg*'
        code, calls = self.run_build('install', fails=fails)
        self.assertEqual((code, self.tests), (0, 'all'))
        self.assertIn('-DPRISM_WITH_NVJPEG=OFF', calls[-2])
        self.assertNotIn('QT_LEGACY=OFF', calls[-2])
        # A developer sees the failure.
        code, calls = self.run_build('build', fails=fails)
        self.assertNotEqual(code, 0)
        self.assertEqual(sum('--build' in call for call in calls), 1)

        # nvcc refuses the compiler while CMake is still looking around.
        code, calls = self.run_build('install', refuses='*NVJPEG=AUTO*')
        self.assertEqual((code, self.tests, len(calls)), (0, 'all', 3))
        self.assertNotEqual(self.run_build('build', refuses='*NVJPEG=AUTO*')[0], 0)
        self.assertNotEqual(self.run_build('install', refuses='-S*')[0], 0)

    def test_what_is_not_installed_never_stops_an_install(self):
        # The previous Qt window: the card's decoder stays.
        code, calls = self.run_build('install', fails='"all "*-UPRISM_BUILD_QT_LEGACY*')
        self.assertEqual((code, self.tests), (0, 'all'))
        self.assertFalse(any('NVJPEG=OFF' in call for call in calls))
        # Some other test program: those that guard the user's files remain.
        code, calls = self.run_build('install', fails='"all "*')
        self.assertEqual((code, self.tests), (0, 'basic'))
        for name in ('prism-test', 'prism-file-copy-test', 'prism-file-trash-test', 'prism-duplicates-test'):
            self.assertTrue(any(call.endswith('--target ' + name) for call in calls), name)
        # One of these does not compile: nothing is installed untested.
        self.assertNotEqual(self.run_build('install', fails='"all "*|prism-file-trash-test*')[0], 0)

    def test_another_installed_compiler_is_tried(self):
        others = (('g++-15', 'g++-15 (X) 16'), ('clang++', 'clang version 21'))
        fails = '"all c++ "*|"ky-prism c++ "*'
        code, calls = self.run_build('install', compiler='c++ (X) 16', fails=fails, others=others, enabled=False)
        self.assertEqual((code, self.tests), (0, 'all'))
        self.assertFalse(any(call.startswith('g++-15 ') for call in calls), 'the same compiler by another name')
        self.assertTrue(calls[-1].startswith('clang++ --build'))
        self.assertIn('--fresh', calls[-2])
        # Nothing helps: the install ends with an error, not with half a program.
        self.assertNotEqual(self.run_build('install', fails='*', others=others)[0], 0)

    def test_a_check_of_the_sources_never_stops_an_install(self):
        script = (ROOT / 'run.sh').read_text(encoding='utf-8')
        sources = re.search(r"^source_tests='([^']+)'", script, re.M)[1].split()
        present = {path.stem for path in (ROOT / 'tests').glob('test_*.py')}
        self.assertLessEqual(set(sources), present)
        self.assertEqual(present - set(sources), {'test_package', 'test_prismctl'}, 'what guards the installed files')
        tools = self.root / 'bin'
        tools.mkdir(exist_ok=True)
        (self.root / 'tests').mkdir(exist_ok=True)
        for name in present:
            (self.root / 'tests' / (name + '.py')).touch()
        if not (tools / 'sh').exists():
            (tools / 'sh').symlink_to(self.shell)
        (tools / 'python3').write_text(f'#!{tools}/sh\necho "$*"\ncase "$*" in *$FAILS*) exit 1 ;; esac\n')
        (tools / 'python3').chmod(0o755)

        def tests(lenient, fails):
            done = self.run_functions(f'say() {{ echo "SAID $*"; }}; lenient={lenient}; python_tests || exit 1', FAILS=fails)
            self.assertEqual(done.stderr, '')
            return done.returncode, done.stdout

        code, output = tests(1, 'nothing')
        self.assertEqual(code, 0)
        self.assertNotIn('SAID', output)
        for name in present:
            self.assertEqual(output.count(name), 1, name)
        code, output = tests(1, 'test_build_flags')
        self.assertEqual(code, 0)
        self.assertIn('SAID', output)
        for name in ('test_package', 'test_prismctl'):
            self.assertEqual(tests(1, name)[0], 1, name)
        # A developer sees every failure.
        self.assertEqual(tests(0, 'discover')[0], 1)
        self.assertEqual(tests(0, 'nothing')[0], 0)
        self.assertRegex(script, r'(?m)^        python_tests$')

    def test_every_shell_gives_the_same(self):
        """sh is dash on Ubuntu, bash on Arch and Fedora, ash on FreeBSD, ksh on OpenBSD."""
        system = self.shell
        for name in ('dash', 'bash', 'busybox', 'ksh', 'mksh', 'oksh'):
            shell = shutil.which(name)
            if not shell or (name == 'busybox' and 'ash' not in subprocess.run(
                    [shell, '--list'], capture_output=True, text=True).stdout.split()):
                continue
            self.shell = shell
            for scenario in (self.test_another_compiler_starts_the_build_directory_anew, self.test_a_good_build_is_one_build,
                             self.test_the_card_module_never_stops_an_install, self.test_another_installed_compiler_is_tried,
                             self.test_what_is_not_installed_never_stops_an_install,
                             self.test_a_check_of_the_sources_never_stops_an_install):
                with self.subTest(shell=name, scenario=scenario.__name__):
                    with tempfile.TemporaryDirectory() as directory:
                        self.root = Path(directory)
                        scenario()
        self.shell = system

    def test_the_basic_tests_exist(self):
        script = (ROOT / 'run.sh').read_text(encoding='utf-8')
        cmake = (ROOT / 'CMakeLists.txt').read_text(encoding='utf-8')
        names = re.search(r"^basic_tests='([^']+)'", script, re.M)[1].split()
        self.assertGreaterEqual(set(names), {'file_copy', 'file_trash', 'duplicates'})
        for name in names:
            program = 'prism-test' if name == 'decode' else f"prism-{name.replace('_', '-')}-test"
            self.assertIn(f'add_test(NAME {name} COMMAND {program})', cmake)

    def test_an_older_compiler_links_with_newer_libraries(self):
        for name in ('CMakeLists.txt', 'publication/templates/CMakeLists.txt'):
            cmake = (ROOT / name).read_text(encoding='utf-8')
            self.assertLess(cmake.index('add_link_options(-Wl,--allow-shlib-undefined)'), cmake.index('add_library('), name)
            self.assertIn('list(REMOVE_ITEM flags -fopenmp)', cmake, name)

    def test_both_build_definitions_have_the_same_sources(self):
        lists = []
        for name in ('CMakeLists.txt', 'publication/templates/CMakeLists.txt'):
            cmake = (ROOT / name).read_text(encoding='utf-8')
            blocks = [re.search(rf'add_library\({library} STATIC([^)]*)\)', cmake)[1].split()
                      for library in ('prism_engine', 'prism_gtk')]
            lists.append([sorted(block) for block in blocks])
        self.assertEqual(*lists)

    def test_a_program_for_others_is_not_tuned_to_this_computer(self):
        script = (ROOT / 'run.sh').read_text(encoding='utf-8')
        self.assertRegex(script, r'if \[ "\$action" = binarka \]; then[^}]*?unset CXXFLAGS CFLAGS CPPFLAGS LDFLAGS')
        for name in ('CMakeLists.txt', 'publication/templates/CMakeLists.txt'):
            self.assertNotRegex((ROOT / name).read_text(encoding='utf-8'), r'-m(arch|cpu|tune)=')


if __name__ == '__main__':
    unittest.main()
