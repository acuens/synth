/*
 * as_os.c - see as_os.h.
 *
 * MIT License. See LICENSE.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include "as_os.h"

#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#include <windows.h>
#else
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ clock and processors */

#if defined(_WIN32)
AS_COLD double as_os_time(void) {
    static LARGE_INTEGER f;
    LARGE_INTEGER c;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (double)c.QuadPart / (double)f.QuadPart;
}
AS_COLD int as_os_cpus(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
}
AS_COLD void as_os_sleep_ms(int ms) { Sleep((DWORD)(ms > 0 ? ms : 0)); }
#else
AS_COLD double as_os_time(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}
AS_COLD int as_os_cpus(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}
AS_COLD void as_os_sleep_ms(int ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) && errno == EINTR) {
    }
}
#endif

/* ------------------------------------------------------------------ mutex and threads */

#if defined(_WIN32)
struct as_os_mutex { CRITICAL_SECTION cs; };
AS_COLD as_os_mutex *as_os_mutex_new(void) {
    as_os_mutex *m = (as_os_mutex *)malloc(sizeof *m);
    if (m) InitializeCriticalSection(&m->cs);
    return m;
}
AS_COLD void as_os_mutex_free(as_os_mutex *m) {
    if (!m) return;
    DeleteCriticalSection(&m->cs);
    free(m);
}
AS_COLD void as_os_lock(as_os_mutex *m) { EnterCriticalSection(&m->cs); }
AS_COLD void as_os_unlock(as_os_mutex *m) { LeaveCriticalSection(&m->cs); }

struct as_os_thread { HANDLE h; void (*fn)(void *); void *arg; };
AS_COLD static DWORD WINAPI thread_main(LPVOID p) {
    as_os_thread *t = (as_os_thread *)p;
    t->fn(t->arg);
    return 0;
}
AS_COLD as_os_thread *as_os_thread_start(void (*fn)(void *), void *arg) {
    as_os_thread *t = (as_os_thread *)malloc(sizeof *t);
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    t->h = CreateThread(NULL, 0, thread_main, t, 0, NULL);
    if (!t->h) {
        free(t);
        return NULL;
    }
    return t;
}
AS_COLD void as_os_thread_join(as_os_thread *t) {
    if (!t) return;
    WaitForSingleObject(t->h, INFINITE);
    CloseHandle(t->h);
    free(t);
}
#else
struct as_os_mutex { pthread_mutex_t m; };
AS_COLD as_os_mutex *as_os_mutex_new(void) {
    as_os_mutex *m = (as_os_mutex *)malloc(sizeof *m);
    if (m && pthread_mutex_init(&m->m, NULL)) {
        free(m);
        return NULL;
    }
    return m;
}
AS_COLD void as_os_mutex_free(as_os_mutex *m) {
    if (!m) return;
    pthread_mutex_destroy(&m->m);
    free(m);
}
AS_COLD void as_os_lock(as_os_mutex *m) { pthread_mutex_lock(&m->m); }
AS_COLD void as_os_unlock(as_os_mutex *m) { pthread_mutex_unlock(&m->m); }

struct as_os_thread { pthread_t th; void (*fn)(void *); void *arg; };
AS_COLD static void *thread_main(void *p) {
    as_os_thread *t = (as_os_thread *)p;
    t->fn(t->arg);
    return NULL;
}
AS_COLD as_os_thread *as_os_thread_start(void (*fn)(void *), void *arg) {
    as_os_thread *t = (as_os_thread *)malloc(sizeof *t);
    pthread_attr_t at;
    int ok;
    if (!t) return NULL;
    t->fn = fn;
    t->arg = arg;
    /* 2 MiB stacks: macOS gives secondary threads only 512 KiB */
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 2u << 20);
    ok = pthread_create(&t->th, &at, thread_main, t) == 0;
    pthread_attr_destroy(&at);
    if (!ok) {
        free(t);
        return NULL;
    }
    return t;
}
AS_COLD void as_os_thread_join(as_os_thread *t) {
    if (!t) return;
    pthread_join(t->th, NULL);
    free(t);
}
#endif

/* ------------------------------------------------------------------ the executor */

typedef struct batch { as_task_fn fn; void **args; int n, next; as_os_mutex *m; } batch;

AS_COLD static void worker(void *p) {
    batch *b = (batch *)p;
    for (;;) {
        int i;
        as_os_lock(b->m);
        i = b->next < b->n ? b->next++ : -1;
        as_os_unlock(b->m);
        if (i < 0) return;
        b->fn(b->args[i]);
    }
}

