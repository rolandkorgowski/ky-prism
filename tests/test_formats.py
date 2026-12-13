"""The photo and video formats are listed in several places; they must agree.

One header (src/media_types.h) names photos and videos for the library pane
and the folder scan used for ← / →; the legacy Qt window keeps its own photo
list; the desktop file offers photos only (ky-prism never becomes the system
video player); the dependency lists bring the decoders.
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


VIDEOS = {'mp4', 'm4v', 'mov', 'mpeg', 'mpg', 'mkv', 'webm', 'avi', 'wmv', '3gp'}


def media_list(function):
    block = re.search(function + r'\(\) \{\s*static const QSet<QString> types\{([^}]*)\}',
                      read('src/media_types.h')).group(1)
    return set(re.findall(r'"([a-z0-9]+)"', block))


def media_pattern(name='all'):
    match = re.search(r'static const QRegularExpression ' + name + r'\(\s*((?:"[^"]*"\s*)+),',
                      read('src/media_types.h'))
    text = ''.join(re.findall(r'"([^"]*)"', match.group(1))).replace('\\\\', '\\')
    return re.compile(text, re.IGNORECASE)


def scan_pattern(name):
    # The C++ literal "\\.(jpe?g|…)$" split over adjacent string literals.
    match = re.search(r'QRegularExpression supported\(\s*((?:"[^"]*"\s*)+),', read(name))
    text = ''.join(re.findall(r'"([^"]*)"', match.group(1))).replace('\\\\', '\\')
    return re.compile(text, re.IGNORECASE)


class FormatLists(unittest.TestCase):
    def test_shared_lists_name_photos_raw_and_videos(self):
        photos = media_list('photos')
        self.assertLessEqual(NEW | {'jpg', 'jpeg', 'tif', 'tiff', 'png'}, photos)
        self.assertLessEqual(raw_types(), photos)
        self.assertEqual(VIDEOS, media_list('videos'))
        self.assertFalse(photos & VIDEOS)
        # The library and the folder scan use the shared lists.
        self.assertIn('MediaTypes::isMedia(', read('src/gtk/library_pane.cpp'))
        self.assertNotIn('photoTypes', read('src/gtk/library_pane.cpp'))
        self.assertIn('MediaTypes::mediaPattern()', read('src/gtk/window.cpp'))

    def test_folder_scan_matches_photos_and_videos(self):
        pattern = media_pattern()
        for file in ('IMG_0001.HEIC', 'a.heif', 'b.hif', 'c.avif', 'd.WebP', 'e.jpg', 'f.CR3',
                     *('clip.' + ext.upper() for ext in VIDEOS), *('clip.' + ext for ext in VIDEOS)):
            self.assertTrue(pattern.search(file), file)
        for file in ('notes.txt', 'a.heic.txt', 'clip.mp4.part', 'x.m3u8', 'y.ts'):
            self.assertFalse(pattern.search(file), file)
        # With the video preview off the scan lists photos only.
        photos = media_pattern('photosOnly')
        for file in ('IMG_0001.HEIC', 'e.jpg', 'f.CR3'):
            self.assertTrue(photos.search(file), file)
        for ext in VIDEOS:
            self.assertFalse(photos.search('clip.' + ext), ext)

    def test_legacy_window_stays_photo_only(self):
        pattern = scan_pattern('src/main.cpp')
        for file in ('IMG_0001.HEIC', 'c.avif', 'e.jpg', 'f.CR3'):
            self.assertTrue(pattern.search(file), file)
        for file in ('notes.txt', 'clip.webm', 'clip.mp4', 'a.heic.txt'):
            self.assertFalse(pattern.search(file), file)

    def test_desktop_file_offers_new_types(self):
        line = next(l for l in read('ky-prism.desktop').splitlines() if l.startswith('MimeType='))
        types = set(line.split('=', 1)[1].strip(';').split(';'))
        self.assertLessEqual({'image/webp', 'image/heic', 'image/heif', 'image/avif'}, types)
        self.assertIn('image/jpeg', types)
        # The installer sets ky-prism as the default for these types.
        self.assertFalse([t for t in types if t.startswith('video/')])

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
