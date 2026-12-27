#!/usr/bin/env python3
"""ky-prism: kopie zapasowe i paczki do przenoszenia.

  backup [--ustawienia|--program]       kopia do ./backups/ (bez opcji: wybór w terminalu)
  restore PLIK                          ustawienia z kopii, z kopii programu albo z paczki export
  export [--system|--konto] [--bez-ustawien]
                                        paczka do ./dist/ (bez opcji: wybór w terminalu)
  binarka [--build KATALOG]             paczka z gotowym programem dla tego systemu
                                        (kompiluje i sprawdza go ./run.sh binarka)
  import [PLIK]                         ustawienia z rozpakowanej paczki
  z-paczki                              pierwsze uruchomienie rozpakowanej paczki
  prebuilt-ready [--bez-roota]          czy gotowy program z paczki działa w tym systemie;
                                        brakujące pakiety doinstalowuje

Ustawienia to: ulubione, zakładki katalogów, język i krycie interfejsu. Kopie
nigdy nie zawierają zdjęć ani cache miniatur. Pliki z ustawieniami mają prawa 600.
"""
import argparse
import datetime
import hashlib
import io
import json
import os
from pathlib import Path
import platform
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile

ROOT = Path(__file__).resolve().parent
sys.path.insert(0, str(ROOT))
import dependencies  # noqa: E402  (system packages)
import package  # noqa: E402  (SOURCES, digest, nvjpeg artifacts)

SETTINGS_ARCHIVE = 'ky-prism-ustawienia.tar.gz'
SETTINGS_DIR = 'ky-prism-ustawienia'
FIRST_RUN_MARK = '.ky-prism-z-paczki'


def say(text):
    print('\033[1;32m[ky-prism]\033[0m ' + text)


def warn(text):
    print('\033[1;33m[ky-prism]\033[0m ' + text, file=sys.stderr)


def version():
    match = re.search(r'project\(KyPrism VERSION ([0-9.]+)', (ROOT / 'CMakeLists.txt').read_text())
    return match.group(1) if match else '0'


def stamp():
    return datetime.datetime.now().strftime('%Y%m%d-%H%M%S')


# ---------------------------------------------------------------- settings ---
def data_home():
    return Path(os.environ.get('XDG_DATA_HOME') or Path.home() / '.local/share')


def config_home():
    return Path(os.environ.get('XDG_CONFIG_HOME') or Path.home() / '.config')


def _favorites(data):
    value = json.loads(data)
    if not isinstance(value, dict) or value.get('version') != 1 or not isinstance(value.get('photos'), list):
        raise ValueError('nieprawidłowy format ulubionych')
    return data


def _bookmarks(data):
    value = json.loads(data)
    if not isinstance(value, list) or not all(isinstance(item, str) for item in value):
        raise ValueError('nieprawidłowy format zakładek')
    return data


def _language(data):
    value = json.loads(data)
    if not isinstance(value, dict) or value.get('version') != 1 or value.get('language') not in ('pl', 'en'):
        raise ValueError('nieprawidłowy plik języka')
    return (json.dumps({'version': 1, 'language': value['language']}) + '\n').encode()


def _appearance(data):
    value = json.loads(data)
    percent = value.get('ui_opacity_percent') if isinstance(value, dict) else None
    if type(percent) is not int or not 0 <= percent <= 100:
        raise ValueError('nieprawidłowe krycie interfejsu')
    kept = {'ui_opacity_percent': percent}
    for key, problem in (('smooth_zoom', 'nieprawidłowe ustawienie wygładzania'),
                         ('video_preview', 'nieprawidłowe ustawienie podglądu filmów'),
                         ('video_autoplay', 'nieprawidłowe ustawienie autoodtwarzania filmów')):
        flag = value.get(key)
        if flag is not None:
            if type(flag) is not bool:
                raise ValueError(problem)
            kept[key] = flag
    return (json.dumps(kept) + '\n').encode()


def _servers(data):
    """Addresses used in "connect to a server"; the program checks them again."""
    value = json.loads(data)
    if not isinstance(value, list) or len(value) > 32 or not all(
            isinstance(item, dict) and set(item) <= {'user', 'host', 'folder', 'port'}
            and all(isinstance(item.get(key, ''), str) for key in ('user', 'host', 'folder'))
            and type(item.get('port', 0)) is int and not item.get('user', '').startswith('-')
            and item.get('host') and not item['host'].startswith('-') for item in value):
        raise ValueError('nieprawidłowa lista serwerów')
    return data


