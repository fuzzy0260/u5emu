/* u5folder - a host folder shown to the player as its FAT32 data drive.
 *
 * Portable C99, no file access of its own. The FAT and the directories live in memory; file contents are read from the
 * host files on demand. What the player writes is kept in memory until u5f_commit puts it into the folder.
 *
 *   start:   f = u5f_new(...); (u5f_load the saved state, if any); u5f_sync_begin; u5f_sync_item for everything in
 *            the folder, parents first; u5f_sync_end. Then use u5f_read / u5f_write as drive 0.
 *   running: u5f_commit now and then (between u5m_run calls), then u5f_save.
 * The drive's contents never change under a running player, except by u5f_sync_end: call that only before a cold boot.
 *
 * Paths are UTF-8, relative to the folder, separated by '/'.
 */
#ifndef U5FOLDER_H
#define U5FOLDER_H
#include "u5cpu.h"

typedef struct u5f u5f;

typedef struct u5fhost {
    void *ud;
    /* returns the number of bytes read (short at the end of the file), < 0 on error */
    int (*read)(void *ud, const char *path, uint64_t off, uint8_t *buf, uint32_t n);
    /* write 'n' bytes at 'off' of a temporary file belonging to 'path'; off 0 starts it afresh (n may be 0). 0 = ok */
    int (*write)(void *ud, const char *path, uint64_t off, const uint8_t *buf, uint32_t n);
    /* the temporary file is complete: put it in place of 'path'; report the new file's time. 0 = ok */
    int (*finish)(void *ud, const char *path, int64_t *mtime);
    int (*rename)(void *ud, const char *from, const char *to);
    int (*mkdir)(void *ud, const char *path);
    /* the player deleted it. The host should keep a copy (trash folder); a folder is only removed when empty. */
    int (*discard)(void *ud, const char *path, int is_dir);
} u5fhost;

U5API u5f *u5f_new(const u5fhost *host, uint32_t megabytes);        /* empty, formatted; 512..131072 MB */
U5API void u5f_free(u5f *f);
U5API uint32_t u5f_sectors(const u5f *f);                           /* size of the disk, 512-byte sectors */
U5API void u5f_set_timezone(u5f *f, int32_t seconds_east);          /* for the file dates the player sees */

U5API int u5f_read(u5f *f, uint32_t sector, uint8_t *buf);          /* 0 = ok */
U5API int u5f_write(u5f *f, uint32_t sector, const uint8_t *buf);

/* Bring the drive up to date with the folder. attr: 1 read-only, 2 hidden, 4 system. With dry != 0 nothing is changed.
 * u5f_sync_end returns the number of differences (0 = nothing changed), or -1 when the files do not fit. */
U5API void u5f_sync_begin(u5f *f, int dry);
U5API int  u5f_sync_item(u5f *f, const char *path, int is_dir, uint32_t size, int64_t mtime, int attr);
U5API int  u5f_sync_end(u5f *f);

/* Put what the player wrote, renamed or deleted into the folder. Returns the number of changes made, -1 if the player is
 * in the middle of a write (nothing done, try again later), -2 if the host refused one (kept, tried again next time),
 * -3 if more than 5 files and a quarter of all would be deleted (nothing done unless allow_mass_delete: the drive was
 * probably formatted; ask the user, or start again from a new u5f). */
U5API int  u5f_commit(u5f *f, int allow_mass_delete);

U5API uint8_t *u5f_save(const u5f *f, uint32_t *len);               /* malloc'd, release with u5f_buf_free */
U5API void u5f_buf_free(void *p);
U5API u5f *u5f_load(const u5fhost *host, const uint8_t *data, uint32_t len);       /* NULL if damaged */

#endif
