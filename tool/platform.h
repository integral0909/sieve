/* Small platform layer for the sv tool: directories, files, threads. */
#ifndef SV_PLATFORM_H
#define SV_PLATFORM_H

#include <stddef.h>

enum { PLAT_FILE = 0, PLAT_DIR = 1, PLAT_OTHER = 2, PLAT_SYMLINK = 3 };

typedef struct {
    char *name;
    int type;
} plat_dirent;

/* List a directory (without "." and ".."). Entries are sorted by name.
 * Returns 0 or -1 with errno-like text in err. Free with plat_free_list. */
int plat_list_dir(const char *path, plat_dirent **out, size_t *n, char *err, size_t errcap);
void plat_free_list(plat_dirent *list, size_t n);

/* Type of a path, following symlinks. -1 if it does not exist. */
int plat_path_type(const char *path);

/* Read a whole file. Returns 0 or -1 with a message in err. */
int plat_read_file(const char *path, char **buf, size_t *len, char *err, size_t errcap);

/* Read all of standard input. */
int plat_read_stdin(char **buf, size_t *len);

int plat_stdout_is_tty(void);
int plat_stdin_is_tty(void);
int plat_cpu_count(void);
void plat_stdout_binary(void);

/* Command line arguments as UTF-8. On Windows the C runtime's argv uses the
 * ANSI code page, so this rebuilds it from the wide command line; elsewhere
 * it returns argv unchanged. The result lives for the whole program. */
char **plat_utf8_argv(int argc, char **argv);

/* Threads */
typedef struct plat_mutex plat_mutex;
typedef struct plat_cond plat_cond;
typedef struct plat_thread plat_thread;

plat_mutex *plat_mutex_new(void);
void plat_mutex_free(plat_mutex *m);
void plat_mutex_lock(plat_mutex *m);
void plat_mutex_unlock(plat_mutex *m);

plat_cond *plat_cond_new(void);
void plat_cond_free(plat_cond *c);
void plat_cond_wait(plat_cond *c, plat_mutex *m);
void plat_cond_broadcast(plat_cond *c);

plat_thread *plat_thread_start(void (*fn)(void *), void *arg);
void plat_thread_join(plat_thread *t);

#endif
