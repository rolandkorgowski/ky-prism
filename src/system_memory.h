#pragma once
#include <QByteArray>
#include <QtGlobal>
// How much memory the whole computer has left, whoever uses it. Known on
// Linux (/proc/meminfo; PRISM_MEMINFO names another file, for tests); on
// other systems the program keeps to its own fixed limits.
struct SystemMemory {
  qint64 totalKiB = 0, availableKiB = -1; // -1: unknown
  static SystemMemory now();
  static SystemMemory parse(const QByteArray &meminfo);
  // Less than a tenth of the RAM is left (512 MiB at least, 2 GiB at most).
  bool low() const;
  // Clearly above that again, so the program does not flip to and fro.
  bool recovered() const;
  // How much a cache that holds `held` now may hold: `usual`, and on a
  // computer with more than 16 GB of RAM also whatever is free above a fifth
  // of the RAM, up to a quarter of the RAM and 16 GiB. Below that fifth the
  // answer is less than `held`, by what is missing, but never below `usual`.
  qint64 cacheKiB(qint64 held, qint64 usual) const;
  // Returns memory the program has freed to the system (glibc keeps it). May
  // take a while: not on the interface thread.
  static void giveBack();
};
