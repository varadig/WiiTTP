#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <fat.h>
#include <sdcard/wiisd_io.h>
#include <ogc/usbstorage.h>
#ifdef HAVE_NTFS
#include <ntfs.h>
#endif

#include "common.h"
#include "storage.h"
#include "ui.h"

#define USB_WAIT_MS 8000

static drive_t drives[] = {
	{ "sd",  "sd:/",  "FAT", 0, 0, 0 },
	{ "usb", "usb:/", "FAT", 0, 0, 0 },
};
#define NDRIVES ((int)(sizeof drives / sizeof drives[0]))

static int mount_usb(drive_t *d)
{
	const DISC_INTERFACE *io = &__io_usbstorage;
	u64 t0 = now_ms();
	int ready = 0;

	/* Hard drives can take several seconds to spin up after power-on. */
	printf(" Waiting for USB storage (A = skip)...");
	fflush(stdout);
	while (now_ms() - t0 < USB_WAIT_MS && !g_quit) {
		if (io->startup() && io->isInserted()) {
			ready = 1;
			break;
		}
		if (ui_poll() & UI_A)
			break;
		usleep(200000);
	}
	printf("\r                                        \r");
	if (!ready)
		return 0;

	if (fatMountSimple(d->name, io)) {
		d->fs = "FAT";
		return 1;
	}
#ifdef HAVE_NTFS
	sec_t *parts = NULL;
	int n = ntfsFindPartitions(io, &parts);
	if (n > 0) {
		int ok = ntfsMount(d->name, io, parts[0], CACHE_DEFAULT_PAGE_COUNT,
		                   CACHE_DEFAULT_PAGE_SIZE, NTFS_DEFAULT | NTFS_RECOVER);
		free(parts);
		if (ok) {
			d->fs = "NTFS";
			return 1;
		}
	}
#endif
	return 0;
}

/* A failed statvfs keeps the last known values rather than reporting an empty drive. */
static void update_space(drive_t *d)
{
	struct statvfs v;
	if (statvfs(d->root, &v) == 0 && v.f_blocks) {
		u64 bs = v.f_frsize ? v.f_frsize : v.f_bsize;
		d->total = bs * (u64)v.f_blocks;
		d->free = bs * (u64)v.f_bfree;
	}
}

static int remount(int i);

/* Explicit rescan: also tries to bring back a drive that dropped off. */
void storage_refresh(void)
{
	for (int i = 0; i < NDRIVES; i++) {
		if (!drives[i].mounted)
			remount(i);
		else
			update_space(&drives[i]);
	}
}

void storage_account(const char *path, s64 delta)
{
	for (int i = 0; i < NDRIVES; i++) {
		drive_t *d = &drives[i];
		if (!d->mounted || strncmp(path, d->root, strlen(d->root)))
			continue;
		s64 f = (s64)d->free + delta;
		d->free = f < 0 ? 0 : (u64)f > d->total ? d->total : (u64)f;
		return;
	}
}

void storage_init(void)
{
	drives[0].mounted = fatMountSimple(drives[0].name, &__io_wiisd);
	drives[1].mounted = mount_usb(&drives[1]);

	for (int i = 0; i < NDRIVES; i++) {
		drive_t *d = &drives[i];
		if (!d->mounted) {
			printf(" %-5s not found\n", d->root);
			continue;
		}
		/* statvfs walks the whole FAT; on a big USB disk that takes a moment. */
		printf(" %-5s %-4s reading free space...", d->root, d->fs);
		fflush(stdout);
		update_space(d);
		printf("\r %-5s %-4s %8.2f GB free of %8.2f GB      \n", d->root, d->fs,
		       d->free / 1073741824.0, d->total / 1073741824.0);
	}
}

static void unmount(drive_t *d)
{
	if (!d->mounted)
		return;
#ifdef HAVE_NTFS
	if (!strcmp(d->fs, "NTFS")) {
		ntfsUnmount(d->name, true);
		d->mounted = 0;
		return;
	}
#endif
	fatUnmount(d->name);
	d->mounted = 0;
}

void storage_shutdown(void)
{
	for (int i = 0; i < NDRIVES; i++)
		unmount(&drives[i]);
}

static const DISC_INTERFACE *io_of(int i)
{
	return i == 0 ? &__io_wiisd : &__io_usbstorage;
}

/* Reads sector 0 straight from the device, bypassing libfat's cache. */
static int device_alive(int i)
{
	static u8 sector[4096] ATTRIBUTE_ALIGN(32);
	const DISC_INTERFACE *io = io_of(i);
	/* A flash stick can be busy for a moment after a large write; one failed read
	 * must not trigger a remount, which is far riskier than waiting. */
	for (int t = 0; t < 3; t++) {
		if (t)
			usleep(500000);
		if (io->isInserted() && io->readSectors(0, 1, sector))
			return 1;
	}
	return 0;
}

