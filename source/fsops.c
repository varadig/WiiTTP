#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#include "common.h"
#include "fsops.h"
#include "storage.h"
#include "ui.h"
#include "xfer.h"

/* Recursion is bounded so the small PPC stack never overflows. */
#define MAX_DEPTH  24
#define PATH_ROOM  (MAX_PATH_LEN - 8)
#define FAT_MAX    0xFFFFFFFFULL

static char s_src[MAX_PATH_LEN], s_dst[MAX_PATH_LEN], s_tmp[MAX_PATH_LEN];

static struct {
	int move, exists, same_drive, fat_dst;
	fsop_progress_fn cb;
	void *ctx;
	fsop_stats_t *st;
	u64 last_cb;
} op;

static int neg_errno(int fallback)
{
	return -(errno ? errno : fallback);
}

static void strip_slash(char *p)
{
	size_t n = strlen(p);
	while (n > 1 && p[n - 1] == '/' && p[n - 2] != ':')
		p[--n] = 0;
}

static int append(char *buf, size_t len, const char *name)
{
	size_t n = strlen(name);
	if (len + 1 + n >= PATH_ROOM)
		return -1;
	buf[len] = '/';
	memcpy(buf + len + 1, name, n + 1);
	return (int)(len + 1 + n);
}

/* dst equals src or lies inside it (FAT is case-insensitive). */
static int inside(const char *src, const char *dst)
{
	size_t n = strlen(src);
	return !strncasecmp(src, dst, n) && (dst[n] == 0 || dst[n] == '/');
}

/*
 * The entries of a directory as NUL-separated names, ending with an empty name. Reading the
 * whole list first means no DIR handle stays open while entries are deleted or while we
 * recurse, which libfat and libntfs do not handle well.
 */
static char *read_names(const char *dir, int *err)
{
	DIR *d = opendir(dir);
	if (!d) {
		*err = neg_errno(EIO);
		return NULL;
	}
	size_t cap = 1024, len = 0;
	char *b = malloc(cap);
	struct dirent *e;
	while (b && (e = readdir(d)) != NULL) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		size_t n = strlen(e->d_name) + 1;
		if (len + n + 1 > cap) {
			char *nb = realloc(b, (len + n + 1) * 2);
			if (!nb) {
				free(b);
				b = NULL;
				break;
			}
			b = nb;
			cap = (len + n + 1) * 2;
		}
		memcpy(b + len, e->d_name, n);
		len += n;
	}
	closedir(d);
	if (!b) {
		*err = -ENOMEM;
		return NULL;
	}
	b[len] = 0;
	return b;
}

static int report(int force)
{
	u64 t = now_ms();
	if (!force && t - op.last_cb < 250)
		return 0;
	op.last_cb = t;
	if (ui_should_abort())
		return -ECANCELED;
	if (op.cb && op.cb(s_src, op.st, op.ctx))
		return -ECANCELED;
	return 0;
}

int fsop_rename(const char *src, const char *dst, int overwrite)
{
	struct stat st;
	if (storage_is_root(src) || storage_is_root(dst))
		return -EACCES;
	if (stat(src, &st) != 0)
		return -ENOENT;
	int case_only = !strcasecmp(src, dst);
	if (!case_only && inside(src, dst))
		return -EINVAL;
	if (!case_only && stat(dst, &st) == 0) {
		if (!overwrite || S_ISDIR(st.st_mode))
			return -EEXIST;
		if (unlink(dst) != 0)
			return neg_errno(EIO);
		storage_account(dst, (s64)st_size64(&st));
	}
	if (rename(src, dst) != 0)
		return neg_errno(EIO);
	note_written(dst);
	return 0;
}

static int measure(size_t sl, int depth)
{
	struct stat st;
	if (stat(s_src, &st) != 0)
		return -ENOENT;
	if (!S_ISDIR(st.st_mode)) {
		u64 sz = st_size64(&st);
		if (op.fat_dst && sz > FAT_MAX)
			return -EFBIG;
		op.st->total += sz;
		return 0;
	}
	if (depth >= MAX_DEPTH)
		return -ELOOP;
	int rc = 0;
	char *names = read_names(s_src, &rc);
	if (!names)
		return rc;
	for (char *n = names; *n && !rc; n += strlen(n) + 1) {
		int l = append(s_src, sl, n);
		rc = l < 0 ? -ENAMETOOLONG : measure(l, depth + 1);
		s_src[sl] = 0;
	}
	free(names);
	return rc;
}

