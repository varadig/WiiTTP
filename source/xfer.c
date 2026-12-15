#include <string.h>
#include <unistd.h>

#include "common.h"
#include "net.h"
#include "ui.h"
#include "xfer.h"

static u8 g_buf[DISK_BUF] ATTRIBUTE_ALIGN(32);

u8 *xfer_buffer(void) { return g_buf; }

int write_all(int fd, const void *buf, int len)
{
	const u8 *p = buf;
	while (len > 0) {
		ssize_t n = write(fd, p, len);
		if (n <= 0)
			return -1;
		p += n;
		len -= n;
	}
	return 0;
}

int xfer_sock_to_fd(int s, int fd, u64 len, const u8 *pre, int prelen,
                    const char *label, u64 *done_out)
{
	u64 done = 0;
	int fill = 0, rc = XFER_OK;

	ui_progress_begin("UP", label, len);
	if (pre && prelen > 0) {
		if ((u64)prelen > len)
			prelen = (int)len;
		memcpy(g_buf, pre, prelen);
		fill = prelen;
		done = prelen;
	}

	while (done < len || fill > 0) {
		if (fill == DISK_BUF || (done == len && fill > 0)) {
			if (write_all(fd, g_buf, fill) < 0) {
				rc = XFER_EDISK;
				break;
			}
			fill = 0;
			ui_progress(done);
			continue;
		}
		u64 want = len - done;
		if (want > (u64)(DISK_BUF - fill))
			want = DISK_BUF - fill;
		if (want > NET_CHUNK)
			want = NET_CHUNK;
		int n = sock_recv(s, g_buf + fill, (int)want);
		if (n <= 0) {
			rc = XFER_ENET;
			break;
		}
		fill += n;
		done += n;
	}

	ui_progress_end(done, rc == XFER_OK);
	if (done_out)
		*done_out = done;
	return rc;
}

int xfer_fd_to_sock(int fd, int s, u64 len, const char *label, u64 *done_out)
{
	u64 done = 0;
	int rc = XFER_OK;

	ui_progress_begin("DOWN", label, len);
	while (done < len) {
		u64 want = len - done;
		if (want > DISK_BUF)
			want = DISK_BUF;
		ssize_t r = read(fd, g_buf, (size_t)want);
		if (r <= 0) {
			rc = XFER_EDISK;
			break;
		}
		if (sock_send_all(s, g_buf, (int)r) < 0) {
			rc = XFER_ENET;
			break;
		}
		done += r;
		ui_progress(done);
	}

	ui_progress_end(done, rc == XFER_OK);
	if (done_out)
		*done_out = done;
	return rc;
}
