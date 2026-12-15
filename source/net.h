#ifndef WIITTP_NET_H
#define WIITTP_NET_H

#include <stddef.h>
#include <gccore.h>

#define NET_ETIMEOUT (-1000)
#define NET_EABORT   (-1001)

int  wnet_start(char *ip, size_t cap);
void wnet_stop(void);

/* Non-blocking listening socket, or < 0. */
int  tcp_listen(u16 port);
/* Returns a client socket (non-blocking), -1 if nobody is waiting, -2 if the socket failed. */
int  sock_accept(int ls, char *peer, size_t cap);
void sock_close(int s);
/* Non-blocking UDP socket for discovery, or < 0. */
int  udp_listen(u16 port);
/* Answers pending discovery datagrams; never waits. */
void discovery_poll(int s);
void sock_abort(int s);

/* > 0 bytes, 0 peer closed, < 0 error / NET_ETIMEOUT / NET_EABORT. */
int  sock_recv_t(int s, void *buf, int len, u32 timeout_ms);
int  sock_recv(int s, void *buf, int len);
int  sock_recv_exact(int s, void *buf, int len);
/* 0 on success. Sends in NET_CHUNK slices. */
int  sock_send_all(int s, const void *buf, int len);
/* Discards up to max_bytes of pending input so a close does not turn into an RST. */
void sock_drain(int s, u64 max_bytes);

#endif