static int remount(int i)
{
	drive_t *d = &drives[i];
	printf("\n %s stopped responding, remounting...\n", d->root);
	/* Shut the device down first: fatUnmount flushes libfat's dirty cache, and every
	 * write to a dead USB drive retries with multi-second timeouts, which locks the
	 * app up for minutes. A closed device fails those writes at once. */
	printf(" closing the device...\n");
	io_of(i)->shutdown();
	printf(" unmounting...\n");
	unmount(d);
	usleep(500000);
	printf(" mounting again...\n");
	d->mounted = i == 0 ? fatMountSimple(d->name, io_of(i)) : mount_usb(d);
	if (d->mounted)
		update_space(d);
	printf(" %s %s\n", d->root, d->mounted ? "is back" : "could not be remounted");
	return d->mounted;
}

int storage_recover(const char *path)
{
	for (int i = 0; i < NDRIVES; i++) {
		size_t rl = strlen(drives[i].root);
		if (strncmp(path, drives[i].root, rl))
			continue;
		if (drives[i].mounted && device_alive(i))
			return 0;
		return remount(i);
	}
	return 0;
}

/*
 * USB drives (flash sticks included) can drop off the bus after a while; libogc
 * does not notice, and libfat keeps failing. Probing the device while idle both
 * keeps it awake and lets us remount it before the next request.
 */
void storage_watchdog(void)
{
	static u64 last;
	u64 t = now_ms();
	if (t - last < 10000)
		return;
	last = t;
	if (drives[1].mounted && !device_alive(1))
		remount(1);
}

int storage_open_write(const char *path)
{
	int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	if (fd >= 0)
		return fd;
	printf(" open %s: %s\n", path, strerror(errno));
	if (storage_recover(path))
		fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0666);
	return fd;
}

int storage_count(void) { return NDRIVES; }
const drive_t *storage_get(int i) { return (i >= 0 && i < NDRIVES) ? &drives[i] : NULL; }

int storage_check_path(const char *p)
{
	size_t n = strlen(p);
	/* leave room for the ".part" suffix of in-progress uploads */
	if (n == 0 || n >= MAX_PATH_LEN - 8)
		return -1;
	if (strchr(p, '\\') || strchr(p, '\r') || strchr(p, '\n'))
		return -1;

	const char *seg = strchr(p, '/');
	while (seg) {
		const char *s = seg + 1;
		if (s[0] == '.' && s[1] == '.' && (s[2] == '/' || s[2] == 0))
			return -1;
		seg = strchr(s, '/');
	}

	for (int i = 0; i < NDRIVES; i++) {
		size_t rl = strlen(drives[i].root);
		if (drives[i].mounted && !strncmp(p, drives[i].root, rl)) {
			if (strchr(p + rl, ':'))
				return -1;
			return i;
		}
	}
	return -1;
}

int storage_is_root(const char *p)
{
	for (int i = 0; i < NDRIVES; i++) {
		size_t rl = strlen(drives[i].root);
		if (!strncmp(p, drives[i].root, rl) && (p[rl] == 0 || (p[rl] == '/' && p[rl + 1] == 0)))
			return 1;
		if (!strncmp(p, drives[i].root, rl - 1) && p[rl - 1] == 0)
			return 1;
	}
	return 0;
}

u64 st_size64(const struct stat *st)
{
	/* libfat stores sizes as u32; with a 32-bit off_t files of 2-4 GB come back negative. */
	if (sizeof(st->st_size) < 8)
		return (u64)(u32)st->st_size;
	return (u64)st->st_size;
}

int fd_seek64(int fd, u64 off)
{
	if (sizeof(off_t) < 8 && off > 0x7FFFFFFFULL)
		return -1;
	return lseek(fd, (off_t)off, SEEK_SET) < 0 ? -1 : 0;
}

int storage_delete(const char *p)
{
	if (storage_check_path(p) < 0 || storage_is_root(p))
		return -EACCES;
	struct stat st;
	if (stat(p, &st) != 0)
		return -ENOENT;
	int dir = S_ISDIR(st.st_mode);
	int r = dir ? rmdir(p) : unlink(p);
	if (r != 0)
		return -(errno ? errno : EIO);
	if (!dir)
		storage_account(p, (s64)st_size64(&st));
	return 0;
}

int storage_mkdir(const char *p)
{
	if (storage_check_path(p) < 0 || storage_is_root(p))
		return -EACCES;
	if (mkdir(p, 0777) == 0)
		return 0;
	struct stat st;
	if (stat(p, &st) == 0 && S_ISDIR(st.st_mode))
		return 0;
	return -(errno ? errno : EIO);
}

int storage_commit(const char *tmp, const char *target)
{
	/* FAT rename() will not overwrite an existing file. */
	struct stat st;
	u64 old = 0, add = 0;
	if (stat(target, &st) == 0) {
		if (S_ISDIR(st.st_mode))
			return -EISDIR;
		old = st_size64(&st);
		unlink(target);
	}
	if (stat(tmp, &st) == 0)
		add = st_size64(&st);
	if (rename(tmp, target) != 0)
		return -(errno ? errno : EIO);
	storage_account(target, (s64)old - (s64)add);
	note_written(target);
	return 0;
}
