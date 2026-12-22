#pragma once
#include <cstdlib>
#ifdef __GLIBC__
#include <malloc.h>
#endif
// Call first in main(), before any thread starts. Decoders allocate and free
// pixel buffers of several MiB from about 30 threads. By default glibc keeps
// what they free in up to 8 arenas per core, where it stays in the process:
// in a headless soak (12 and 48 Mpx photos, fast scrolling) 1.7 GiB of freed
// memory was held. Four arenas, and buffers from 1 MiB mapped separately and
// returned at once, held 0.1 GiB at the same speed. The BSDs need nothing.
inline void tuneAllocator() {
#ifdef __GLIBC__
  mallopt(M_ARENA_MAX, 4);
  mallopt(M_MMAP_THRESHOLD, 1024 * 1024);
#endif
}
