#!/usr/bin/env python3
"""Dependency preflight. Installs only missing requirements using system packages.

Supported: Ubuntu >= 24.04, Debian >= 13, Fedora >= 40, RHEL 10 (also
AlmaLinux, Rocky, CentOS Stream 10; with CRB, EPEL and Remi-safe), Arch/Omarchy
(and Arch-based), FreeBSD >= 14, OpenBSD >= 7.6. Requires GTK >= 4.12 and
Qt >= 6.4.

Video preview is optional: its packages are installed in a second step that
never fails the installation, and only those the system offers.

Photos on SSH servers are optional as well: sshfs and ssh are proposed once,
at the end of an installation made in a terminal. A refusal is remembered.
"""
import argparse
import os
from pathlib import Path
import platform
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import urllib.request

# The window is GTK 4; the decoder/cache engine uses the non-visual Qt modules.
# Qt Widgets/Test are optional: only the legacy front end and its tests use them.
MODULES = ['gtk4', 'gtk4-unix-print', 'epoxy', 'Qt6Core', 'Qt6Gui', 'Qt6Concurrent', 'vips-cpp', 'libraw', 'egl', 'gl', 'zlib']

# System package names per family. FreeBSD/OpenBSD names are the ports'
# package names (pkg / pkg_add); pkg-config, make and the C++ compiler are in
# the BSD base system.
PACKAGES = {
    'arch': ['base-devel', 'cmake', 'pkgconf', 'python', 'qt6-base', 'gtk4', 'libepoxy', 'libvips', 'libheif', 'libraw',
             'libglvnd', 'libjpeg-turbo', 'lcms2', 'zlib', 'util-linux', 'udisks2', 'desktop-file-utils', 'xdg-utils'],
    'debian': ['build-essential', 'cmake', 'pkg-config', 'python3', 'qt6-base-dev', 'qt6-base-dev-tools',
               'libgtk-4-dev', 'libepoxy-dev', 'libvips-dev', 'libheif-plugin-libde265',
               'libraw-dev', 'liblcms2-dev',
               'libjpeg-dev', 'zlib1g-dev', 'libglvnd-dev', 'libegl-dev', 'libgl-dev', 'util-linux', 'udisks2',
               'desktop-file-utils', 'xdg-utils'],
    'fedora': ['gcc-c++', 'make', 'cmake', 'pkgconf-pkg-config', 'python3', 'qt6-qtbase-devel', 'gtk4-devel',
               'libepoxy-devel', 'vips-devel', 'LibRaw-devel', 'lcms2-devel', 'libjpeg-turbo-devel', 'zlib-devel',
               'libglvnd-devel', 'mesa-libEGL-devel', 'mesa-libGL-devel', 'util-linux', 'udisks2',
               'desktop-file-utils', 'xdg-utils'],
    # Enterprise Linux 10: BaseOS/AppStream, LibRaw from EPEL, libvips from
    # Remi-safe (neither RHEL nor EPEL 10 has it); zlib-devel is a Provides
    # of zlib-ng-compat-devel.
    'rhel': ['gcc-c++', 'make', 'cmake', 'pkgconf-pkg-config', 'python3', 'qt6-qtbase-devel', 'gtk4-devel',
             'libepoxy-devel', 'vips-devel', 'LibRaw-devel', 'lcms2-devel', 'libjpeg-turbo-devel', 'zlib-devel',
             'libglvnd-devel', 'mesa-libEGL-devel', 'mesa-libGL-devel', 'util-linux', 'udisks2',
             'desktop-file-utils', 'xdg-utils'],
    'freebsd': ['cmake', 'pkgconf', 'python3', 'qt6-base', 'gtk4', 'libepoxy', 'vips', 'libraw', 'lcms2',
                'jpeg-turbo', 'libglvnd', 'mesa-libs', 'desktop-file-utils', 'xdg-utils'],
    # OpenBSD: libepoxy, EGL and GL come with the X11 base sets (xbase).
    'openbsd': ['cmake', 'python%3', 'qt6-qtbase', 'gtk+4', 'libvips', 'libraw', 'lcms2', 'jpeg',
                'desktop-file-utils', 'xdg-utils'],
}

# HEIC and AVIF photos. Fedora and Enterprise Linux: a module of libvips in a
# package of its own, only suggested, and weak dependencies are off. Debian and
# Ubuntu: a faster decoder of AVIF (12 Mpx in 107 ms instead of 250); libheif
# prefers it by itself.
PHOTO_PACKAGES = {'fedora': ['vips-heif'], 'rhel': ['vips-heif'], 'debian': ['libheif-plugin-dav1d']}

