/* Platform layer: POSIX (pthreads, dirent) and Windows (Win32 API). */
#if !defined(_WIN32)
#define _DEFAULT_SOURCE
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "platform.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int name_cmp(const void *a, const void *b) {
    return strcmp(((const plat_dirent *)a)->name, ((const plat_dirent *)b)->name);
}

void plat_free_list(plat_dirent *list, size_t n) {
    size_t i;
    for (i = 0; i < n; i++)
        free(list[i].name);
    free(list);
}

static int push_entry(plat_dirent **list, size_t *n, size_t *cap, const char *name, int type) {
    size_t len = strlen(name);
    if (*n == *cap) {
        size_t nc = *cap ? *cap * 2 : 32;
        plat_dirent *nl = (plat_dirent *)realloc(*list, nc * sizeof *nl);
        if (!nl)
            return -1;
        *list = nl;
        *cap = nc;
    }
    (*list)[*n].name = (char *)malloc(len + 1);
    if (!(*list)[*n].name)
        return -1;
    memcpy((*list)[*n].name, name, len + 1);
    (*list)[*n].type = type;
    (*n)++;
    return 0;
}

static int read_stream(FILE *f, char **buf, size_t *len) {
    size_t cap = 1 << 16, n = 0;
    char *b = (char *)malloc(cap + 1);
    if (!b)
        return -1;
    for (;;) {
        size_t r;
        if (n == cap) {
            char *nb;
            cap *= 2;
            nb = (char *)realloc(b, cap + 1);
            if (!nb) {
                free(b);
                return -1;
            }
            b = nb;
        }
        r = fread(b + n, 1, cap - n, f);
        n += r;
        if (r == 0)
            break;
    }
    if (ferror(f)) {
        free(b);
        return -1;
    }
    b[n] = '\0';
    *buf = b;
    *len = n;
    return 0;
}

#if defined(_WIN32)

#include <io.h>
#include <process.h>
#include <windows.h>

static wchar_t *to_wide(const char *s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
    wchar_t *w;
    if (n <= 0)
        return NULL;
    w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
    if (w)
        MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n);
    return w;
}

static char *from_wide(const wchar_t *w) {
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
    char *s;
    if (n <= 0)
        return NULL;
    s = (char *)malloc((size_t)n);
    if (s)
        WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
    return s;
}

