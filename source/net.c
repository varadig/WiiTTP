#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <network.h>

#include "common.h"
#include "net.h"
#include "ui.h"

#ifndef IOS_O_NONBLOCK
#define IOS_O_NONBLOCK 0x04
#endif

/*
 * IOS's socket module does not reliably honour SO_RCVTIMEO / SO_SNDTIMEO, and a
 * blocking net_recv() cannot be interrupted by the HOME button. All sockets are
 * therefore non-blocking and every wait is a short sleep loop with our own
 * deadline, which also keeps the controller responsive mid-transfer.
 */

static int set_nonblock(int s)
{
	int f = net_fcntl(s, F_GETFL, 0);
	if (f < 0)
		return f;
	return net_fcntl(s, F_SETFL, f | IOS_O_NONBLOCK);
}

int wnet_start(char *ip, size_t cap)
{
	char buf[16] = {0};
	for (int i = 0; i < 3 && !g_quit; i++) {
		if (if_config(buf, NULL, NULL, true, 20) >= 0) {
			snprintf(ip, cap, "%s", buf);
			return 0;
		}
		ui_poll();
	}
	return -1;
}

void wnet_stop(void)
{
	net_deinit();
}

int tcp_listen(u16 port)
{
	int s = net_socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
	if (s < 0)
		return s;

	u32 one = 1;
	net_setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

	struct sockaddr_in a;
	memset(&a, 0, sizeof a);
	a.sin_len = sizeof a;
	a.sin_family = AF_INET;
	a.sin_port = htons(port);
	a.sin_addr.s_addr = htonl(INADDR_ANY);

	if (net_bind(s, (struct sockaddr *)&a, sizeof a) < 0 ||
	    net_listen(s, LISTEN_BACKLOG) < 0 || set_nonblock(s) < 0) {
		net_close(s);
		return -1;
	}
	return s;
}

int sock_accept(int ls, char *peer, size_t cap)
{
	struct sockaddr_in a;
	socklen_t al = sizeof a;
	memset(&a, 0, sizeof a);
	int c = net_accept(ls, (struct sockaddr *)&a, &al);
	if (c < 0)
		return (c == -EAGAIN || c == -EWOULDBLOCK) ? -1 : -2;
	if (set_nonblock(c) < 0) {
		net_close(c);
		return -1;
	}
	if (peer)
		snprintf(peer, cap, "%s", inet_ntoa(a.sin_addr));
	return c;
}

void sock_abort(int s)
{
	if (s >= 0)
		net_close(s);
}

/* IOS turns a close with data still in flight into an RST; send FIN first and
 * wait for the client to finish reading and close its side. */
void sock_close(int s)
{
	static u8 junk[512];
	if (s < 0)
		return;
	net_shutdown(s, 1);
	u64 deadline = now_ms() + 2000;
	while (now_ms() < deadline) {
		int n = net_recv(s, junk, sizeof junk, 0);
		if (n == 0 || (n < 0 && n != -EAGAIN))
			break;
		if (n < 0)
			usleep(2000);
	}
	net_close(s);
}

int sock_recv_t(int s, void *buf, int len, u32 timeout_ms)
{
	u64 deadline = now_ms() + timeout_ms;
	if (len > NET_CHUNK)
		len = NET_CHUNK;
	for (;;) {
		int n = net_recv(s, buf, len, 0);
		if (n >= 0)
			return n;
		if (n != -EAGAIN)
			return n;
		if (ui_should_abort())
			return NET_EABORT;
		if (now_ms() >= deadline)
			return NET_ETIMEOUT;
		usleep(1000);
	}
}

int sock_recv(int s, void *buf, int len)
{
	return sock_recv_t(s, buf, len, IO_TIMEOUT_MS);
}

int sock_recv_exact(int s, void *buf, int len)
{
	u8 *p = buf;
	while (len > 0) {
		int n = sock_recv(s, p, len);
		if (n <= 0)
			return n < 0 ? n : -1;
		p += n;
		len -= n;
	}
	return 0;
}

/*
 * On a non-blocking socket IOS may transmit part of a buffer and still return
 * -EAGAIN, so a retry duplicates data. Sends therefore run in blocking mode.
 */
int sock_send_all(int s, const void *buf, int len)
{
	const u8 *p = buf;
	int rc = 0;
	int f = net_fcntl(s, F_GETFL, 0);
	if (f >= 0)
		net_fcntl(s, F_SETFL, f & ~IOS_O_NONBLOCK);
	while (len > 0) {
		if (ui_should_abort()) {
			rc = NET_EABORT;
			break;
		}
		int n = net_send(s, p, len > NET_CHUNK ? NET_CHUNK : len, 0);
		if (n <= 0) {
			rc = n < 0 ? n : -1;
			break;
		}
		p += n;
		len -= n;
	}
	if (f >= 0)
		net_fcntl(s, F_SETFL, f | IOS_O_NONBLOCK);
	return rc;
}

void sock_drain(int s, u64 max_bytes)
{
	static u8 junk[1024];
	while (max_bytes > 0) {
		int n = sock_recv_t(s, junk, sizeof junk, 1000);
		if (n <= 0)
			break;
		max_bytes -= (u64)n > max_bytes ? max_bytes : (u64)n;
	}
}

int udp_listen(u16 port)
{
	int s = net_socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (s < 0)
		return s;

	struct sockaddr_in a;
	memset(&a, 0, sizeof a);
	a.sin_len = sizeof a;
	a.sin_family = AF_INET;
	a.sin_port = htons(port);
	a.sin_addr.s_addr = htonl(INADDR_ANY);

	if (net_bind(s, (struct sockaddr *)&a, sizeof a) < 0 || set_nonblock(s) < 0) {
		net_close(s);
		return -1;
	}
	return s;
}

void discovery_poll(int s)
{
	static const char ask[] = "WIITTP?";
	char buf[64], reply[96];
	struct sockaddr_in from;

	if (s < 0)
		return;
	/* A few per call at most, so a flood cannot starve the TCP side. */
	for (int i = 0; i < 4; i++) {
		socklen_t fl = sizeof from;
		memset(&from, 0, sizeof from);
		int n = net_recvfrom(s, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
		if (n <= 0)
			return;
		if (n < (int)sizeof ask - 1 || memcmp(buf, ask, sizeof ask - 1))
			continue;
		int rl = snprintf(reply, sizeof reply, "WIITTP/%s http=%d raw=%d", APP_VERSION, HTTP_PORT, RAW_PORT);
		net_sendto(s, reply, rl, 0, (struct sockaddr *)&from, fl);
	}
}