# Films decoded by AMD's and Intel's graphics: the VA-API driver, by the maker
# of the graphics (Intel: new and old models). Without it the processor decodes
# them. Names a release does not have are left out. NVIDIA brings its own.
GRAPHICS_PACKAGES = {
    'arch': {'AMD': ['mesa'], 'Intel': ['intel-media-driver', 'libva-intel-driver']},
    'debian': {'AMD': ['mesa-va-drivers'], 'Intel': ['intel-media-va-driver', 'i965-va-driver']},
    'fedora': {'AMD': ['mesa-va-drivers'], 'Intel': ['libva-intel-media-driver', 'intel-media-driver']},
    'rhel': {'AMD': ['mesa-va-drivers'], 'Intel': ['libva-intel-media-driver', 'intel-media-driver']},
}
GRAPHICS_MAKERS = {'0x1002': 'AMD', '0x8086': 'Intel', '0x10de': 'NVIDIA'}

# A ready program (./run.sh binarka) needs the libraries it was linked with
# (their packages are written down when it is built) and these.
RUNTIME_PACKAGES = {
    'arch': ['libheif', 'udisks2', 'desktop-file-utils', 'xdg-utils'],
    'debian': ['libheif-plugin-libde265', 'libheif-plugin-dav1d', 'udisks2', 'desktop-file-utils', 'xdg-utils'],
    'fedora': ['vips-heif', 'udisks2', 'desktop-file-utils', 'xdg-utils'],
    'rhel': ['vips-heif', 'udisks2', 'desktop-file-utils', 'xdg-utils'],
    'freebsd': ['desktop-file-utils', 'xdg-utils'],
    'openbsd': ['desktop-file-utils', 'xdg-utils'],
}

# Video preview, per family. Installing GTK never brings the codecs and weak
# dependencies are off, so every plugin package is named. ky-prism plays with
# its own GStreamer pipeline (not GTK's media module), so building it needs
# GStreamer's development files; Arch and the BSDs ship them with the
# libraries. Names a release lacks (repositories not enabled) are left out.
VIDEO_PACKAGES = {
    'arch': ['ffmpeg', 'gstreamer', 'gst-plugins-base', 'gst-plugins-good', 'gst-plugins-bad', 'gst-plugins-ugly',
             'gst-libav', 'gst-plugin-va'],
    'debian': ['ffmpeg', 'gstreamer1.0-tools', 'gstreamer1.0-plugins-base', 'gstreamer1.0-plugins-good',
               'gstreamer1.0-plugins-bad', 'gstreamer1.0-plugins-ugly', 'gstreamer1.0-libav',
               'gstreamer1.0-plugins-extra', 'gstreamer1.0-pulseaudio', 'libgstreamer1.0-dev',
               'libgstreamer-plugins-base1.0-dev'],
    'fedora': ['ffmpeg-free', 'gstreamer1', 'gstreamer1-plugins-base', 'gstreamer1-plugins-good',
               'gstreamer1-plugins-bad-free', 'gstreamer1-plugins-ugly-free', 'gstreamer1-plugin-libav',
               'gstreamer1-plugin-openh264', 'gstreamer1-devel', 'gstreamer1-plugins-base-devel'],
    # AppStream, plus ffmpeg-free and gstreamer1-plugin-libav from EPEL 10;
    # the -devel packages from CRB. H.264, HEVC, WMV3 and AV1 in software
    # only with RPM Fusion.
    'rhel': ['ffmpeg-free', 'gstreamer1', 'gstreamer1-plugins-base', 'gstreamer1-plugins-good',
             'gstreamer1-plugins-bad-free', 'gstreamer1-plugins-ugly-free', 'gstreamer1-plugin-libav',
             'gstreamer1-devel', 'gstreamer1-plugins-base-devel'],
    # No NVIDIA decoders on the BSDs.
    'freebsd': ['ffmpeg', 'gstreamer1', 'gstreamer1-plugins', 'gstreamer1-plugins-good',
                'gstreamer1-plugins-bad', 'gstreamer1-plugins-ugly', 'gstreamer1-libav', 'gstreamer1-plugins-vorbis',
                'gstreamer1-plugins-opus', 'gstreamer1-plugins-ogg', 'gstreamer1-plugins-aom',
                'gstreamer1-plugins-pulse'],
    'openbsd': ['ffmpeg', 'gstreamer1', 'gst-plugins-base', 'gst-plugins-good', 'gst-plugins-bad', 'gst-plugins-ugly',
                'gst-libav'],
}

