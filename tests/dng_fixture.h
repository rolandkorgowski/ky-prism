#pragma once
#include <QByteArray>
#include <QtEndian>
// A camera RAW photo made at run time: an uncompressed 16-bit DNG with a Bayer
// pattern (RGGB) and EXIF orientation 6. Brighter to the right and downwards,
// before it is turned upright. No production parser involved.
inline QByteArray smallDng(int width, int height) {
  auto n = [](quint32 value, int bytes) {
    char data[4];
    qToLittleEndian<quint32>(value, data);
    return QByteArray(data, bytes);
  };
  QByteArray rest, table;
  for (int y = 0; y < height; ++y)
    for (int x = 0; x < width; ++x)
      rest += n(quint32(2000 + 28000 * x / width + 12000 * y / height +
                        (x % 2 == y % 2 ? 4000 : 0)),
                2);
  const quint32 pixels = quint32(rest.size());
  int fields = 0;
  auto field = [&](int tag, int type, quint32 count, const QByteArray &value) {
    table += n(quint32(tag), 2) + n(quint32(type), 2) + n(count, 4);
    if (value.size() <= 4)
      table += value + QByteArray(4 - value.size(), 0);
    else {
      table += n(8 + quint32(rest.size()), 4);
      rest += value + QByteArray(value.size() % 2, 0);
    }
    ++fields;
  };
  auto shortField = [&](int tag, quint32 v) { field(tag, 3, 1, n(v, 2)); };
  auto longField = [&](int tag, quint32 v) { field(tag, 4, 1, n(v, 4)); };
  QByteArray matrix; // of the camera's colours: 3×3 fractions, the identity
  for (int i = 0; i < 9; ++i)
    matrix += n(i % 4 ? 0 : 10000, 4) + n(10000, 4);
  longField(254, 0);
  longField(256, quint32(width));
  longField(257, quint32(height));
  shortField(258, 16);
  shortField(259, 1);
  shortField(262, 32803);
  field(271, 2, 6, QByteArray("Prism\0", 6));
  field(272, 2, 5, QByteArray("Test\0", 5));
  longField(273, 8);
  shortField(274, 6);
  shortField(277, 1);
  longField(278, quint32(height));
  longField(279, pixels);
  field(33421, 3, 2, n(2, 2) + n(2, 2));
  field(33422, 1, 4, QByteArray("\0\1\1\2", 4));
  field(50706, 1, 4, QByteArray("\1\4\0\0", 4));
  field(50708, 2, 11, QByteArray("Prism Test\0", 11));
  shortField(50714, 0);
  longField(50717, 65535);
  field(50721, 10, 9, matrix);
  shortField(50778, 21);
  return QByteArray("II*\0", 4) + n(8 + quint32(rest.size()), 4) + rest +
         n(quint32(fields), 2) + table + n(0, 4);
}