# (name in the archive, description, location, validator, size limit)
SETTINGS = [
    ('data/favorites.json', 'ulubione zdjęcia', lambda: data_home() / 'omarchy-prism/favorites.json', _favorites, 8 << 20),
    ('data/bookmarks.json', 'zakładki katalogów', lambda: data_home() / 'omarchy-prism/bookmarks.json', _bookmarks, 128 << 10),
    ('data/servers.json', 'adresy serwerów SSH (bez haseł)', lambda: data_home() / 'omarchy-prism/servers.json', _servers, 256 << 10),
    ('data/language.json', 'język interfejsu', lambda: data_home() / 'omarchy-prism/language.json', _language, 4 << 10),
    ('config/appearance.json', 'krycie interfejsu, wygładzanie, podgląd i autoodtwarzanie filmów', lambda: config_home() / 'ky-prism/appearance.json', _appearance, 4 << 10),
]
# Older exports kept the same files in ky-prism/user-data/.
LEGACY_NAMES = {'favorites.json': 'data/favorites.json', 'bookmarks.json': 'data/bookmarks.json',
                'language.json': 'data/language.json', 'appearance.json': 'config/appearance.json'}


def no_links(path):
    """Refuse a target that is, or lies under, a symbolic link."""
    for item in (path, *path.parents):
        if item.is_symlink():
            raise ValueError(f'Dowiązanie symboliczne w ścieżce ustawień: {item}')


def current_settings():
    """Valid settings of this account as {archive name: bytes}."""
    found = {}
    for name, _, where, check, limit in SETTINGS:
        path = where()
        if not path.is_file():
            continue
        no_links(path)
        if path.stat().st_size > limit:
            raise ValueError(f'{path} przekracza limit {limit} B')
        try:
            found[name] = check(path.read_bytes())
        except ValueError as error:
            warn(f'Pominięto {path}: {error}')
    return found


def settings_tar(files, out):
    """Write a settings archive (mode 600) with a short description."""
    described = {name: text for name, text, *_ in SETTINGS}
    listing = '\n'.join(f'  {name}: {described[name]}' for name in files)
    readme = (f'ky-prism {version()} — ustawienia\nutworzono: {datetime.datetime.now():%Y-%m-%d %H:%M:%S}\n'
              f'zawartość:\n{listing}\nBez zdjęć i bez cache miniatur.\n'
              'Przywrócenie: ./run.sh restore ' + out.name + '\n').encode()
    out.parent.mkdir(parents=True, exist_ok=True)
    old = os.umask(0o077)
    try:
        with tarfile.open(out, 'w:gz') as tar:
            for name, data in [*files.items(), ('USTAWIENIA.txt', readme)]:
                info = tarfile.TarInfo(f'{SETTINGS_DIR}/{name}')
                info.size, info.mode, info.mtime = len(data), 0o600, int(datetime.datetime.now().timestamp())
                tar.addfile(info, io.BytesIO(data))
    finally:
        os.umask(old)
    os.chmod(out, 0o600)


def describe(files):
    described = {name: text for name, text, *_ in SETTINGS}
    return ', '.join(described[name] for name in files) or 'brak'


def read_member(tar, member, limit):
    if not member.isfile() or member.size > limit:
        raise ValueError(f'Nieprawidłowy wpis w kopii: {member.name}')
    return tar.extractfile(member).read()


def settings_from(path, depth=0):
    """Settings stored in a backup, a program backup or an export package."""
    allowed = {name: (check, limit) for name, _, _, check, limit in SETTINGS}
    found = {}
    with tarfile.open(path) as tar:
        for member in tar.getmembers():
            parts = Path(member.name).parts
            if '..' in parts or member.name.startswith('/'):
                raise ValueError(f'Niebezpieczna ścieżka w archiwum: {member.name}')
            name = None
            if len(parts) >= 2 and parts[0] == SETTINGS_DIR:
                name = '/'.join(parts[1:])
            elif len(parts) == 3 and parts[1] == 'user-data' and parts[2] in LEGACY_NAMES:
                name = LEGACY_NAMES[parts[2]]
            elif depth == 0 and len(parts) == 3 and parts[1] == 'ustawienia' and parts[2] == SETTINGS_ARCHIVE:
                inner = read_member(tar, member, 16 << 20)
                with tempfile.TemporaryDirectory(prefix='ky-prism-') as tmp:
                    nested = Path(tmp) / SETTINGS_ARCHIVE
                    nested.write_bytes(inner)
                    found.update(settings_from(nested, depth + 1))
                continue
            if name in allowed:
                check, limit = allowed[name]
                found[name] = check(read_member(tar, member, limit))
    return found


def write_settings(files):
    locations = {name: where for name, _, where, *_ in SETTINGS}
    for name, data in files.items():
        target = locations[name]()
        no_links(target)
        target.parent.mkdir(parents=True, exist_ok=True)
        fd, tmp = tempfile.mkstemp(prefix='.ky-prism-', dir=target.parent)
        try:
            with os.fdopen(fd, 'wb') as stream:
                stream.write(data)
                stream.flush()
                os.fsync(stream.fileno())
            os.chmod(tmp, 0o600)
            os.replace(tmp, target)
        finally:
            Path(tmp).unlink(missing_ok=True)