# Photos and videos on SSH servers (SFTP): sshfs shows the server as a folder,
# ssh logs in. A group of its own, so a name one system does not have can
# never stop the packages above.
REMOTE_PACKAGES = {
    'arch': ['sshfs', 'openssh'],
    'debian': ['sshfs', 'openssh-client'],
    'fedora': ['fuse-sshfs', 'openssh-clients'],
    # fuse-sshfs from EPEL 10.
    'rhel': ['fuse-sshfs', 'openssh-clients'],
    # ssh is in the base system.
    'freebsd': ['fusefs-sshfs'],
    'openbsd': ['sshfs-fuse'],
}
REMOTE_HINTS = {
    'freebsd': 'FreeBSD: aby zwykły użytkownik mógł połączyć się z serwerem, root wykonuje: kldload fusefs '
               'oraz sysctl vfs.usermount=1 (na stałe: sysrc kld_list+=fusefs i wpis w /etc/sysctl.conf).',
    'openbsd': 'OpenBSD: serwer może podłączyć tylko root; okno „Serwer SSH” pokaże gotowe polecenie doas.',
}

# Enterprise Linux: signing keys checked against the fingerprints Fedora and
# Remi publish before anything is imported (the same as the release installer).
RHEL_KEYS = {
    '10': [('https://dl.fedoraproject.org/pub/epel/RPM-GPG-KEY-EPEL-10', '7D8D15CBFC4E62688591FB2633D98517E37ED158'),
           ('https://rpms.remirepo.net/RPM-GPG-KEY-remi2024', 'CF1DF0057CE85DFF5B2F2A37C2FD3B2C2A0948E4')],
}
RHEL_IDS = {'rhel', 'centos', 'almalinux', 'rocky'}


def os_release():
    values = {}
    for line in Path('/etc/os-release').read_text().splitlines():
        if '=' in line:
            k, v = line.split('=', 1)
            values[k] = v.strip('"')
    return values


def family():
    system = platform.system()
    if system == 'FreeBSD':
        return 'freebsd'
    if system == 'OpenBSD':
        return 'openbsd'
    values = os_release()
    ids = {values.get('ID', ''), *values.get('ID_LIKE', '').split()}
    if ids & {'arch', 'omarchy'}:
        return 'arch'
    if ids & {'debian', 'ubuntu'}:
        return 'debian'
    # Before Fedora: RHEL says ID_LIKE="centos fedora", Alma/Rocky "rhel …".
    if ids & RHEL_IDS:
        return 'rhel'
    if ids & {'fedora'}:
        return 'fedora'
    raise RuntimeError('Obsługiwane: Ubuntu >=24.04, Debian >=13, Fedora >=40, RHEL/AlmaLinux/Rocky/CentOS Stream 10, '
                       'Arch/Omarchy, FreeBSD >=14, OpenBSD >=7.6; wymagane GTK >=4.12 i Qt >=6.4.')


def tools(kind):
    """Commands the build and the installer need on this system."""
    compiler = 'c++' if kind in ('freebsd', 'openbsd') else 'g++'
    result = ['cmake', 'pkg-config', compiler, 'make', 'python3']
    if kind not in ('freebsd', 'openbsd'):
        # Pendrive support (Linux): block devices and mounting without root.
        result += ['lsblk', 'udisksctl']
    result.append('update-desktop-database')
    return result


def missing(kind=None):
    kind = kind or family()
    result = [name for name in tools(kind) if not shutil.which(name)]
    if shutil.which('pkg-config'):
        result += [name for name in MODULES
                   if subprocess.run(['pkg-config', '--exists', name], capture_output=True).returncode]
        if subprocess.run(['pkg-config', '--atleast-version=6.4', 'Qt6Core'], capture_output=True).returncode:
            result.append('Qt >= 6.4')
        if subprocess.run(['pkg-config', '--atleast-version=4.12', 'gtk4'], capture_output=True).returncode:
            result.append('GTK >= 4.12')
    else:
        result += MODULES
    return list(dict.fromkeys(result))


# Videos (optional: photos work without them). Each need is met by any one of
# the GStreamer elements listed; NVIDIA's decoders count where present.
VIDEO_ELEMENTS = {
    'odtwarzanie (playbin)': ('playbin',),
    'klatki dla okna (appsink)': ('appsink',),
    'konwersja obrazu (videoconvert)': ('videoconvert',),
    'skalowanie obrazu (videoscale)': ('videoscale',),
    'obrót filmów z telefonu (videoflip)': ('videoflip',),
    'MP4/MOV/3GP': ('qtdemux',),
    'MKV/WebM': ('matroskademux',),
    'AVI': ('avidemux',),
    'WMV/ASF': ('asfdemux', 'avdemux_asf'),
    'MPEG': ('mpegpsdemux', 'avdemux_mpeg'),
    'H.264': ('avdec_h264', 'openh264dec', 'nvh264dec', 'vah264dec'),
    'H.265/HEVC': ('avdec_h265', 'nvh265dec', 'vah265dec', 'libde265dec'),
    'VP8': ('vp8dec', 'avdec_vp8', 'nvvp8dec'),
    'VP9': ('vp9dec', 'avdec_vp9', 'nvvp9dec', 'vavp9dec'),
    'AV1': ('dav1ddec', 'av1dec', 'avdec_av1', 'nvav1dec', 'vaav1dec'),
    'MPEG-1/2': ('mpeg2dec', 'avdec_mpeg2video', 'nvmpeg2videodec'),
    'MPEG-4': ('avdec_mpeg4', 'nvmpeg4videodec'),
    'WMV': ('avdec_wmv3', 'avdec_wmv2'),
    'AAC': ('avdec_aac', 'faad', 'fdkaacdec'),
    'MP3': ('mpg123audiodec', 'avdec_mp3'),
    'Opus/Vorbis': ('opusdec',),
}


