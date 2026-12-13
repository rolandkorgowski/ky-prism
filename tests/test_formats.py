"""The photo formats are listed in several places; they must agree.

The library pane, the folder scan used for ← / →, the legacy Qt window, the
desktop file and the dependency lists all name WebP, HEIC/HEIF and AVIF.
"""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NEW = {'webp', 'heic', 'heif', 'hif', 'avif'}


def read(name):
    return (ROOT / name).read_text(encoding='utf-8')


def raw_types():
    block = re.search(r'rawExt = \{([^}]*)\}', read('src/document.cpp')).group(1)
    return set(re.findall(r'"([a-z0-9]+)"', block))


def scan_pattern(name):
    # The C++ literal "\\.(jpe?g|…)$" split over adjacent string literals.
    match = re.search(r'QRegularExpression supported\(\s*((?:"[^"]*"\s*)+),', read(name))
    text = ''.join(re.findall(r'"([^"]*)"', match.group(1))).replace('\\\\', '\\')
    return re.compile(text, re.IGNORECASE)


class FormatLists(unittest.TestCase):
    def test_library_pane_lists_new_formats_and_raw(self):
        block = re.search(r'photoTypes\(\) \{\s*static const QSet<QString> types\{([^}]*)\}',
                          read('src/gtk/library_pane.cpp')).group(1)
        types = set(re.findall(r'"([a-z0-9]+)"', block))
        self.assertLessEqual(NEW | {'jpg', 'jpeg', 'tif', 'tiff', 'png'}, types)
        self.assertLessEqual(raw_types(), types)

    def test_folder_scan_matches_new_formats(self):
        for name in ('src/gtk/window.cpp', 'src/main.cpp'):
            pattern = scan_pattern(name)
            for file in ('IMG_0001.HEIC', 'a.heif', 'b.hif', 'c.avif', 'd.WebP', 'e.jpg', 'f.CR3'):
                self.assertTrue(pattern.search(file), (name, file))
            for file in ('notes.txt', 'clip.webm', 'a.heic.txt'):
                self.assertFalse(pattern.search(file), (name, file))

    def test_desktop_file_offers_new_types(self):
        line = next(l for l in read('ky-prism.desktop').splitlines() if l.startswith('MimeType='))
        types = set(line.split('=', 1)[1].strip(';').split(';'))
        self.assertLessEqual({'image/webp', 'image/heic', 'image/heif', 'image/avif'}, types)
        self.assertIn('image/jpeg', types)

    def test_dependencies_bring_heif_decoders(self):
        text = read('dependencies.py')
        packages = {}
        for family in ('arch', 'debian'):
            block = re.search(r"'%s': \[([^\]]*)\]" % family, text).group(1)
            packages[family] = set(re.findall(r"'([^']+)'", block))
        # Ubuntu installs without recommends; HEVC is only suggested there.
        self.assertIn('libheif-plugin-libde265', packages['debian'])
        # Arch: libheif is optional for libvips.
        self.assertIn('libheif', packages['arch'])


if __name__ == '__main__':
    unittest.main()