def unique(path):
    """Never overwrite an earlier backup made in the same second."""
    candidate, n = path, 1
    while candidate.exists():
        candidate = path.with_name(path.name.replace('.tar.gz', f'-{n}.tar.gz'))
        n += 1
    return candidate


def backups_dir(override=None):
    override = override or os.environ.get('PRISM_BACKUP_DIR')
    folder = Path(override).resolve() if override else ROOT / 'backups'
    folder.mkdir(parents=True, exist_ok=True)
    if not override:
        os.chmod(folder, 0o700)
    return folder


def restore(path):
    path = Path(path).resolve()
    if not path.is_file():
        raise ValueError(f'Brak pliku: {path}')
    files = settings_from(path)
    if not files:
        raise ValueError('W tym pliku nie ma ustawień ky-prism.')
    existing = current_settings()
    if existing:
        safety = unique(backups_dir() / f'ky-prism-ustawienia-przed-przywroceniem-{stamp()}.tar.gz')
        settings_tar(existing, safety)
        say(f'Obecne ustawienia zapisano wcześniej w: {safety}')
    write_settings(files)
    say(f'Przywrócono: {describe(files)}')
    print('  Uruchom ponownie ky-prism, jeśli jest otwarty.')


# ---------------------------------------------------------------- packages ---
def os_identity():
    system = platform.system()
    info = {'kernel': system, 'machine': platform.machine(), 'release': platform.release()}
    if system == 'Linux':
        values = {}
        try:
            for line in Path('/etc/os-release').read_text().splitlines():
                if '=' in line:
                    k, v = line.split('=', 1)
                    values[k] = v.strip('"')
        except OSError:
            pass
        info.update(id=values.get('ID', ''), version_id=values.get('VERSION_ID', ''),
                    name=values.get('PRETTY_NAME', 'Linux'))
    else:
        info.update(id=system.lower(), version_id=platform.release(), name=f'{system} {platform.release()}')
    return info


def system_name():
    return os_identity()['name'] + ' ' + platform.machine()


def install_text(archive_name, folder, prebuilt):
    """INSTALACJA.txt placed in every package."""
    first = ('Gotowy program w prebuilt/ pasuje tylko do systemu z KOPIA.txt; na innym systemie\n'
             './run.sh skompiluje ky-prism na miejscu.\n') if prebuilt else (
             'Program kompiluje się na miejscu (kilka minut); potrzebne pakiety instalator\n'
             'pobiera z oficjalnych repozytoriów systemu, pytając o hasło (sudo/doas).\n')
    return f"""ky-prism {version()} — instalacja z paczki
{'=' * 44}

{first}
1. Przygotuj system (raz; tylko Python 3 — resztę dobierze instalator):

   Ubuntu 24.04 / 26.04, Debian, Linux Mint:
       sudo apt install python3
   Arch Linux, Omarchy, Manjaro, EndeavourOS:
       sudo pacman -S --needed python
   Fedora:
       sudo dnf install python3
   FreeBSD 14 / 15 i OpenBSD 7.6+: root jest potrzebny tylko do pakietów
   systemowych (na BSD instaluje je wyłącznie root). Kompilacja, testy
   i instalacja ky-prism odbywają się na Twoim koncie, w ~/.local. Wybierz:
     A) skrypt instaluje pakiety sam przez sudo/doas — root raz:
          FreeBSD: pkg install -y python3 sudo   (visudo: %wheel ALL=(ALL:ALL) ALL)
          OpenBSD: pkg_add python%3
                   grep -qx 'permit persist :wheel' /etc/doas.conf || echo 'permit persist :wheel' >> /etc/doas.conf
        potem jako użytkownik z grupy wheel:  ./run.sh
     B) bez roota w skrypcie — root raz instaluje wszystkie pakiety:
          FreeBSD: pkg install -y git cmake pkgconf python3 qt6-base gtk4 libepoxy vips libraw lcms2 jpeg-turbo libglvnd mesa-libs desktop-file-utils xdg-utils
          OpenBSD: pkg_add git cmake python%3 qt6-qtbase gtk+4 libvips libraw lcms2 jpeg desktop-file-utils xdg-utils
        potem jako dowolny użytkownik:  ./run.sh import && ./run.sh install --bez-roota
   Szczegóły i różnice: docs/INSTALACJA.md

2. Rozpakuj i zainstaluj (jako zwykły użytkownik):

       tar xzf {archive_name}
       cd {folder}
       ./run.sh

   ./run.sh w rozpakowanej paczce pyta przed zmianami, potem przywraca ustawienia
   z paczki i instaluje ky-prism do ~/.local (program, menu aplikacji, ikona).
   Po kolei ręcznie:  ./run.sh import   (ustawienia)
                      ./run.sh install  (zależności, kompilacja, testy, instalacja)

3. Uruchom: ky-prism z menu aplikacji albo w terminalu:  ky-prism [zdjęcie]
   Jeśli polecenia nie ma w PATH (częste na FreeBSD/OpenBSD), dopisz do ~/.profile:
       export PATH="$HOME/.local/bin:$PATH"
   i zaloguj się ponownie.

Historia git (jeśli jest w paczce):  git clone ky-prism.git.bundle ky-prism
Szczegóły dla każdego systemu: docs/INSTALACJA.md
"""