def gstreamer_headers():
    """GStreamer's development files, needed to build ky-prism's player."""
    return subprocess.run(['pkg-config', '--exists', 'gstreamer-1.0 >= 1.20', 'gstreamer-app-1.0',
                           'gstreamer-video-1.0'], capture_output=True).returncode == 0


def ffmpeg_decoders():
    run = subprocess.run(['ffmpeg', '-hide_banner', '-decoders'], capture_output=True, text=True, timeout=30)
    names = set()
    for line in run.stdout.splitlines():
        parts = line.split()
        if len(parts) > 1 and len(parts[0]) == 6 and parts[0][0] in 'VAS':
            names.add(parts[1])
    return names


def video_missing(kind=None):
    """What video preview still lacks; photos are not affected."""
    result = [name for name in ('ffmpeg', 'ffprobe') if not shutil.which(name)]
    if shutil.which('ffmpeg'):
        # Thumbnails: iPhone and camera videos are H.264 or HEVC.
        try:
            decoders = ffmpeg_decoders()
        except (OSError, subprocess.SubprocessError):
            decoders = set()
        if decoders:
            for need, names in (('H.264', {'h264', 'libopenh264', 'h264_cuvid'}), ('HEVC', {'hevc', 'hevc_cuvid'})):
                if not decoders & names:
                    result.append('ffmpeg: dekoder ' + need)
    inspect = shutil.which('gst-inspect-1.0')
    if not inspect:
        return result + ['gst-inspect-1.0 (narzędzia GStreamera)']
    if shutil.which('pkg-config') and not gstreamer_headers():
        result.append('pliki nagłówkowe GStreamera (budowa odtwarzacza)')
    for need, elements in VIDEO_ELEMENTS.items():
        if not any(subprocess.run([inspect, '--exists', element], capture_output=True).returncode == 0
                   for element in elements):
            result.append('GStreamer: ' + need)
    return result


def command_for(kind, names):
    if kind == 'arch':
        return ['pacman', '-S', '--needed', *names]
    if kind == 'debian':
        return ['apt-get', 'install', '--no-install-recommends', *names]
    if kind in ('fedora', 'rhel'):
        return ['dnf', 'install', '--setopt=install_weak_deps=False', *names]
    if kind == 'freebsd':
        return ['pkg', 'install', *names]
    return ['pkg_add', *names]


def plan(kind=None):
    kind = kind or family()
    return command_for(kind, PACKAGES[kind])


class Environment(dict):
    """The user's environment for a system tool. It may hold passwords and
    addresses, so it never shows in an error message or a log."""

    def __repr__(self):
        return '<Environment>'


def _query(command):
    return subprocess.run(command, capture_output=True, text=True, timeout=300,
                          env=Environment(os.environ, LC_ALL='C'))


def installed(kind, names):
    """Packages of `names` already installed (empty when it cannot tell)."""
    try:
        if kind == 'debian':
            out = _query(['dpkg-query', '-W', '-f=${Package} ${db:Status-Status}\n', *names]).stdout
            return {line.split()[0] for line in out.splitlines() if line.endswith(' installed')}
        if kind in ('fedora', 'rhel'):
            # "package X is not installed" lines have spaces; names do not.
            out = _query(['rpm', '-q', '--qf', '%{NAME}\n', *names]).stdout
            return {line for line in out.splitlines() if line and ' ' not in line} & set(names)
        if kind == 'arch':
            return {line.split()[0] for line in _query(['pacman', '-Q', *names]).stdout.splitlines() if line}
        if kind == 'freebsd':
            return set(_query(['pkg', 'query', '%n', *names]).stdout.split()) & set(names)
        return {name for name in names if _query(['pkg_info', '-q', '-e', name + '-*']).returncode == 0}
    except (OSError, subprocess.SubprocessError):
        return set()