int plat_list_dir(const char *path, plat_dirent **out, size_t *n, char *err, size_t errcap) {
    size_t plen = strlen(path), cap = 0;
    char *pat = (char *)malloc(plen + 3);
    wchar_t *wpat;
    WIN32_FIND_DATAW fd;
    HANDLE h;
    *out = NULL;
    *n = 0;
    if (!pat)
        return -1;
    memcpy(pat, path, plen);
    memcpy(pat + plen, "\\*", 3);
    wpat = to_wide(pat);
    free(pat);
    if (!wpat)
        return -1;
    h = FindFirstFileW(wpat, &fd);
    free(wpat);
    if (h == INVALID_HANDLE_VALUE) {
        snprintf(err, errcap, "cannot read directory");
        return -1;
    }
    do {
        char *name;
        int type;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
            continue;
        name = from_wide(fd.cFileName);
        if (!name)
            continue;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
            type = PLAT_SYMLINK;
        else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            type = PLAT_DIR;
        else
            type = PLAT_FILE;
        if (push_entry(out, n, &cap, name, type)) {
            free(name);
            FindClose(h);
            return -1;
        }
        free(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    qsort(*out, *n, sizeof **out, name_cmp);
    return 0;
}

int plat_path_type(const char *path) {
    wchar_t *w = to_wide(path);
    DWORD a;
    if (!w)
        return -1;
    a = GetFileAttributesW(w);
    free(w);
    if (a == INVALID_FILE_ATTRIBUTES)
        return -1;
    return (a & FILE_ATTRIBUTE_DIRECTORY) ? PLAT_DIR : PLAT_FILE;
}

int plat_read_file(const char *path, char **buf, size_t *len, char *err, size_t errcap) {
    wchar_t *w = to_wide(path);
    FILE *f;
    int r;
    if (!w) {
        snprintf(err, errcap, "invalid path");
        return -1;
    }
    f = _wfopen(w, L"rb");
    free(w);
    if (!f) {
        snprintf(err, errcap, "%s", strerror(errno));
        return -1;
    }
    r = read_stream(f, buf, len);
    if (r)
        snprintf(err, errcap, "read error");
    fclose(f);
    return r;
}

int plat_read_stdin(char **buf, size_t *len) {
    _setmode(_fileno(stdin), 0x8000 /* _O_BINARY */);
    return read_stream(stdin, buf, len);
}

int plat_stdout_is_tty(void) {
    return _isatty(_fileno(stdout));
}
int plat_stdin_is_tty(void) {
    return _isatty(_fileno(stdin));
}
void plat_stdout_binary(void) {
    _setmode(_fileno(stdout), 0x8000 /* _O_BINARY */);
}

int plat_cpu_count(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (int)si.dwNumberOfProcessors;
}

/* The argv the C runtime builds is in the ANSI code page, which loses
 * characters outside it. Rebuild it from the wide command line instead. */
char **plat_utf8_argv(int argc, char **argv) {
    int n, i;
    LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &n);
    char **out;
    if (!wargv)
        return argv;
    if (n != argc) {
        LocalFree(wargv);
        return argv;
    }
    out = (char **)calloc((size_t)n + 1, sizeof(char *));
    if (!out) {
        LocalFree(wargv);
        return argv;
    }
    for (i = 0; i < n; i++) {
        out[i] = from_wide(wargv[i]);
        if (!out[i]) {
            LocalFree(wargv);
            return argv;
        }
    }
    LocalFree(wargv);
    return out;
}

struct plat_mutex {
    CRITICAL_SECTION cs;
};
struct plat_cond {
    CONDITION_VARIABLE cv;
};
struct plat_thread {
    HANDLE h;
    void (*fn)(void *);
    void *arg;
};

plat_mutex *plat_mutex_new(void) {
    plat_mutex *m = (plat_mutex *)malloc(sizeof *m);
    if (m)
        InitializeCriticalSection(&m->cs);
    return m;
}
void plat_mutex_free(plat_mutex *m) {
    if (m) {
        DeleteCriticalSection(&m->cs);
        free(m);
    }
}
void plat_mutex_lock(plat_mutex *m) {
    EnterCriticalSection(&m->cs);
}
void plat_mutex_unlock(plat_mutex *m) {
    LeaveCriticalSection(&m->cs);
}

plat_cond *plat_cond_new(void) {
    plat_cond *c = (plat_cond *)malloc(sizeof *c);
    if (c)
        InitializeConditionVariable(&c->cv);
    return c;
}
void plat_cond_free(plat_cond *c) {
    free(c);
}
void plat_cond_wait(plat_cond *c, plat_mutex *m) {
    SleepConditionVariableCS(&c->cv, &m->cs, INFINITE);
}
void plat_cond_broadcast(plat_cond *c) {
    WakeAllConditionVariable(&c->cv);
}

static unsigned __stdcall thread_main(void *p) {
    plat_thread *t = (plat_thread *)p;
    t->fn(t->arg);
    return 0;
}

plat_thread *plat_thread_start(void (*fn)(void *), void *arg) {
    plat_thread *t = (plat_thread *)malloc(sizeof *t);
    if (!t)
        return NULL;
    t->fn = fn;
    t->arg = arg;
    t->h = (HANDLE)_beginthreadex(NULL, 0, thread_main, t, 0, NULL);
    if (!t->h) {
        free(t);
        return NULL;
    }
    return t;
}

void plat_thread_join(plat_thread *t) {
    WaitForSingleObject(t->h, INFINITE);
    CloseHandle(t->h);
    free(t);
}

#else /* POSIX */

#include <dirent.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

int plat_list_dir(const char *path, plat_dirent **out, size_t *n, char *err, size_t errcap) {
    DIR *d = opendir(path);
    struct dirent *e;
    size_t cap = 0, plen = strlen(path);
    *out = NULL;
    *n = 0;
    if (!d) {
        snprintf(err, errcap, "%s", strerror(errno));
        return -1;
    }
    while ((e = readdir(d)) != NULL) {
        int type = PLAT_OTHER;
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
            continue;
#if defined(DT_DIR) && defined(DT_REG) && defined(DT_LNK)
        if (e->d_type == DT_DIR)
            type = PLAT_DIR;
        else if (e->d_type == DT_REG)
            type = PLAT_FILE;
        else if (e->d_type == DT_LNK)
            type = PLAT_SYMLINK;
        else
#endif
        {
            struct stat st;
            size_t nl = strlen(e->d_name);
            char *full = (char *)malloc(plen + nl + 2);
            if (!full)
                break;
            memcpy(full, path, plen);
            full[plen] = '/';
            memcpy(full + plen + 1, e->d_name, nl + 1);
            if (lstat(full, &st) == 0) {
                if (S_ISLNK(st.st_mode))
                    type = PLAT_SYMLINK;
                else if (S_ISDIR(st.st_mode))
                    type = PLAT_DIR;
                else if (S_ISREG(st.st_mode))
                    type = PLAT_FILE;
            }
            free(full);
        }
        if (push_entry(out, n, &cap, e->d_name, type)) {
            closedir(d);
            return -1;
        }
    }
    closedir(d);
    if (*n)
        qsort(*out, *n, sizeof **out, name_cmp);
    return 0;
}

int plat_path_type(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0)
        return -1;
    if (S_ISDIR(st.st_mode))
        return PLAT_DIR;
    if (S_ISREG(st.st_mode))
        return PLAT_FILE;
    return PLAT_OTHER;
}