def copy_sources(stage):
    for name in package.SOURCES + ['MANIFEST.json', '.gitignore']:
        src = ROOT / name
        if not src.exists():
            continue
        dst = stage / name
        if src.is_dir():
            shutil.copytree(src, dst, ignore=shutil.ignore_patterns('__pycache__'), symlinks=False)
        else:
            dst.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, dst)


def git_bundle(stage):
    if not shutil.which('git') or not (ROOT / '.git').exists():
        return False
    result = subprocess.run(['git', '-C', str(ROOT), 'bundle', 'create', str(stage / 'ky-prism.git.bundle'), '--all'],
                            capture_output=True)
    if result.returncode:
        warn('Nie udało się spakować historii git — paczka bez niej.')
    return result.returncode == 0


# --------------------------------------------------------- ready program ---
def starts(binary):
    """Empty when the program runs here, else what stopped it. Asking for its
    version is enough: with LD_BIND_NOW the loader must first find every
    library and every symbol, in the versions the program was linked with."""
    with tempfile.TemporaryDirectory(prefix='ky-prism-') as tmp:
        env = {key: os.environ[key] for key in ('PATH', 'LD_LIBRARY_PATH') if key in os.environ}
        env.update(HOME=tmp, PRISM_CACHE_DIR=tmp + '/cache', LD_BIND_NOW='1', LC_ALL='C.UTF-8')
        try:
            run = subprocess.run([str(binary), '--version'], capture_output=True, text=True, errors='replace',
                                 timeout=60, env=env, stdin=subprocess.DEVNULL)
        except (OSError, subprocess.TimeoutExpired) as error:
            return str(error)
    if run.returncode == 0:
        found = run.stdout.strip()
        return '' if found == 'ky-prism ' + version() else f'to {found or "inny program"}, a nie ky-prism {version()}'
    return run.stderr.strip() or f'kod wyjścia {run.returncode}'


def explain(problem):
    """The loader's message in a sentence: glibc, FreeBSD and OpenBSD."""
    newer = sorted(set(re.findall(r"version [`']?([A-Za-z]+_[0-9.]+)'? (?:.*)not found", problem)))
    if newer:
        libc = ''
        if any(name.startswith('GLIBC_') for name in newer):
            libc = f' (tu jest {c_library()})'
        return 'potrzebuje nowszych bibliotek: ' + ', '.join(newer) + libc
    absent = sorted(set(re.findall(r"(lib[^\s:'\"]+): cannot open shared object|"
                                   r"Shared object \"(lib[^\"]+)\" not found|"
                                   r"can't load library '(lib[^']+)'", problem)))
    if absent:
        return 'brakuje bibliotek: ' + ', '.join(''.join(names) for names in absent)
    return problem.splitlines()[0][:300] if problem else ''


def c_library():
    try:
        return os.confstr('CS_GNU_LIBC_VERSION') or ''
    except (AttributeError, ValueError, OSError):
        return ''  # the BSDs have their own


def _tool(*command):
    """Output of a system tool; empty where there is none."""
    try:
        return subprocess.run(command, capture_output=True, text=True, errors='replace', timeout=60,
                              env=dependencies.Environment(os.environ, LC_ALL='C')).stdout
    except (OSError, subprocess.SubprocessError):
        return ''


def newest(names):
    """Of versioned names like GLIBC_2.38 the newest of each kind."""
    best = {}
    for name in names:
        kind, _, number = name.rpartition('_')
        key = [int(part) for part in number.split('.') if part]
        if kind and (kind not in best or key > best[kind][0]):
            best[kind] = (key, number)
    return {kind: number for kind, (_, number) in best.items()}


