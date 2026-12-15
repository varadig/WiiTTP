#ifndef WIITTP_XFER_H
#define WIITTP_XFER_H

#include <gccore.h>

#define XFER_OK     0
#define XFER_ENET  (-1)
#define XFER_EDISK (-2)

/* The single shared transfer buffer (DISK_BUF bytes). Only one transfer runs at a time. */
u8  *xfer_buffer(void);
int  write_all(int fd, const void *buf, int len);

/* Stream exactly `len` bytes socket -> file. `pre` holds body bytes already read with the headers. */
int  xfer_sock_to_fd(int s, int fd, u64 len, const u8 *pre, int prelen,
                     const char *label, u64 *done);
/* Stream exactly `len` bytes file -> socket. */
int  xfer_fd_to_sock(int fd, int s, u64 len, const char *label, u64 *done);

#endif