def available(kind, names, cached=False):
    """Names the package manager offers here. Debian/Ubuntu and Fedora/EL are
    asked (their lists differ by release and enabled repositories); on a
    failed query every name is kept. `cached`: dnf reads only its cache."""
    try:
        if kind == 'debian':
            have, name = set(), None
            for line in _query(['apt-cache', 'policy', *names]).stdout.splitlines():
                if line and not line[0].isspace() and line.endswith(':'):
                    name = line[:-1]
                elif name and line.strip().startswith('Candidate:') and line.split(':', 1)[1].strip() != '(none)':
                    have.add(name)
            return [name for name in names if name in have]
        if kind in ('fedora', 'rhel'):
            run = _query(['dnf', '-q', *(['-C'] if cached else []), 'repoquery', '--qf', '%{name}\n', *names])
            if run.returncode == 0:
                have = set(run.stdout.split())
                return [name for name in names if name in have]
    except (OSError, subprocess.SubprocessError):
        pass
    return list(names)


def owners(kind, paths):
    """Packages that carry these files, in order; files of no package (the
    base system of the BSDs) are left out."""
    result = []
    for path in paths:
        # Merged /usr: the package may name the same file without the prefix.
        real = os.path.realpath(path)
        names = list(dict.fromkeys([real, str(path), real.removeprefix('/usr')]))
        for name in names:
            command = {'debian': ['dpkg-query', '-S', name], 'arch': ['pacman', '-Qqo', name],
                       'fedora': ['rpm', '-qf', '--qf', '%{NAME}\n', name],
                       'rhel': ['rpm', '-qf', '--qf', '%{NAME}\n', name],
                       'freebsd': ['pkg', 'which', '-q', name], 'openbsd': ['pkg_info', '-E', name]}[kind]
            try:
                run = _query(command)
            except (OSError, subprocess.SubprocessError):
                return result
            lines = [line for line in run.stdout.splitlines() if line.strip()]
            if run.returncode or not lines:
                continue
            if kind == 'debian':
                # "libc6:amd64: /path"; diversions have lines of their own.
                lines = [line for line in lines if not line.startswith('diversion ')]
                package = lines[0].split(': ')[0].split(',')[0].split(':')[0] if lines else ''
            elif kind == 'openbsd':
                package = lines[0].split(': ')[-1]
            else:
                package = lines[0]
            if kind in ('freebsd', 'openbsd'):
                package = re.sub(r'-\d.*$', '', package.strip())  # name-version
            if package.strip() and package.strip() not in result:
                result.append(package.strip())
            break
    return result


def photo_plan(kind, cached=False):
    """The command that adds the packages for HEIC and AVIF, or None."""
    names = PHOTO_PACKAGES.get(kind, [])
    have = installed(kind, names) if names else set()
    names = [name for name in names if name not in have]
    names = available(kind, names, cached) if names else []
    return command_for(kind, names) if names else None


def graphics():
    """Makers of the graphics in this computer (Linux), e.g. {'AMD', 'NVIDIA'}."""
    makers = set()
    for path in Path('/sys/class/drm').glob('card*/device/vendor'):
        try:
            makers.add(GRAPHICS_MAKERS.get(path.read_text().strip(), ''))
        except OSError:
            pass
    return makers - {''}


def graphics_plan(kind, cached=False):
    """The command that adds the films' drivers for AMD and Intel, or None."""
    packages = GRAPHICS_PACKAGES.get(kind, {})
    names = [name for maker in sorted(graphics()) for name in packages.get(maker, [])]
    have = installed(kind, names) if names else set()
    names = [name for name in names if name not in have]
    names = available(kind, names, cached) if names else []
    return command_for(kind, names) if names else None


def extras(kind, cached=False):
    """Packages that make more photos and films work well. Each is optional:
    what for, and the command. Asked for only where they are missing."""
    plans = (('Zdjęcia HEIC i AVIF', photo_plan(kind, cached)),
             ('Filmy na grafice AMD i Intel (sterownik VA-API)', graphics_plan(kind, cached)))
    return [(what, command) for what, command in plans if command]


def video_plan(kind, cached=False):
    """The command that adds the video packages still missing, or None."""
    names = [name for name in VIDEO_PACKAGES[kind] if name not in installed(kind, VIDEO_PACKAGES[kind])]
    names = available(kind, names, cached) if names else []
    return command_for(kind, names) if names else None


def remote_missing():
    """What connecting to SSH servers still lacks; nothing else is affected."""
    unmount = 'fusermount3' if platform.system() == 'Linux' else 'umount'
    # Not in every user's PATH on the BSDs.
    path = os.environ.get('PATH', os.defpath) + ':/sbin:/usr/sbin:/usr/local/sbin'
    return [name for name in ('sshfs', 'ssh', unmount) if not shutil.which(name, path=path)]