AS_COLD static void pool_run(void *user, as_task_fn fn, void **args, int n) {
    as_os_pool *pool = (as_os_pool *)user;
    as_os_thread *th[64];
    batch b;
    int k, nt = pool->threads > 0 ? pool->threads : as_os_cpus(), started = 0;
    if (nt > n) nt = n;
    if (nt > 64) nt = 64;
    b.fn = fn;
    b.args = args;
    b.n = n;
    b.next = 0;
    b.m = as_os_mutex_new();
    if (!b.m || nt <= 1) {
        for (k = 0; k < n; k++) fn(args[k]);
        as_os_mutex_free(b.m);
        return;
    }
    for (k = 0; k < nt - 1; k++) {
        th[k] = as_os_thread_start(worker, &b);
        if (th[k]) started++;
        else break;
    }
    worker(&b); /* this thread works too */
    for (k = 0; k < started; k++) as_os_thread_join(th[k]);
    as_os_mutex_free(b.m);
}

AS_COLD void as_os_heap(int batch) {
#if defined(__GLIBC__)
    /* a render allocates and frees buffers of megabytes on several threads: glibc would map
     * and unmap each one, and the page faults and TLB shootdowns that follow cost more than
     * the synthesis (three times the render's time in a virtual machine). A batch program
     * (the CLI, which exits when done) keeps them in the heap, up to 1 GiB, growing it
     * 256 MiB at a time; the resident desk keeps buffers up to 16 MiB in the heap and gives
     * back what lies free beyond 64 MiB. */
    if (batch) {
        mallopt(M_MMAP_THRESHOLD, 32 << 20);
        mallopt(M_TRIM_THRESHOLD, 1 << 30);
        mallopt(M_TOP_PAD, 256 << 20);
    } else {
        mallopt(M_MMAP_THRESHOLD, 16 << 20);
        mallopt(M_TRIM_THRESHOLD, 64 << 20);
        mallopt(M_TOP_PAD, 16 << 20);
    }
#else
    (void)batch;
#endif
}

AS_COLD void as_os_executor(as_executor *ex, as_os_pool *pool, int threads) {
    pool->threads = threads;
    ex->user = pool;
    ex->run = pool_run;
}

/* ------------------------------------------------------------------ files */

#if defined(_WIN32)
AS_COLD static wchar_t *wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w;
    if (n <= 0) return NULL;
    w = (wchar_t *)malloc(sizeof(wchar_t) * (size_t)n);
    if (w && !MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n)) {
        free(w);
        return NULL;
    }
    return w;
}
AS_COLD static char *narrow(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s;
    if (n <= 0) return NULL;
    s = (char *)malloc((size_t)n);
    if (s && !WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL)) {
        free(s);
        return NULL;
    }
    return s;
}
AS_COLD FILE *as_os_fopen(const char *path, const char *mode) {
    wchar_t *wp = wide(path), *wm = wide(mode);
    FILE *f = (wp && wm) ? _wfopen(wp, wm) : NULL;
    free(wp);
    free(wm);
    return f;
}
AS_COLD int as_os_mkdir(const char *path) {
    wchar_t *w = wide(path);
    DWORD a;
    if (!w) return -1;
    CreateDirectoryW(w, NULL);
    a = GetFileAttributesW(w);
    free(w);
    return (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) ? 0 : -1;
}
AS_COLD int as_os_is_dir(const char *path) {
    wchar_t *w = wide(path);
    DWORD a;
    if (!w) return 0;
    a = GetFileAttributesW(w);
    free(w);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}
AS_COLD FILE *as_os_stdout_binary(void) {
    _setmode(_fileno(stdout), _O_BINARY);
    return stdout;
}
AS_COLD static FILE *stdin_binary(void) {
    _setmode(_fileno(stdin), _O_BINARY);
    return stdin;
}
/* the size of a regular file, -1 for anything else (a pipe, a console) */
AS_COLD static long long regular_size(FILE *f) {
    struct _stati64 st;
    if (_fstati64(_fileno(f), &st) || (st.st_mode & _S_IFMT) != _S_IFREG) return -1;
    return (long long)st.st_size;
}
#else
AS_COLD FILE *as_os_fopen(const char *path, const char *mode) { return fopen(path, mode); }
AS_COLD FILE *as_os_stdout_binary(void) { return stdout; }
AS_COLD static FILE *stdin_binary(void) { return stdin; }
AS_COLD static long long regular_size(FILE *f) {
    struct stat st;
    if (fstat(fileno(f), &st) || !S_ISREG(st.st_mode)) return -1;
    return (long long)st.st_size;
}
AS_COLD int as_os_mkdir(const char *path) {
    struct stat st;
    mkdir(path, 0755);
    return (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) ? 0 : -1;
}
AS_COLD int as_os_is_dir(const char *path) {
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}
#endif

AS_COLD static int ends_with_ci(const char *s, const char *ext) {
    size_t a = strlen(s), b = strlen(ext), i;
    if (b > a) return 0;
    for (i = 0; i < b; i++) {
        int x = s[a - b + i], y = ext[i];
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return 0;
    }
    return 1;
}

