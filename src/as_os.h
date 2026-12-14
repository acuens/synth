/*
 * as_os.h - the thin operating-system layer: a monotonic clock, threads and a parallel
 * executor, a mutex, UTF-8 paths, directories, whole files. The engine uses its file functions
 * only (as_internal.h); this is the one source that includes a platform header.
 * Windows: kernel32 only. Linux and macOS: POSIX (pthread, clock_gettime, dirent).
 *
 * MIT License. See LICENSE.
 */
#ifndef AS_OS_H
#define AS_OS_H

#include <stdio.h>

#include "acuens_synth.h"

/* run-once code (commands, printing, threads, files): compiled for size */
#ifndef AS_COLD
#if defined(__clang__)
#define AS_COLD __attribute__((cold, minsize))
#elif defined(__GNUC__)
#define AS_COLD __attribute__((cold))
#else
#define AS_COLD
#endif
#endif

double as_os_time(void);    /* monotonic seconds */
int as_os_cpus(void);       /* logical processors, at least 1 */
void as_os_sleep_ms(int ms);

typedef struct as_os_mutex as_os_mutex;
as_os_mutex *as_os_mutex_new(void);
void as_os_mutex_free(as_os_mutex *m);
void as_os_lock(as_os_mutex *m);
void as_os_unlock(as_os_mutex *m);

typedef struct as_os_thread as_os_thread;
as_os_thread *as_os_thread_start(void (*fn)(void *), void *arg);
void as_os_thread_join(as_os_thread *t);

/* the heap policy of the program (glibc): batch 1 for a program that renders and exits, 0 for
 * the resident desk */
void as_os_heap(int batch);
/* an executor running the tasks of a batch on up to `threads` threads (0: one per processor) */
typedef struct as_os_pool { int threads; } as_os_pool;
void as_os_executor(as_executor *ex, as_os_pool *pool, int threads);

/* UTF-8 paths everywhere (also declared for the engine in as_internal.h) */
FILE *as_os_fopen(const char *path, const char *mode);
FILE *as_os_stdout_binary(void);
int as_os_mkdir(const char *path);                  /* 0 if the directory exists afterwards */
int as_os_is_dir(const char *path);
/* the names (not paths) of the files in dir ending in ext (case-insensitive), sorted; free
 * with as_os_free_list */
int as_os_list(const char *dir, const char *ext, char ***names, int *count);
void as_os_free_list(char **names, int count);
/* reads a whole file (at most max bytes, AS_ERR_ARG beyond) into a buffer of its size plus a
 * NUL; the caller frees *data */
int as_os_read_file(const char *path, size_t max, char **data, size_t *len);
int as_os_write_file(const char *path, const void *data, size_t len);

#endif /* AS_OS_H */
