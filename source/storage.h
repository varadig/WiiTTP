#ifndef WIITTP_STORAGE_H
#define WIITTP_STORAGE_H

#include <sys/stat.h>
#include <gccore.h>

typedef struct {
	const char *name;  /* "sd" */
	const char *root;  /* "sd:/" */
	const char *fs;    /* "FAT" / "NTFS" */
	int mounted;
	u64 total;
	u64 free;
} drive_t;

void storage_init(void);
void storage_shutdown(void);
void storage_refresh(void);
/* Adjusts the cached free space after a write (delta < 0) or delete (delta > 0); a full
 * statvfs walks the whole FAT, which takes seconds on a big disk. */
void storage_account(const char *path, s64 delta);
int  storage_count(void);
const drive_t *storage_get(int i);

/* Drive index if `p` is an absolute path on a mounted drive with no "..", else -1. */
int  storage_check_path(const char *p);
int  storage_is_root(const char *p);

u64  st_size64(const struct stat *st);
int  fd_seek64(int fd, u64 off);

/* 0 or -errno. Delete handles files and empty directories. */
int  storage_delete(const char *p);
int  storage_mkdir(const char *p);
/* Replace `target` with the completed temp file. */
int  storage_commit(const char *tmp, const char *target);

/* Remounts the drive holding `path` if its device stopped answering. 1 = remounted. */
int  storage_recover(const char *path);
void storage_watchdog(void);
/* open(O_WRONLY|O_CREAT|O_TRUNC), remounting the drive and retrying once on failure. */
int  storage_open_write(const char *path);

#endif