def remote_plan(kind, cached=False):
    """The command that adds the packages for SSH servers, or None."""
    have = installed(kind, REMOTE_PACKAGES[kind])
    names = [name for name in REMOTE_PACKAGES[kind] if name not in have]
    names = available(kind, names, cached) if names else []
    return command_for(kind, names) if names else None


def rhel_major():
    return os_release().get('VERSION_ID', '').split('.')[0]


def rhel_repos_missing():
    """Of CRB, EPEL and Remi-safe, those not enabled."""
    run = _query(['dnf', '-q', 'repolist', '--enabled'])
    ids = {line.split()[0] for line in run.stdout.splitlines() if line.strip()}
    result = []
    if not any(name == 'crb' or name.startswith('codeready-builder') for name in ids):
        result.append('CRB')
    if 'epel' not in ids:
        result.append('EPEL')
    if 'remi-safe' not in ids:
        result.append('Remi-safe')
    return result


def rhel_repo_commands(major):
    crb = ('subscription-manager repos --enable codeready-builder-for-rhel-' + major + '-$(arch)-rpms'
           if os_release().get('ID') == 'rhel' else 'dnf config-manager --set-enabled crb')
    return [crb, 'dnf install https://dl.fedoraproject.org/pub/epel/epel-release-latest-' + major + '.noarch.rpm '
            'https://rpms.remirepo.net/enterprise/remi-release-' + major + '.rpm']


def key_fingerprint(path, home):
    run = subprocess.run(['gpg', '--no-options', '--homedir', str(home), '--batch', '--with-colons', '--show-keys',
                          str(path)], check=True, text=True, capture_output=True)
    lines = run.stdout.splitlines()
    if sum(line.startswith('pub:') for line in lines) != 1:
        raise RuntimeError('Nieoczekiwana liczba kluczy w pliku klucza')
    return next(line.split(':')[9] for line in lines if line.startswith('fpr:'))


def setup_rhel(prefix, major):
    """Only with --repozytoria: CRB, then EPEL and Remi release packages,
    each signing key checked against its published fingerprint first."""
    if major not in RHEL_KEYS:
        raise RuntimeError('Automatyczne repozytoria tylko dla Enterprise Linux 10; włącz CRB, EPEL i Remi-safe sam.')
    if platform.machine() not in ('x86_64', 'amd64'):
        raise RuntimeError('Automatyczne repozytoria tylko dla x86_64; włącz CRB, EPEL i Remi-safe sam.')
    run_root(prefix, ['dnf', 'install', 'gnupg2', 'dnf-plugins-core', 'ca-certificates'])
    if os_release().get('ID') == 'rhel':
        run_root(prefix, ['subscription-manager', 'repos',
                          '--enable=codeready-builder-for-rhel-' + major + '-' + platform.machine() + '-rpms'])
    else:
        run_root(prefix, ['dnf', 'config-manager', '--set-enabled', 'crb'])
    with tempfile.TemporaryDirectory(prefix='ky-prism-keys-') as tmp:
        directory = Path(tmp)
        os.chmod(directory, 0o700)
        for index, (url, expected) in enumerate(RHEL_KEYS[major]):
            with urllib.request.urlopen(url, timeout=30) as response:
                if not response.geturl().startswith('https://'):
                    raise RuntimeError('Klucz przekierowany poza HTTPS: ' + url)
                data = response.read(512 * 1024 + 1)
            if len(data) > 512 * 1024:
                raise RuntimeError('Za duży plik klucza: ' + url)
            key = directory / ('key-' + str(index))
            key.write_bytes(data)
            if key_fingerprint(key, directory) != expected:
                raise RuntimeError('Odcisk klucza się nie zgadza: ' + url)
            run_root(prefix, ['rpm', '--import', str(key)])
    run_root(prefix, ['dnf', 'install', '--setopt=localpkg_gpgcheck=1',
                      'https://dl.fedoraproject.org/pub/epel/epel-release-latest-' + major + '.noarch.rpm',
                      'https://rpms.remirepo.net/enterprise/remi-release-' + major + '.rpm'])


def privilege():
    """sudo on Linux; doas or sudo on BSD; nothing for root."""
    if os.geteuid() == 0:
        return []
    for tool in ('sudo', 'doas') if platform.system() == 'Linux' else ('doas', 'sudo'):
        if shutil.which(tool):
            return [tool]
    raise RuntimeError('Brak sudo/doas. Uruchom jako root: ' + shlex.join(plan()) +
                       ' (FreeBSD: su -m root -c "…", OpenBSD: doas wymaga /etc/doas.conf).')