static int copy_file(u64 size)
{
	struct stat st;
	if (stat(s_dst, &st) == 0) {
		if (S_ISDIR(st.st_mode))
			return -EISDIR;
		if (op.exists == FSOP_SKIP) {
			op.st->skipped++;
			op.st->done += size;
			return report(0);
		}
		if (op.exists == FSOP_FAIL)
			return -EEXIST;
		if (op.move && op.same_drive) {
			if (unlink(s_dst) != 0)
				return neg_errno(EIO);
			storage_account(s_dst, (s64)st_size64(&st));
		}
	}

	if (op.move && op.same_drive) {
		if (rename(s_src, s_dst) != 0)
			return neg_errno(EIO);
		op.st->files++;
		op.st->done += size;
		return report(0);
	}

	snprintf(s_tmp, sizeof s_tmp, "%s.part", s_dst);
	int in = open(s_src, O_RDONLY);
	if (in < 0)
		return neg_errno(EIO);
	int out = storage_open_write(s_tmp);
	if (out < 0) {
		close(in);
		return -EIO;
	}

	u8 *buf = xfer_buffer();
	u64 left = size, fdone = 0;
	int rc = 0;
	ui_progress_begin(op.move ? "MOVE" : "COPY", s_dst, size);
	while (left) {
		int want = left > DISK_BUF ? DISK_BUF : (int)left;
		ssize_t r = read(in, buf, want);
		if (r <= 0) {
			rc = -EIO;
			break;
		}
		if (write_all(out, buf, (int)r) < 0) {
			rc = -ENOSPC;
			break;
		}
		left -= r;
		fdone += r;
		op.st->done += r;
		ui_progress(fdone);
		if ((rc = report(0)) != 0)
			break;
	}
	close(in);
	close(out);
	ui_progress_end(fdone, rc == 0);

	if (rc == 0)
		rc = storage_commit(s_tmp, s_dst);
	if (rc != 0) {
		unlink(s_tmp);
		if (rc == -ENOSPC)
			storage_recover(s_dst);
		return rc;
	}
	op.st->files++;
	if (op.move) {
		if (unlink(s_src) != 0)
			return neg_errno(EIO);
		storage_account(s_src, (s64)size);
	}
	return 0;
}

static int copy_any(size_t sl, size_t dl, int depth)
{
	struct stat st, dt;
	if (stat(s_src, &st) != 0)
		return -ENOENT;
	if (!S_ISDIR(st.st_mode))
		return copy_file(st_size64(&st));
	if (depth >= MAX_DEPTH)
		return -ELOOP;

	int dst_exists = stat(s_dst, &dt) == 0;
	if (dst_exists && !S_ISDIR(dt.st_mode))
		return -EEXIST;
	if (!dst_exists && op.move && op.same_drive)
		return rename(s_src, s_dst) == 0 ? 0 : neg_errno(EIO);
	if (!dst_exists && mkdir(s_dst, 0777) != 0)
		return neg_errno(EIO);

	int rc = 0;
	char *names = read_names(s_src, &rc);
	if (!names)
		return rc;
	for (char *n = names; *n && !rc; n += strlen(n) + 1) {
		int a = append(s_src, sl, n), b = append(s_dst, dl, n);
		rc = (a < 0 || b < 0) ? -ENAMETOOLONG : copy_any(a, b, depth + 1);
		s_src[sl] = 0;
		s_dst[dl] = 0;
	}
	free(names);
	/* Fails with ENOTEMPTY when files were skipped; those stay in the source, as intended. */
	if (rc == 0 && op.move)
		rmdir(s_src);
	return rc;
}

int fsop_copy(const char *src, const char *dst, int move, int exists,
              fsop_progress_fn cb, void *ctx, fsop_stats_t *st)
{
	int sd = storage_check_path(src), dd = storage_check_path(dst);
	if (sd < 0 || dd < 0 || storage_is_root(src) || storage_is_root(dst))
		return -EACCES;
	snprintf(s_src, sizeof s_src, "%s", src);
	snprintf(s_dst, sizeof s_dst, "%s", dst);
	strip_slash(s_src);
	strip_slash(s_dst);
	if (inside(s_src, s_dst))
		return -EINVAL;

	memset(st, 0, sizeof *st);
	memset(&op, 0, sizeof op);
	op.move = move;
	op.exists = exists;
	op.same_drive = sd == dd;
	op.fat_dst = !strcmp(storage_get(dd)->fs, "FAT");
	op.cb = cb;
	op.ctx = ctx;
	op.st = st;

	int rc = 0;
	if (!(move && op.same_drive)) {
		rc = measure(strlen(s_src), 0);
		if (rc == 0)
			rc = report(1);
	}
	if (rc == 0)
		rc = copy_any(strlen(s_src), strlen(s_dst), 0);
	if (rc == 0 && move && op.same_drive)
		st->total = st->done;
	return rc;
}

static int delete_any(size_t len, int depth)
{
	struct stat st;
	if (stat(s_src, &st) != 0)
		return -ENOENT;
	if (!S_ISDIR(st.st_mode)) {
		if (unlink(s_src) != 0)
			return neg_errno(EIO);
		storage_account(s_src, (s64)st_size64(&st));
		return 0;
	}
	if (depth >= MAX_DEPTH)
		return -ELOOP;
	int rc = 0;
	char *names = read_names(s_src, &rc);
	if (!names)
		return rc;
	for (char *n = names; *n && !rc; n += strlen(n) + 1) {
		int l = append(s_src, len, n);
		rc = l < 0 ? -ENAMETOOLONG : delete_any(l, depth + 1);
		s_src[len] = 0;
		if (rc == 0 && ui_should_abort())
			rc = -ECANCELED;
	}
	free(names);
	if (rc == 0 && rmdir(s_src) != 0)
		rc = neg_errno(EIO);
	return rc;
}

int fsop_delete_tree(const char *path)
{
	if (storage_check_path(path) < 0 || storage_is_root(path))
		return -EACCES;
	snprintf(s_src, sizeof s_src, "%s", path);
	strip_slash(s_src);
	return delete_any(strlen(s_src), 0);
}
