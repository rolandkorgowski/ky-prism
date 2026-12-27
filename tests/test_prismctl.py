"""backup / restore / export / import of ky-prism (prismctl.py)."""
import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import subprocess
import tarfile
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]


class Transfer(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        base = Path(self.tmp.name)
        self.home = base / 'home'
        self.backups = base / 'backups'
        self.env = dict(os.environ, HOME=str(self.home), PRISM_BACKUP_DIR=str(self.backups))
        # Snap terminals export XDG_*_HOME pointing into the real home.
        for key in ('XDG_DATA_HOME', 'XDG_CONFIG_HOME', 'XDG_CACHE_HOME', 'XDG_STATE_HOME',
                    'HYPRLAND_INSTANCE_SIGNATURE'):
            self.env.pop(key, None)
        self.data = self.home / '.local/share/omarchy-prism'
        self.config = self.home / '.config/ky-prism'
        self.data.mkdir(parents=True)
        self.config.mkdir(parents=True)
        (self.data / 'favorites.json').write_text('{"version":1,"photos":[]}')
        (self.data / 'bookmarks.json').write_text('["/zdjęcia"]')
        (self.data / 'servers.json').write_text('[{"user":"jan","host":"nas","folder":"foto","port":0}]')
        (self.data / 'language.json').write_text('{"version":1,"language":"en","extra":"dropped"}')
        (self.config / 'appearance.json').write_text(
            '{"ui_opacity_percent":80,"smooth_zoom":true,"video_preview":false,"video_autoplay":true,"other":1}')

    def tearDown(self):
        self.tmp.cleanup()

    def ctl(self, *args, env=None, good=True):
        result = subprocess.run(['python3', '-B', str(ROOT / 'prismctl.py'), *args], env=env or self.env,
                                capture_output=True, text=True, stdin=subprocess.DEVNULL)
        if good:
            self.assertEqual(result.returncode, 0, result.stderr)
        return result

    def test_settings_backup_and_restore(self):
        self.ctl('backup', '--ustawienia')
        archive = next(self.backups.glob('ky-prism-ustawienia-*.tar.gz'))
        self.assertEqual(archive.stat().st_mode & 0o777, 0o600)
        with tarfile.open(archive) as tar:
            names = set(tar.getnames())
            self.assertEqual(json.load(tar.extractfile('ky-prism-ustawienia/data/language.json')),
                             {'version': 1, 'language': 'en'})
        self.assertIn('ky-prism-ustawienia/config/appearance.json', names)
        with tarfile.open(archive) as tar:
            self.assertEqual(json.load(tar.extractfile('ky-prism-ustawienia/config/appearance.json')),
                             {'ui_opacity_percent': 80, 'smooth_zoom': True, 'video_preview': False,
                              'video_autoplay': True})
        self.assertIn('ky-prism-ustawienia/USTAWIENIA.txt', names)
        # Restore into a changed account: current settings are saved first.
        (self.data / 'language.json').write_text('{"version":1,"language":"pl"}')
        (self.data / 'bookmarks.json').unlink()
        (self.data / 'servers.json').unlink()
        self.ctl('restore', str(archive))
        self.assertEqual(json.loads((self.data / 'servers.json').read_text())[0]['host'], 'nas')
        self.assertEqual(json.loads((self.data / 'language.json').read_text())['language'], 'en')
        self.assertEqual((self.data / 'bookmarks.json').read_text(), '["/zdjęcia"]')
        self.assertEqual((self.data / 'bookmarks.json').stat().st_mode & 0o777, 0o600)
        safety = list(self.backups.glob('ky-prism-ustawienia-przed-przywroceniem-*.tar.gz'))
        self.assertEqual(len(safety), 1)

    def test_backups_never_overwrite(self):
        self.ctl('backup', '--ustawienia')
        self.ctl('backup', '--ustawienia')
        self.assertEqual(len(list(self.backups.glob('ky-prism-ustawienia-*.tar.gz'))), 2)

    def test_export_without_settings_and_import_message(self):
        out = Path(self.tmp.name) / 'dist'
        self.ctl('export', '--system', '--bez-ustawien', '--katalog', str(out))
        archive = next(out.glob('*.tar.gz'))
        self.assertEqual(archive.stat().st_mode & 0o777, 0o644)
        with tarfile.open(archive) as tar:
            self.assertFalse(any('/ustawienia/' in n for n in tar.getnames()))
            text = tar.extractfile(tar.getnames()[0].split('/')[0] + '/INSTALACJA.txt').read().decode()
        for system in ('Ubuntu 24.04 / 26.04', 'Arch Linux, Omarchy', 'FreeBSD', 'OpenBSD'):
            self.assertIn(system, text)

    def test_program_backup_contains_settings_and_restores_from_it(self):
        self.ctl('backup', '--program')
        archive = next(self.backups.glob('ky-prism-*-kopia-programu-*.tar.gz'))
        with tarfile.open(archive) as tar:
            names = tar.getnames()
        top = names[0].split('/')[0]
        self.assertIn(top + '/ustawienia/ky-prism-ustawienia.tar.gz', names)
        self.assertIn(top + '/MANIFEST.json', names)
        if (ROOT / 'build/ky-prism').is_file():
            self.assertIn(top + '/prebuilt/ky-prism', names)
            self.assertIn(top + '/prebuilt/SYSTEM.json', names)
        (self.data / 'language.json').write_text('{"version":1,"language":"pl"}')
        self.ctl('restore', str(archive))
        self.assertEqual(json.loads((self.data / 'language.json').read_text())['language'], 'en')

    def test_hostile_archives_are_refused(self):
        evil = Path(self.tmp.name) / 'evil.tar.gz'
        with tarfile.open(evil, 'w:gz') as tar:
            data = b'{"version":1,"language":"pl"}'
            info = tarfile.TarInfo('../../escape.json')
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
        result = self.ctl('restore', str(evil), good=False)
        self.assertNotEqual(result.returncode, 0)
        self.assertFalse((Path(self.tmp.name) / 'escape.json').exists())
        wrong = Path(self.tmp.name) / 'wrong.tar.gz'
        with tarfile.open(wrong, 'w:gz') as tar:
            data = b'{"version":1,"language":"de"}'
            info = tarfile.TarInfo('ky-prism-ustawienia/data/language.json')
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
        self.assertNotEqual(self.ctl('restore', str(wrong), good=False).returncode, 0)
        self.assertEqual(json.loads((self.data / 'language.json').read_text())['language'], 'en')

    def test_symlinked_settings_are_not_written_through(self):
        outside = Path(self.tmp.name) / 'outside.json'
        outside.write_text('{}')
        (self.data / 'bookmarks.json').unlink()
        (self.data / 'bookmarks.json').symlink_to(outside)
        archive = Path(self.tmp.name) / 'b.tar.gz'
        with tarfile.open(archive, 'w:gz') as tar:
            data = b'["/x"]'
            info = tarfile.TarInfo('ky-prism-ustawienia/data/bookmarks.json')
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
        self.assertNotEqual(self.ctl('restore', str(archive), good=False).returncode, 0)
        self.assertEqual(outside.read_text(), '{}')

    def test_first_run_without_terminal_changes_nothing(self):
        out = Path(self.tmp.name) / 'dist'
        self.ctl('export', '--system', '--katalog', str(out))
        unpack = Path(self.tmp.name) / 'unpacked'
        unpack.mkdir()
        with tarfile.open(next(out.glob('*.tar.gz'))) as tar:
            tar.extractall(unpack, filter='data')
        package = next(unpack.iterdir())
        other = dict(self.env, HOME=str(Path(self.tmp.name) / 'other'))
        result = subprocess.run(['sh', str(package / 'run.sh')], env=other, capture_output=True, text=True,
                                stdin=subprocess.DEVNULL)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('Bez terminala niczego nie zmieniam', result.stdout)
        self.assertFalse((Path(self.tmp.name) / 'other/.local').exists())
        check = subprocess.run(['python3', '-B', str(package / 'package.py'), 'check-source'], capture_output=True,
                               text=True)
        self.assertEqual(check.returncode, 0, check.stderr)


class ReadyProgram(unittest.TestCase):
    """./run.sh binarka: a program for one system, and its check elsewhere."""

    def setUp(self):
        spec = importlib.util.spec_from_file_location('prismctl_ready', ROOT / 'prismctl.py')
        self.ctl = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(self.ctl)
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)

    def program(self, folder, body=None):
        folder.mkdir(parents=True, exist_ok=True)
        path = folder / 'ky-prism'
        path.write_text('#!/bin/sh\n' + (body or f'echo "ky-prism {self.ctl.version()}"') + '\n')
        path.chmod(0o755)
        return path

    def package(self, body=None, **changed):
        """An unpacked package with a ready program."""
        (self.root / 'CMakeLists.txt').write_text(f'project(KyPrism VERSION {self.ctl.version()}')
        self.ctl.ROOT = self.root
        path = self.program(self.root / 'prebuilt', body)
        system = dict(self.ctl.os_identity(), sha256=self.ctl.package.digest(path),
                      requires={'packages': ['libvips42', 'libc6']})
        system.update(changed)
        (self.root / 'prebuilt/SYSTEM.json').write_text(json.dumps(system))

    def ready(self, no_root):
        out = io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(out):
            try:
                self.ctl.cmd_prebuilt_ready(SimpleNamespace(no_root=no_root))
                code = 0
            except SystemExit as end:
                code = end.code
        return code, out.getvalue()

    def test_only_a_program_that_runs_here_is_used(self):
        self.package()
        self.assertEqual(self.ctl.prebuilt(), (True, '', []))
        self.assertEqual(self.ready(False)[0], 0)
        for key, value in (('id', 'other'), ('machine', 'other'), ('version_id', '1.0'), ('sha256', '0' * 64)):
            self.package(**{key: value})
            ok, why, packages = self.ctl.prebuilt()
            self.assertEqual((ok, packages), (False, []), key)
            self.assertTrue(why)
            self.assertEqual(self.ready(False)[0], 1, 'compiled instead')
        self.package('echo "ky-prism 0.0.1"')
        self.assertIn('0.0.1', self.ctl.prebuilt()[1])

    def test_a_patch_level_is_the_same_system(self):
        self.assertEqual(self.ctl.release('14.3-RELEASE-p5'), self.ctl.release('14.3-RELEASE'))
        self.assertNotEqual(self.ctl.release('14.3-RELEASE'), self.ctl.release('14.4-RELEASE'))
        self.assertEqual(self.ctl.release(''), '')

    def test_missing_packages_are_named_and_installed(self):
        lost = 'echo "ky-prism: error while loading shared libraries: libvips.so.42: cannot open shared object file" >&2; exit 127'
        self.package(f'[ -e "{self.root}/there" ] && echo "ky-prism {self.ctl.version()}" && exit; {lost}')
        d = self.ctl.dependencies
        calls = []

        def install(prefix, command, check=True):
            calls.append(command)
            (self.root / 'there').touch()

        with mock.patch.object(d, 'family', return_value='debian'), \
                mock.patch.object(d, 'installed', return_value={'libc6'}), \
                mock.patch.object(d, 'available', side_effect=lambda kind, names, cached=False: names), \
                mock.patch.object(d, 'privilege', return_value=['sudo']), \
                mock.patch.object(d, 'run_root', side_effect=install), \
                mock.patch.object(self.ctl.os, 'geteuid', return_value=1000), \
                mock.patch.object(self.ctl.subprocess, 'run', wraps=subprocess.run) as run:
            code, text = self.ready(True)
            self.assertEqual((code, calls), (3, []), 'root is not allowed')
            self.assertIn('libvips.so.42', text)
            self.assertIn('sudo apt-get install --no-install-recommends libvips42', text)
            real = run.side_effect
            run.side_effect = lambda command, *a, **k: None if command[:1] == ['sudo'] else mock.DEFAULT
            code, text = self.ready(False)
            run.side_effect = real
        self.assertEqual(code, 0, text)
        self.assertIn('libvips42', calls[0])
        self.assertNotIn('libc6', calls[0])

    def test_package_names_from_a_file_are_checked(self):
        self.package('exit 1', requires={'packages': ['--allow-unauthenticated']})
        self.assertRaises(ValueError, self.ctl.prebuilt)

    def test_the_loader_is_understood_on_every_system(self):
        for text, expected in (
                ("ky-prism: /lib/libc.so.6: version `GLIBC_2.99' not found (required by ky-prism)", 'GLIBC_2.99'),
                ("ky-prism: /lib/libQt6Core.so.6: version `Qt_6.12' not found (required by ky-prism)", 'Qt_6.12'),
                ('/lib/libstdc++.so.6: version GLIBCXX_3.4.35 required by ky-prism not found', 'GLIBCXX_3.4.35'),
                ('ld-elf.so.1: Shared object "libvips.so.42" not found, required by "ky-prism"', 'libvips.so.42'),
                ("ld.so: ky-prism: can't load library 'libvips.so.12.0'", 'libvips.so.12.0')):
            self.assertIn(expected, self.ctl.explain(text))

    def test_requirements_of_a_program(self):
        outputs = {'-d': ' 0x1 (NEEDED)  Shared library: [libvips.so.42]\n 0x1 (NEEDED)  Shared library: [libc.so.6]\n',
                   '-V': 'Name: GLIBC_2.9\nName: GLIBC_2.38\nName: GLIBCXX_3.4.32\nName: Qt_6\nName: Qt_6.10\n'}
        ldd = ('\tlibvips.so.42 => {}/libvips.so.42 (0x00007f00)\n\tlibc.so.6 => /lib/libc.so.6 (0x00007f01)\n'
               '\t/lib64/ld-linux-x86-64.so.2 (0x00007f02)\n')
        folder = '/usr/lib'
        tool = lambda *c: outputs.get(c[1]) or ldd.format(folder)
        with mock.patch.object(self.ctl, '_tool', side_effect=tool), \
                mock.patch.object(self.ctl.dependencies, 'family', return_value='debian'), \
                mock.patch.object(self.ctl.dependencies, 'owners', side_effect=lambda kind, paths: paths):
            asks = self.ctl.requirements(self.root / 'ky-prism')
            self.assertEqual(asks['libraries'], ['libvips.so.42', 'libc.so.6'])
            self.assertEqual(asks['versions'], {'GLIBC': '2.38', 'GLIBCXX': '3.4.32', 'Qt': '6.10'})
            self.assertEqual(asks['packages'], ['/usr/lib/libvips.so.42', '/lib/libc.so.6'])
            # OpenBSD: a table, with the program itself, which lies in a home.
            program = Path.home().resolve() / 'ky-prism'
            linux, ldd = ldd, (f'{program}:\n\tStart End Type Open Ref GrpRef Name\n\t0a 0b exe 1 0 0 {program}\n'
                               '\t0c 0d rlib 0 1 0 /usr/local/lib/libvips.so.42\n')
            self.assertEqual(self.ctl.requirements(program)['packages'], ['/usr/local/lib/libvips.so.42'])
            ldd = linux
            # Built with somebody's own library: useless on another computer.
            folder = str(Path.home().resolve() / 'own')
            self.assertRaises(ValueError, self.ctl.requirements, self.root / 'ky-prism')

    def test_the_package_has_the_program_and_nothing_private(self):
        build = self.root / 'build'
        self.program(build)
        (build / 'nvjpeg-build.json').write_text('{"enabled":false}')
        (build / 'kompilator.txt').write_text('c++ (X) 16\n')
        out = self.root / 'dist'
        with contextlib.redirect_stdout(io.StringIO()):
            self.ctl.cmd_binary(SimpleNamespace(build=str(build), katalog=str(out)))
        archive = next(out.glob('*.tar.gz'))
        self.assertIn(self.ctl.platform.machine(), archive.name)
        self.assertTrue(archive.with_name(archive.name + '.sha256').is_file())
        with tarfile.open(archive) as tar:
            names = tar.getnames()
            top = names[0].split('/')[0]
            system = json.load(tar.extractfile(top + '/prebuilt/SYSTEM.json'))
            text = tar.extractfile(top + '/KOPIA.txt').read().decode()
        self.assertIn(top + '/prebuilt/ky-prism', names)
        self.assertFalse([name for name in names if 'ustawienia' in name or name.endswith('.bundle')])
        self.assertEqual(system['compiler'], 'c++ (X) 16')
        self.assertIn('Gotowy program potrzebuje:', text)
        self.assertNotIn(str(Path.home()), json.dumps(system) + text)
        # Nor does a path of this computer (a debugger's option writes them).
        self.program(build, f'echo "ky-prism {self.ctl.version()}" # {self.ctl.ROOT}/src/main.cpp')
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertRaises(ValueError, self.ctl.cmd_binary, SimpleNamespace(build=str(build), katalog=str(out)))
        # A program of another version never gets into a package.
        self.program(build, 'echo "ky-prism 0.0.1"')
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertRaises(ValueError, self.ctl.cmd_binary, SimpleNamespace(build=str(build), katalog=str(out)))


if __name__ == '__main__':
    unittest.main()