def unattended(command):
    """Without a terminal the package manager cannot ask: confirm in advance."""
    flags = {('apt-get', 'install'): '-y', ('dnf', 'install'): '-y', ('pkg', 'install'): '-y',
             ('pacman', '-S'): '--noconfirm'}
    if sys.stdin.isatty():
        return command
    if command[0] == 'pkg_add':
        return ['pkg_add', '-I', *command[1:]]
    flag = flags.get(tuple(command[:2]))
    return [*command[:2], flag, *command[2:]] if flag else command


def run_root(prefix, command, check=True):
    return subprocess.run([*prefix, *unattended(command)], check=check)


VIDEO_HINTS = {
    'rhel': 'RHEL 10: H.264, HEVC (filmy z telefonu), WMV3 i AV1 oraz zdjęcia HEIC wymagają RPM Fusion '
            '(https://rpmfusion.org/Configuration), potem: dnf install libavcodec-freeworld libheif-freeworld.',
    'fedora': 'Fedora: H.264, HEVC i HEIC w pełni dopiero z RPM Fusion (https://rpmfusion.org/Configuration).',
}


def report_video(kind, gaps, shown):
    if not gaps:
        print('Podgląd filmów: ffmpeg, ffprobe i GStreamer dostępne.')
        return None
    print('Podgląd filmów (opcjonalny; zdjęcia działają bez niego) — brakuje: ' + ', '.join(gaps))
    command = video_plan(kind, cached=True)
    if command:
        print('Pakiety do filmów: ' + shlex.join([*shown, *command]))
    if kind in VIDEO_HINTS:
        print(VIDEO_HINTS[kind])
    return command


def report_remote(kind, gaps, shown):
    if not gaps:
        print('Zdjęcia z serwerów SSH (SFTP): sshfs i ssh dostępne.')
        return
    print('Zdjęcia z serwerów SSH (SFTP), funkcja opcjonalna — brakuje: ' + ', '.join(gaps))
    command = remote_plan(kind, cached=True)
    print('Pakiety do serwerów SSH: ' + shlex.join([*shown, *command]) if command else
          'Ten system nie oferuje pakietu sshfs; program działa bez tej funkcji.')
    if kind in REMOTE_HINTS:
        print(REMOTE_HINTS[kind])


def refusal_file():
    state = os.environ.get('XDG_STATE_HOME', '')
    return (Path(state) if os.path.isabs(state) else Path.home() / '.local/state') / 'ky-prism/bez-serwerow-ssh'


