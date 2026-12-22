/* u5plat - see u5plat.h */
#ifdef _WIN32
#define _CRT_SECURE_NO_WARNINGS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <io.h>
#include "u5plat.h"

typedef wchar_t wpath[1200];
static const wchar_t *w(const char *s, wchar_t *o)
{
    wchar_t *p;
    if (!MultiByteToWideChar(CP_UTF8, 0, s, -1, o, 1200)) o[0] = 0;
    for (p = o; *p; p++) if (*p == '/') *p = '\\';
    return o;
}
FILE *pl_open(const char *p, const char *m) { wpath a, b; return _wfopen(w(p, a), w(m, b)); }
int pl_seek(FILE *f, uint64_t o) { return _fseeki64(f, (__int64)o, SEEK_SET); }
int pl_sync(FILE *f) { return fflush(f) || _commit(_fileno(f)); }
int pl_replace(const char *a, const char *b) { wpath x, y; return !MoveFileExW(w(a, x), w(b, y), MOVEFILE_REPLACE_EXISTING); }
int pl_rename(const char *a, const char *b) { wpath x, y; return !MoveFileExW(w(a, x), w(b, y), 0); }
int pl_mkdir(const char *p) { wpath a; return !CreateDirectoryW(w(p, a), 0) && GetLastError() != ERROR_ALREADY_EXISTS; }
int pl_rmdir(const char *p) { wpath a; return !RemoveDirectoryW(w(p, a)); }
int pl_remove(const char *p) { wpath a; return !DeleteFileW(w(p, a)); }
int pl_stat(const char *p, int *d, uint64_t *s, int64_t *t)
{
    wpath a; WIN32_FILE_ATTRIBUTE_DATA i;
    if (!GetFileAttributesExW(w(p, a), GetFileExInfoStandard, &i)) return 1;
    if (d) *d = (i.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (s) *s = (uint64_t)i.nFileSizeHigh << 32 | i.nFileSizeLow;
    if (t) *t = (int64_t)(((uint64_t)i.ftLastWriteTime.dwHighDateTime << 32 | i.ftLastWriteTime.dwLowDateTime) / 10000000u) - 11644473600LL;
    return 0;
}
int pl_list(const char *dir, void (*fn)(void *, const char *), void *ud)
{
    wpath a; WIN32_FIND_DATAW d; HANDLE h; char n[1024]; size_t k;
    w(dir, a); k = wcslen(a); if (k + 3 > 1200) return 1;
    a[k] = '\\'; a[k + 1] = '*'; a[k + 2] = 0;
    h = FindFirstFileW(a, &d); if (h == INVALID_HANDLE_VALUE) return 1;
    do {
        if (WideCharToMultiByte(CP_UTF8, 0, d.cFileName, -1, n, sizeof n, 0, 0) && strcmp(n, ".") && strcmp(n, "..")) fn(ud, n);
    } while (FindNextFileW(h, &d));
    FindClose(h); return 0;
}
#else
#define _FILE_OFFSET_BITS 64
#define _POSIX_C_SOURCE 200809L
#include <dirent.h>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "u5plat.h"

FILE *pl_open(const char *p, const char *m) { return fopen(p, m); }
int pl_seek(FILE *f, uint64_t o) { return fseeko(f, (off_t)o, SEEK_SET); }
int pl_sync(FILE *f) { return fflush(f) || fsync(fileno(f)); }
int pl_replace(const char *a, const char *b) { return rename(a, b); }
int pl_rename(const char *a, const char *b) { struct stat s; return lstat(b, &s) == 0 ? 1 : rename(a, b); }
int pl_mkdir(const char *p) { return mkdir(p, 0775) && errno != EEXIST; }
int pl_rmdir(const char *p) { return rmdir(p); }
int pl_remove(const char *p) { return unlink(p); }
int pl_stat(const char *p, int *d, uint64_t *s, int64_t *t)
{
    struct stat i;
    if (stat(p, &i)) return 1;
    if (d) *d = S_ISDIR(i.st_mode);
    if (s) *s = (uint64_t)i.st_size;
    if (t) *t = (int64_t)i.st_mtime;
    return 0;
}
int pl_list(const char *dir, void (*fn)(void *, const char *), void *ud)
{
    DIR *d = opendir(dir); struct dirent *e;
    if (!d) return 1;
    while ((e = readdir(d)) != 0) if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) fn(ud, e->d_name);
    closedir(d); return 0;
}
#endif