def requirements(binary):
    """What the program asks of a system: libraries linked directly, the newest
    symbol versions in them, and the packages that carry them here."""
    needed = re.findall(r'\(?NEEDED\)?\s+(?:Shared library: )?\[?([^\s\]]+)', _tool('readelf', '-d', str(binary)))
    versions = newest(re.findall(r'Name: ((?:GLIBC|GLIBCXX|CXXABI|Qt)_[0-9.]+)', _tool('readelf', '-V', str(binary))))
    # "libz.so.1 => /lib/libz.so.1 (0x…)"; on OpenBSD a table that ends with the path.
    places = {}
    for line in _tool('ldd', str(binary)).splitlines():
        found = re.search(r'(/\S+)(?: \(0x[0-9a-f]+\))?$', line.strip())
        # OpenBSD lists the program itself as well.
        if found and not line.strip().endswith(':') and os.path.realpath(found[1]) != os.path.realpath(binary):
            places[Path(found[1]).name] = found[1]
            if '=>' in line:
                places[line.split('=>')[0].strip()] = found[1]
    # A library from somebody's own folder is not on any other computer.
    home = str(Path.home().resolve())
    own = sorted({path for path in places.values() if os.path.realpath(path).startswith(home + '/')})
    if own:
        raise ValueError('Program korzysta z bibliotek spoza systemu, więc nie zadziałałby na innym komputerze: '
                         + ', '.join(own))
    try:
        packages = dependencies.owners(dependencies.family(), [places[name] for name in needed if name in places])
    except (OSError, RuntimeError):
        packages = []
    return {'libraries': needed, 'versions': versions, 'packages': packages}


def described(system):
    """The requirements for a person, in lines."""
    asks = system.get('requires', {})
    versions = asks.get('versions', {})
    lines = [f"system: {system.get('name')} {system.get('machine')}"]
    if 'GLIBC' in versions:
        lines.append(f"biblioteka C: glibc {versions['GLIBC']} lub nowsza"
                     + (f" (zbudowano z {system['libc']})" if system.get('libc') else ''))
    if 'GLIBCXX' in versions:
        lines.append(f"biblioteka C++: libstdc++ z GLIBCXX_{versions['GLIBCXX']}"
                     + (f" i CXXABI_{versions['CXXABI']}" if 'CXXABI' in versions else '') + ' lub nowsza')
    if 'Qt' in versions:
        lines.append(f"Qt: {versions['Qt']} lub nowsze z serii 6")
    if asks.get('libraries'):
        lines.append('biblioteki: ' + ' '.join(asks['libraries']))
    if asks.get('packages'):
        lines.append('pakiety: ' + ' '.join(asks['packages']))
    if system.get('compiler'):
        lines.append('kompilator: ' + system['compiler'])
    lines.append('dekoder NVIDIA: ' + ('dołączony; używany z kartą NVIDIA i bibliotekami CUDA, bez nich pracuje procesor'
                                       if system.get('nvidia') else 'brak'))
    return lines


def add_prebuilt(stage, build, public=False):
    """The program of `build`, only if it runs here and is this version.
    public: made to be given to others."""
    binary = build / 'ky-prism'
    problem = starts(binary)
    if problem:
        raise ValueError(f'Zbudowany program nie nadaje się do paczki: {explain(problem)}')
    target = stage / 'prebuilt'
    target.mkdir()
    shutil.copy2(binary, target / 'ky-prism')
    module = package.nvjpeg_artifact(build)
    if module:
        shutil.copy2(module, target / 'libprism_nvjpeg.so')
    metadata = package.nvjpeg_metadata(build)
    if metadata:
        shutil.copy2(metadata, target / 'nvjpeg-build.json')
    # No path of this computer in what others get.
    private = {str(folder).encode() for folder in (ROOT, Path.home(), Path.home().resolve()) if len(str(folder)) > 5}
    for path in target.iterdir() if public else ():
        data = path.read_bytes()
        if any(folder in data for folder in private):
            raise ValueError(f'{path.name} zawiera ścieżki z tego komputera. Usuń katalog {build.name} i zbuduj ponownie.')
    compiler = build / 'kompilator.txt'
    system = dict(os_identity(), libc=c_library(), version=version(), nvidia=bool(module),
                  compiler=compiler.read_text().strip() if compiler.is_file() else '',
                  sha256=package.digest(target / 'ky-prism'), requires=requirements(binary))
    (target / 'SYSTEM.json').write_text(json.dumps(system, indent=2, ensure_ascii=False) + '\n')
    return system