AS_COLD static int cmp_str(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

AS_COLD int as_os_list(const char *dir, const char *ext, char ***names, int *count) {
    char **v = NULL;
    int n = 0, cap = 0;
#if defined(_WIN32)
    WIN32_FIND_DATAW fd;
    HANDLE h;
    char *pat = (char *)malloc(strlen(dir) + 4);
    wchar_t *wp;
    if (!pat) return -1;
    sprintf(pat, "%s\\*", dir);
    wp = wide(pat);
    free(pat);
    if (!wp) return -1;
    h = FindFirstFileW(wp, &fd);
    free(wp);
    if (h == INVALID_HANDLE_VALUE) {
        *names = NULL;
        *count = 0;
        return 0;
    }
    do {
        char *s;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        s = narrow(fd.cFileName);
        if (!s) continue;
        if (!ends_with_ci(s, ext) || n >= 4096) {
            free(s);
            continue;
        }
        if (n == cap) {
            char **nv = (char **)realloc(v, sizeof(char *) * (size_t)(cap = cap ? cap * 2 : 16));
            if (!nv) {
                free(s);
                break;
            }
            v = nv;
        }
        v[n++] = s;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    struct dirent *e;
    if (!d) {
        *names = NULL;
        *count = 0;
        return 0;
    }
    while ((e = readdir(d)) != NULL) {
        char *s;
        if (e->d_name[0] == '.' || !ends_with_ci(e->d_name, ext) || n >= 4096) continue;
        s = (char *)malloc(strlen(e->d_name) + 1);
        if (!s) break;
        strcpy(s, e->d_name);
        if (n == cap) {
            char **nv = (char **)realloc(v, sizeof(char *) * (size_t)(cap = cap ? cap * 2 : 16));
            if (!nv) {
                free(s);
                break;
            }
            v = nv;
        }
        v[n++] = s;
    }
    closedir(d);
#endif
    if (n > 1) qsort(v, (size_t)n, sizeof(char *), cmp_str);
    *names = v;
    *count = n;
    return 0;
}

AS_COLD void as_os_free_list(char **names, int count) {
    int i;
    for (i = 0; i < count; i++) free(names[i]);
    free(names);
}

/* A regular file is read into a buffer of its own size (asked first: a file larger than max is
 * refused before anything is allocated); a pipe (path "-": standard input), or a file that grows
 * while it is read, into a buffer that starts at 64 KiB and doubles, never past max. Never max
 * bytes up front. */
AS_COLD int as_os_read_file(const char *path, size_t max, char **data, size_t *len) {
    FILE *f;
    char *buf;
    size_t n = 0, cap;
    long long size;
    *data = NULL;
    *len = 0;
    if (!strcmp(path, "-")) f = stdin_binary();
    else if (!(f = as_os_fopen(path, "rb"))) return AS_ERR_IO;
    size = regular_size(f);
    if (size >= 0 && (unsigned long long)size > (unsigned long long)max) {
        if (f != stdin) fclose(f);
        return AS_ERR_ARG;
    }
    cap = (size >= 0 ? (size_t)size : (size_t)64 << 10) + 1; /* the contents and a NUL */
    if (cap > max + 1) cap = max + 1;
    if (!(buf = (char *)malloc(cap))) {
        if (f != stdin) fclose(f);
        return AS_ERR_NOMEM;
    }
    for (;;) {
        int c;
        if (n + 1 < cap) {
            size_t got = fread(buf + n, 1, cap - 1 - n, f);
            n += got;
            if (got) continue;
            break; /* the end, or an error */
        }
        /* full: is there more? */
        if ((c = fgetc(f)) == EOF) break;
        if (n >= max) {
            free(buf);
            if (f != stdin) fclose(f);
            return AS_ERR_ARG;
        }
        {
            size_t ncap = cap <= (max + 1) / 2 ? 2 * cap : max + 1;
            char *nb = (char *)realloc(buf, ncap);
            if (!nb) {
                free(buf);
                if (f != stdin) fclose(f);
                return AS_ERR_NOMEM;
            }
            buf = nb;
            cap = ncap;
        }
        buf[n++] = (char)c;
    }
    if (ferror(f)) {
        free(buf);
        if (f != stdin) fclose(f);
        return AS_ERR_IO;
    }
    if (f != stdin) fclose(f);
    buf[n] = 0;
    *data = buf;
    *len = n;
    return AS_OK;
}

AS_COLD int as_os_write_file(const char *path, const void *data, size_t len) {
    FILE *f = as_os_fopen(path, "wb");
    size_t w;
    if (!f) return AS_ERR_IO;
    w = fwrite(data, 1, len, f);
    if (fclose(f) || w != len) return AS_ERR_IO;
    return AS_OK;
}
