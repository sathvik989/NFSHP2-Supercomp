/* The console heap's allocator (dlmalloc, the platform layer's src/dlmalloc/malloc.c) with SPIN locks in place of the
 * platform's pthread mutexes (H145, boot 6, 2026-12-15). The flight recorder's race captures: the game thread up to
 * 150 ms of a frame asleep in pthread_mutex_lock under mspace_malloc / mspace_free (queue_model, the sound's requests),
 * three or four other threads asleep in the same place, and nobody caught holding the lock for long - a queue of
 * sleepers on an arena's lock (8 arenas for 38 threads; a block is freed into its own arena by whichever thread),
 * every hand-over a sleep and a wake-up. The lock is held for a few hundred instructions: spinning costs less than one
 * sleep. The settings are the platform's own (its mspace.c); link.sh puts this object in place of the platform's
 * mspace.o in its copy of libps5platform.a. */
#include <errno.h>
#include <stddef.h>

void *ps5p_heap_map(size_t bytes);
int ps5p_heap_unmap(void *address, size_t bytes);

#define ONLY_MSPACES 1
#define USE_LOCKS 1
#define USE_SPIN_LOCKS 1
#define FOOTERS 1
#define HAVE_MORECORE 0
#define HAVE_MMAP 1
#define HAVE_MREMAP 0
#define MMAP(s) ps5p_heap_map(s)
#define DIRECT_MMAP(s) ps5p_heap_map(s)
#define MUNMAP(a, s) ps5p_heap_unmap((a), (s))
#define MMAP_CLEARS 0
#define MALLOC_ALIGNMENT ((size_t)32)
#define DEFAULT_GRANULARITY ((size_t)2 << 20)
#define DEFAULT_MMAP_THRESHOLD ((size_t)32 << 20)
#define DEFAULT_TRIM_THRESHOLD ((size_t)32 << 20)
#define MALLOC_FAILURE_ACTION errno = ENOMEM
#define NO_MALLINFO 0
#define NO_MALLOC_STATS 1
#define malloc_getpagesize ((size_t)0x10000)
#include "malloc.c"