int plat_read_file(const char *path, char **buf, size_t *len, char *err, size_t errcap) {
    FILE *f = fopen(path, "rb");
    int r;
    if (!f) {
        snprintf(err, errcap, "%s", strerror(errno));
        return -1;
    }
    r = read_stream(f, buf, len);
    if (r)
        snprintf(err, errcap, "%s", strerror(errno));
    fclose(f);
    return r;
}

int plat_read_stdin(char **buf, size_t *len) {
    return read_stream(stdin, buf, len);
}
int plat_stdout_is_tty(void) {
    return isatty(STDOUT_FILENO);
}
int plat_stdin_is_tty(void) {
    return isatty(STDIN_FILENO);
}
void plat_stdout_binary(void) {}

int plat_cpu_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

char **plat_utf8_argv(int argc, char **argv) {
    (void)argc;
    return argv;
}

struct plat_mutex {
    pthread_mutex_t m;
};
struct plat_cond {
    pthread_cond_t c;
};
struct plat_thread {
    pthread_t t;
    void (*fn)(void *);
    void *arg;
};

plat_mutex *plat_mutex_new(void) {
    plat_mutex *m = (plat_mutex *)malloc(sizeof *m);
    if (m && pthread_mutex_init(&m->m, NULL) != 0) {
        free(m);
        return NULL;
    }
    return m;
}
void plat_mutex_free(plat_mutex *m) {
    if (m) {
        pthread_mutex_destroy(&m->m);
        free(m);
    }
}
void plat_mutex_lock(plat_mutex *m) {
    pthread_mutex_lock(&m->m);
}
void plat_mutex_unlock(plat_mutex *m) {
    pthread_mutex_unlock(&m->m);
}

plat_cond *plat_cond_new(void) {
    plat_cond *c = (plat_cond *)malloc(sizeof *c);
    if (c && pthread_cond_init(&c->c, NULL) != 0) {
        free(c);
        return NULL;
    }
    return c;
}
void plat_cond_free(plat_cond *c) {
    if (c) {
        pthread_cond_destroy(&c->c);
        free(c);
    }
}
void plat_cond_wait(plat_cond *c, plat_mutex *m) {
    pthread_cond_wait(&c->c, &m->m);
}
void plat_cond_broadcast(plat_cond *c) {
    pthread_cond_broadcast(&c->c);
}

static void *thread_main(void *p) {
    plat_thread *t = (plat_thread *)p;
    t->fn(t->arg);
    return NULL;
}

plat_thread *plat_thread_start(void (*fn)(void *), void *arg) {
    plat_thread *t = (plat_thread *)malloc(sizeof *t);
    if (!t)
        return NULL;
    t->fn = fn;
    t->arg = arg;
    if (pthread_create(&t->t, NULL, thread_main, t) != 0) {
        free(t);
        return NULL;
    }
    return t;
}

void plat_thread_join(plat_thread *t) {
    pthread_join(t->t, NULL);
    free(t);
}

#endif