def offer_remote(kind, shown, no_root=False):
    """The last step of an installation. Whatever happens here, the program is
    installed; without the packages it only hides this one feature."""
    try:
        gaps = remote_missing()
        if not gaps or no_root or not sys.stdin.isatty() or refusal_file().exists():
            report_remote(kind, gaps, shown)
            return
        command = remote_plan(kind)
        if not command:
            report_remote(kind, gaps, shown)
            return
        print('\nOpcjonalnie: ky-prism może pokazywać zdjęcia i filmy z serwera SSH (SFTP).\n'
              'Potrzebuje do tego: ' + shlex.join([*shown, *command]))
        try:
            answer = input('Zainstalować teraz? [T/n] ').strip().lower()
        except EOFError:
            return
        if answer not in ('', 't', 'tak', 'y', 'yes'):
            refusal_file().parent.mkdir(parents=True, exist_ok=True)
            refusal_file().write_text('Pytanie o sshfs przy instalacji: odpowiedź „nie”. '
                                      'Usuń ten plik, aby zapytać ponownie.\n')
            print('Pominięto. Funkcja pojawi się, gdy doinstalujesz pakiety tym poleceniem.')
            return
        prefix = privilege()
        if run_root(prefix, command, check=False).returncode or remote_missing():
            print('Uwaga: pakietów do serwerów SSH nie udało się zainstalować; reszta programu działa bez nich.')
        else:
            print('Zdjęcia z serwerów SSH: gotowe (w programie: Ctrl+Alt+U).')
        if kind in REMOTE_HINTS:
            print(REMOTE_HINTS[kind])
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        print('Uwaga: pominięto pakiety do serwerów SSH: ' + str(error))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('action', choices=['check', 'install', 'plan', 'video', 'remote'], default='check', nargs='?')
    # Never elevate: missing packages are reported with the command for root.
    parser.add_argument('--bez-roota', '--no-root', dest='no_root', action='store_true')
    # Enterprise Linux: explicit consent to enable CRB, EPEL and Remi-safe.
    parser.add_argument('--repozytoria', '--setup-rhel-repos', dest='repos', action='store_true')
    args = parser.parse_args()
    kind = family()
    shown = (['doas'] if kind == 'openbsd' else ['sudo']) if os.geteuid() else []
    if args.action == 'video':
        report_video(kind, video_missing(kind), shown)
        for what, command in extras(kind, cached=True):
            print(what + ' (opcjonalnie): ' + shlex.join([*shown, *command]))
        return
    if args.action == 'remote':
        report_remote(kind, remote_missing(), shown)
        return
    needed = missing(kind)
    if needed and args.no_root and os.geteuid():
        print('Brakuje: ' + ', '.join(needed))
        print('Tryb bez roota: skrypt nie instaluje pakietów systemowych i nie używa sudo/doas.')
        if kind == 'rhel':
            print('Najpierw (CRB, EPEL, Remi-safe z libvips): ' + ' && '.join(rhel_repo_commands(rhel_major())))
        print('Niech root (Ty jako root albo administrator) wykona raz: ' + shlex.join(plan(kind)))
        print('Opcjonalnie, do podglądu filmów: ' + shlex.join(command_for(kind, VIDEO_PACKAGES[kind])))
        print('Opcjonalnie, do zdjęć z serwerów SSH: ' + shlex.join(command_for(kind, REMOTE_PACKAGES[kind])))
        print('Potem ponów: ./run.sh install --bez-roota')
        sys.exit(3)
    if needed:
        print('Brakuje: ' + ', '.join(needed))
        print('Pakiety systemu: ' + shlex.join([*shown, *plan(kind)]))
    else:
        print('Zależności dostępne: GTK >=4.12, Qt >=6.4 (silnik), OpenGL/EGL, libvips, LibRaw, zlib i narzędzia instalacji.')
        if kind not in ('freebsd', 'openbsd'):
            cuda = shutil.which('nvcc') or next((str(p) for p in [Path('/opt/cuda/bin/nvcc'), Path('/usr/local/cuda/bin/nvcc')] if p.is_file()), None)
            print('nvJPEG: SDK CUDA znaleziony: ' + cuda if cuda else 'nvJPEG opcjonalne: wymagany CUDA Toolkit >=12 z nvcc i nvJPEG; CPU działa bez CUDA.')
    repos = rhel_repos_missing() if kind == 'rhel' and needed else []
    if repos:
        print('Enterprise Linux: brak repozytoriów ' + ', '.join(repos) + ' (libvips jest tylko w Remi-safe, '
              'LibRaw w EPEL). Zgoda na ich dodanie: ./run.sh install --repozytoria, albo jako root: '
              + ' && '.join(rhel_repo_commands(rhel_major())))
    gaps = video_missing(kind)
    video = report_video(kind, gaps, shown)
    more = extras(kind, cached=True)
    for what, command in more:
        print(what + ' (opcjonalnie): ' + shlex.join([*shown, *command]))
    if args.action != 'install':
        report_remote(kind, remote_missing(), shown)
    if args.action == 'plan':
        return
    if args.action != 'install':
        if needed:
            sys.exit(2)
        return
    if not needed and not video and not more:
        offer_remote(kind, shown, args.no_root and os.geteuid())
        return
    if args.no_root and os.geteuid():
        print('Tryb bez roota: pakiety do filmów może doinstalować root poleceniem wyżej.')
        offer_remote(kind, shown, no_root=True)
        return
    prefix = privilege()
    if repos:
        if not args.repos:
            raise RuntimeError('Najpierw repozytoria CRB, EPEL i Remi-safe: ./run.sh install --repozytoria')
        setup_rhel(prefix, rhel_major())
    if kind == 'debian':
        subprocess.run([*prefix, 'apt-get', 'update'], check=True)
    # No shell, global GPU configuration or pip/curl installers; repositories
    # only with --repozytoria.
    if needed:
        run_root(prefix, plan(kind))
    for what, command in extras(kind):
        if run_root(prefix, command, check=False).returncode:
            print('Uwaga: nie udało się zainstalować pakietów: ' + what + '. Reszta programu działa bez nich.')
    if gaps:
        # Asked again: the package lists or repositories may have changed.
        video = video_plan(kind)
        if video and run_root(prefix, video, check=False).returncode:
            print('Uwaga: pakietów do filmów nie udało się zainstalować; zdjęcia działają bez nich.')
    remaining = missing(kind)
    if remaining:
        raise RuntimeError('Po instalacji nadal brakuje: ' + ', '.join(remaining))
    left = video_missing(kind) if gaps else []
    if left:
        print('Podgląd filmów nadal niepełny (' + ', '.join(left) + '); zdjęcia działają. '
              + VIDEO_HINTS.get(kind, ''))
    offer_remote(kind, shown)


if __name__ == '__main__':
    try:
        main()
    except (OSError, RuntimeError, subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
        sys.exit(str(exc))
