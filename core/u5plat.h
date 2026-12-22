/* u5plat - the few file-system calls u5session needs, with UTF-8 paths, for POSIX (Android, Linux) and Windows. */
#ifndef U5PLAT_H
#define U5PLAT_H
#include <stdint.h>
#include <stdio.h>

FILE *pl_open(const char *path, const char *mode);
int  pl_seek(FILE *f, uint64_t off);
int  pl_sync(FILE *f);                                       /* flush to the disk itself */
int  pl_replace(const char *from, const char *to);           /* rename, replacing 'to' */
int  pl_rename(const char *from, const char *to);            /* rename, fails when 'to' exists */
int  pl_mkdir(const char *path);                             /* 0 also when it is there already */
int  pl_rmdir(const char *path);                             /* only an empty one */
int  pl_remove(const char *path);
int  pl_stat(const char *path, int *is_dir, uint64_t *size, int64_t *mtime);      /* 0 = exists */
/* calls fn for every entry except . and .. ; nonzero = cannot be read */
int  pl_list(const char *dir, void (*fn)(void *ud, const char *name), void *ud);

#endif
