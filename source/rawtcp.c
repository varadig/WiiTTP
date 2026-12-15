#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#include "common.h"
#include "net.h"
#include "rawtcp.h"
#include "storage.h"
#include "xfer.h"

enum { RAW_OK, RAW_EBADREQ, RAW_ENOTFOUND, RAW_EIO, RAW_EPATH, RAW_ENET };

static void reply(int s, u8 status, u64 v)
{
	u8 b[9];
	b[0] = status;
	for (int i = 0; i < 8; i++)
		b[1 + i] = (u8)(v >> (56 - 8 * i));
	sock_send_all(s, b, sizeof b);
}

static u8 err_status(int e)
{
	return e == ENOENT ? RAW_ENOTFOUND : e == EACCES ? RAW_EPATH : RAW_EIO;
}

static void raw_upload(int s, const char *path, u64 size)
{
	static char tmp[MAX_PATH_LEN];
	size_t pl = strlen(path);

	if (storage_check_path(path) < 0 || storage_is_root(path) || path[pl - 1] == '/') {
		reply(s, RAW_EPATH, 0);
		return;
	}
	snprintf(tmp, sizeof tmp, "%s.part", path);
	int fd = storage_open_write(tmp);
	if (fd < 0) {
		reply(s, RAW_EIO, 0);
		return;
	}
	reply(s, RAW_OK, 0);

	u64 written = 0;
	int x = xfer_sock_to_fd(s, fd, size, NULL, 0, path, &written);
	close(fd);
	if (x != XFER_OK) {
		unlink(tmp);
		if (x == XFER_EDISK) {
			storage_recover(path);
			reply(s, RAW_EIO, written);
		}
		return;
	}
	int c = storage_commit(tmp, path);
	if (c < 0) {
		unlink(tmp);
		reply(s, err_status(-c), written);
		return;
	}
	reply(s, RAW_OK, written);
}

static void raw_download(int s, const char *path, u64 offset)
{
	if (storage_check_path(path) < 0) {
		reply(s, RAW_EPATH, 0);
		return;
	}
	int fd = open(path, O_RDONLY);
	struct stat st;
	if (fd < 0 || fstat(fd, &st) != 0 || S_ISDIR(st.st_mode)) {
		if (fd >= 0)
			close(fd);
		reply(s, RAW_ENOTFOUND, 0);
		return;
	}
	u64 size = st_size64(&st);
	if (offset > size || (offset && fd_seek64(fd, offset) < 0)) {
		close(fd);
		reply(s, RAW_EBADREQ, size);
		return;
	}
	reply(s, RAW_OK, size - offset);
	xfer_fd_to_sock(fd, s, size - offset, path, NULL);
	close(fd);
}

void raw_handle(int s, const char *peer)
{
	static char path[MAX_PATH_LEN];
	u8 h[3], sz[8];

	if (sock_recv_exact(s, h, sizeof h) < 0)
		return;
	u16 plen = (u16)(h[1] << 8 | h[2]);
	if (plen == 0 || plen >= MAX_PATH_LEN) {
		reply(s, RAW_EBADREQ, 0);
		return;
	}
	if (sock_recv_exact(s, path, plen) < 0 || sock_recv_exact(s, sz, sizeof sz) < 0)
		return;
	path[plen] = 0;
	if (memchr(path, 0, plen)) {
		reply(s, RAW_EBADREQ, 0);
		return;
	}

	u64 size = 0;
	for (int i = 0; i < 8; i++)
		size = size << 8 | sz[i];

	int rc;
	switch (h[0]) {
	case 'U':
		raw_upload(s, path, size);
		break;
	case 'D':
		raw_download(s, path, size);
		break;
	case 'R':
		rc = storage_delete(path);
		if (rc == 0)
			printf(" DEL  %s\n", path);
		reply(s, rc == 0 ? RAW_OK : err_status(-rc), 0);
		break;
	case 'M':
		rc = storage_mkdir(path);
		reply(s, rc == 0 ? RAW_OK : err_status(-rc), 0);
		break;
	default:
		reply(s, RAW_EBADREQ, 0);
		break;
	}
}