def build_package(out, kind, settings, build=None, history=True, public=False):
    """Sources (+ git history, + the program of `build`, + settings) as one .tar.gz."""
    folder = f'ky-prism-{version()}'
    system = None
    with tempfile.TemporaryDirectory(prefix='ky-prism-paczka-') as tmp:
        stage = Path(tmp) / folder
        stage.mkdir()
        os.chmod(tmp, 0o700)
        say(f'Kopiowanie źródeł ({folder})')
        copy_sources(stage)
        # Checksums of exactly what is packed: ./run.sh verifies them first.
        package.write_manifest(stage)
        with_git = history and git_bundle(stage)
        if with_git:
            say('Dołączona historia git (ky-prism.git.bundle)')
        if build:
            system = add_prebuilt(stage, build, public)
            say(f'Dołączony gotowy program ({system_name()})')
        if settings:
            (stage / 'ustawienia').mkdir(mode=0o700)
            settings_tar(settings, stage / 'ustawienia' / SETTINGS_ARCHIVE)
            say(f'Dołączone ustawienia: {describe(settings)}')
        (stage / 'KOPIA.txt').write_text(
            f'ky-prism {version()}\nrodzaj: {kind}\nutworzono: {datetime.datetime.now():%Y-%m-%d %H:%M:%S}\n'
            f'system: {system_name()}\n'
            f"program: {'prebuilt/ky-prism (gotowy dla tego systemu; na innym ./run.sh kompiluje)' if build else 'do zbudowania: ./run.sh'}\n"
            f"ustawienia: {('ustawienia/' + SETTINGS_ARCHIVE + ' — ' + describe(settings)) if settings else 'brak'}\n"
            f"historia git: {'ky-prism.git.bundle' if with_git else 'brak'}\n"
            'bez zdjęć i bez cache miniatur\n'
            + ('\nGotowy program potrzebuje:\n' + ''.join(f'  {line}\n' for line in described(system)) if system else ''))
        (stage / 'INSTALACJA.txt').write_text(install_text(out.name, folder, bool(build)))
        out.parent.mkdir(parents=True, exist_ok=True)
        partial = out.with_name(out.name + '.part')
        old = os.umask(0o077)
        try:
            with tarfile.open(partial, 'w:gz') as tar:
                tar.add(stage, arcname=folder)
        finally:
            os.umask(old)
        os.replace(partial, out)
    os.chmod(out, 0o600 if settings else 0o644)
    out.with_name(out.name + '.sha256').write_text(package.digest(out) + '  ' + out.name + '\n')
    size = out.stat().st_size / 1048576
    print(f'  \033[32m✔\033[0m Paczka: {out} ({size:.1f} MiB)')
    return folder, system


def choose(question, first, second):
    if not (sys.stdin.isatty() and sys.stderr.isatty()):
        return 1
    print(f'{question}\n  1) {first}\n  2) {second}', file=sys.stderr)
    print('Wybór [1/2, Enter = 1]: ', end='', file=sys.stderr, flush=True)
    answer = sys.stdin.readline().strip()
    return 2 if answer == '2' else 1


def cmd_backup(args):
    what = args.what or ('program' if choose(
        'Co skopiować?',
        'ustawienia (ulubione, zakładki, język, krycie interfejsu)',
        'cały program: źródła, historia git, zbudowany program + ustawienia') == 2 else 'settings')
    folder = backups_dir(args.katalog)
    if what == 'settings':
        files = current_settings()
        if not files:
            raise ValueError('Brak ustawień ky-prism na tym koncie (nic do skopiowania).')
        out = unique(folder / f'ky-prism-ustawienia-{stamp()}.tar.gz')
        settings_tar(files, out)
        out.with_name(out.name + '.sha256').write_text(package.digest(out) + '  ' + out.name + '\n')
        print(f'  \033[32m✔\033[0m Kopia ustawień: {out}')
        print(f'  Zawartość: {describe(files)}')
        print(f'  Przywrócenie:  ./run.sh restore {out}')
        return
    build = ROOT / 'build'
    problem = explain(starts(build / 'ky-prism')) if (build / 'ky-prism').is_file() else 'brak'
    if problem:
        warn(f'Zbudowany program: {problem} (./run.sh build) — kopia bez gotowego programu.')
        build = None
    out = unique(folder / f'ky-prism-{version()}-kopia-programu-{stamp()}.tar.gz')
    name, _ = build_package(out, 'kopia programu (ten komputer, to konto)', current_settings(), build)
    print(f'  Przywrócenie ustawień:  ./run.sh restore {out}')
    print(f'  Przywrócenie programu:  tar xzf {out.name} && cd {name} && ./run.sh')
    print(f'  Historia git:           git clone {name}/ky-prism.git.bundle ky-prism')


