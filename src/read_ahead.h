#pragma once
#include <QtGlobal>
#include <algorithm>
#include <fcntl.h>
#ifdef __linux__
#include <sys/vfs.h>
#endif
// Asks for the next 2 MiB of a file on a network folder while the ones before
// are being decoded. There the system itself asks for 128 KiB and waits for
// the answer, which over the internet took three times as long. Local disks
// need none of it. Starts only after 256 KiB in a row: a look at the header
// must not fetch megabytes.
class ReadAhead {
  int fd = -1; // -1: a local disk
  qint64 size = 0, next = 0, row = 0, asked = 0;

public:
  void open(int file, qint64 bytes) {
#if defined(__linux__) && defined(POSIX_FADV_WILLNEED)
    struct statfs fs{};
    if (fstatfs(file, &fs))
      return;
    const auto type = quint32(fs.f_type);
    // FUSE (sshfs and others), NFS, SMB
    if (type == 0x65735546u || type == 0x6969u || type == 0xfe534d42u ||
        type == 0xff534d42u) {
      fd = file;
      size = bytes;
    }
#else
    (void)file;
    (void)bytes;
#endif
  }
  // The file is about to be read from `from` on, in a row.
  void soon(qint64 from) {
#if defined(__linux__) && defined(POSIX_FADV_WILLNEED)
    if (fd < 0)
      return;
    const qint64 step = 128 * 1024, until = std::min(size, from + 2048 * 1024);
    for (asked = std::max(asked, from); asked < until; asked += step)
      posix_fadvise(fd, off_t(asked), off_t(step), POSIX_FADV_WILLNEED);
#else
    (void)from;
#endif
  }
  // Called after each read of `count` bytes at `offset`, in any order.
  void done(qint64 offset, qint64 count) {
    if (fd < 0)
      return;
    if (offset != next) {
      row = 0;
      asked = 0;
    }
    next = offset + count;
    row += count;
    if (row >= 256 * 1024)
      soon(next);
  }
};