def cmd_export(args):
    target = args.target or ('account' if choose(
        'Dokąd przenieść ky-prism?',
        'inny komputer albo system (źródła, kompilacja na miejscu — każdy obsługiwany system)',
        'inne konto na tym komputerze (także gotowy program — bez kompilacji)') == 2 else 'system')
    settings = {} if args.no_settings else current_settings()
    folder = Path(args.katalog).resolve() if args.katalog else ROOT / 'dist'
    if target == 'account':
        # Always: what lies in build/ may be older than the sources.
        subprocess.run(['sh', str(ROOT / 'run.sh'), 'program'], check=True)
        out = folder / f'ky-prism-{version()}-na-konto.tar.gz'
        name, _ = build_package(out, f'przeniesienie na inne konto ({system_name()})', settings, ROOT / 'build')
    else:
        out = folder / f'ky-prism-{version()}-przeniesienie.tar.gz'
        name, _ = build_package(out, 'przeniesienie na inny komputer lub system', settings)
    print()
    if target == 'account':
        print('  Na drugim koncie (ten sam komputer — bez kompilacji i bez sieci):')
        print(f'    cp {out} /tmp/ && chmod 644 /tmp/{out.name}   # albo inna droga, np. scp')
        print(f'    tar xzf {out.name} && cd {name}')
        print('    ./run.sh             # ustawienia z paczki + instalacja (pyta przed zmianami)')
        if settings:
            print('  Plik zawiera ustawienia (prawa 600) — usuń kopię z /tmp po przeniesieniu.')
    else:
        print('  Na nowym komputerze (Ubuntu 24.04/26.04, Debian, Fedora, Arch/Omarchy, FreeBSD, OpenBSD):')
        print(f'    tar xzf {out.name}')
        print(f'    cd {name}')
        print('    ./run.sh             # ustawienia z paczki, zależności, kompilacja, instalacja — pyta przed zmianami')
        print('  Wymagany tylko Python 3; instrukcja dla każdego systemu: INSTALACJA.txt w paczce.')
    print('  Po kolei ręcznie: ./run.sh import (ustawienia), ./run.sh install (instalacja)')


def cmd_binary(args):
    """No settings and no git history: made to be given to others."""
    build = Path(args.build).resolve()
    here = os_identity()
    tag = re.sub(r'[^A-Za-z0-9._]+', '-', '-'.join(
        part for part in (here['id'] or here['kernel'].lower(), here['version_id'], here['machine']) if part)).strip('-')
    folder = Path(args.katalog).resolve() if args.katalog else ROOT / 'dist'
    out = folder / f'ky-prism-{version()}-{tag}.tar.gz'
    name, system = build_package(out, f'gotowy program dla {system_name()}', {}, build, history=False, public=True)
    print('\n  Program potrzebuje:')
    for line in described(system):
        print('    ' + line)
    print('\n  Na innym komputerze z tym samym systemem (bez kompilacji; brakujące pakiety doinstaluje):')
    print(f'    tar xzf {out.name} && cd {name} && ./run.sh install')


def bundled_settings():
    return ROOT / 'ustawienia' / SETTINGS_ARCHIVE


def cmd_import(args):
    path = Path(args.file) if args.file else bundled_settings()
    if not path.is_file():
        raise ValueError('Brak ustawień w paczce (ustawienia/' + SETTINGS_ARCHIVE + '). Podaj plik: ./run.sh import PLIK')
    restore(path)


def release(value):
    """14.3-RELEASE-p5 and 14.3-RELEASE are one system."""
    found = re.match(r'[0-9]+(\.[0-9]+)?', value or '')
    return found.group() if found else value or ''


def prebuilt():
    """The ready program of this package here: (works, why not, packages that
    may be missing). Only the system it was built on is tried: the same
    libraries elsewhere may be built differently."""
    binary = ROOT / 'prebuilt/ky-prism'
    meta = ROOT / 'prebuilt/SYSTEM.json'
    if not binary.is_file() or not meta.is_file():
        return False, 'W paczce nie ma gotowego programu.', []
    built = json.loads(meta.read_text())
    here = os_identity()
    if (any(built.get(key) != here.get(key) for key in ('kernel', 'machine', 'id'))
            or release(built.get('version_id')) != release(here.get('version_id'))):
        return False, f"Gotowy program jest dla {built.get('name')} {built.get('machine')}, a tu jest {system_name()}.", []
    if built.get('sha256', '') not in ('', package.digest(binary)):
        return False, 'Gotowy program w paczce jest uszkodzony.', []
    problem = starts(binary)
    if not problem:
        return True, '', []
    packages = built.get('requires', {}).get('packages', [])
    if any(not isinstance(name, str) or not re.fullmatch(r'[A-Za-z0-9][A-Za-z0-9+._-]*', name) for name in packages):
        raise ValueError('Nieprawidłowa lista pakietów w paczce')
    return False, 'Gotowy program ' + explain(problem) + '.', packages


def cmd_prebuilt_ready(args):
    """0: works; 1: compile; 3: packages are missing and root is not allowed."""
    ready, why, packages = prebuilt()
    if not ready and packages:
        kind = dependencies.family()
        names = [name for name in dict.fromkeys(packages + dependencies.RUNTIME_PACKAGES[kind])]
        have = dependencies.installed(kind, names)
        names = [name for name in names if name not in have]
        if any(name in packages for name in names):
            say(why)
            try:
                prefix = [] if args.no_root else dependencies.privilege()
                if not args.no_root and kind == 'debian':
                    subprocess.run([*prefix, 'apt-get', 'update'], check=False)
                names = dependencies.available(kind, names)
                command = dependencies.command_for(kind, names)
                shown = prefix or (['doas'] if kind == 'openbsd' else ['sudo']) if os.geteuid() else []
                print('Brakujące pakiety: ' + ' '.join([*shown, *command]))
                if args.no_root and os.geteuid():
                    print('Niech root wykona to raz, potem ponów: ./run.sh install --bez-roota')
                    sys.exit(3)
                dependencies.run_root(prefix, command, check=False)
            except (RuntimeError, subprocess.SubprocessError) as error:
                warn(str(error))
            ready, why, _ = prebuilt()
    if ready:
        return
    say(why + ' Program zostanie skompilowany na miejscu.')
    sys.exit(1)


def cmd_first_run(args):
    info = (ROOT / 'KOPIA.txt').read_text()
    print(info)
    settings = bundled_settings().is_file()
    plan = ['ustawienia z paczki zastąpią obecne (wcześniej kopia do backups/)'] if settings else []
    ready, why, packages = prebuilt() if (ROOT / 'prebuilt/ky-prism').is_file() else (False, '', [])
    plan.append('instalacja ky-prism do ~/.local' + (
        ' (gotowy program)' if ready else
        ' (gotowy program i brakujące pakiety z repozytoriów systemu)' if packages else
        ' (zależności z repozytoriów systemu, kompilacja, testy)'))
    if why:
        say(why)
    manual = ('./run.sh import && ' if settings else '') + './run.sh install'
    print('Pierwsze uruchomienie paczki:\n  - ' + '\n  - '.join(plan))
    if not sys.stdin.isatty():
        print('Bez terminala niczego nie zmieniam. Ręcznie: ' + manual)
        return
    print('Kontynuować? [T/n]: ', end='', flush=True)
    if sys.stdin.readline().strip().lower() in ('n', 'nie', 'no'):
        print('Pominięto. Później: ' + manual)
        (ROOT / FIRST_RUN_MARK).write_text(f'pominięto {datetime.datetime.now():%Y-%m-%d %H:%M:%S}\n')
        return
    if settings:
        restore(bundled_settings())
    result = subprocess.run(['sh', str(ROOT / 'run.sh'), 'install'])
    if result.returncode:
        sys.exit(result.returncode)
    (ROOT / FIRST_RUN_MARK).write_text(f'zainstalowano {datetime.datetime.now():%Y-%m-%d %H:%M:%S}\n')


def main():
    parser = argparse.ArgumentParser(prog='./run.sh', description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='action', required=True)
    p = sub.add_parser('backup')
    p.add_argument('--ustawienia', '--settings', dest='what', action='store_const', const='settings')
    p.add_argument('--program', '--full', dest='what', action='store_const', const='program')
    p.add_argument('--katalog', help=argparse.SUPPRESS)
    p.set_defaults(run=cmd_backup)
    p = sub.add_parser('restore')
    p.add_argument('file')
    p.set_defaults(run=lambda a: restore(a.file))
    p = sub.add_parser('export')
    p.add_argument('--system', '--komputer', dest='target', action='store_const', const='system')
    p.add_argument('--konto', '--account', dest='target', action='store_const', const='account')
    p.add_argument('--bez-ustawien', '--bez-ustawień', '--no-settings', dest='no_settings', action='store_true')
    p.add_argument('--katalog', help=argparse.SUPPRESS)
    p.set_defaults(run=cmd_export)
    p = sub.add_parser('import')
    p.add_argument('file', nargs='?')
    p.set_defaults(run=cmd_import)
    p = sub.add_parser('z-paczki')
    p.set_defaults(run=cmd_first_run)
    p = sub.add_parser('binarka')
    p.add_argument('--build', default=str(ROOT / 'build-binarka'))
    p.add_argument('--katalog')
    p.set_defaults(run=cmd_binary)
    p = sub.add_parser('prebuilt-ready')
    p.add_argument('--bez-roota', '--no-root', dest='no_root', action='store_true')
    p.set_defaults(run=cmd_prebuilt_ready)
    args = parser.parse_args()
    args.run(args)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, RuntimeError, tarfile.TarError, subprocess.CalledProcessError, json.JSONDecodeError) as error:
        print('\033[1;31m[ky-prism]\033[0m ' + str(error), file=sys.stderr)
        sys.exit(1)
