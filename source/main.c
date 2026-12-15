#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <gccore.h>
#include <wiiuse/wpad.h>

#include "common.h"
#include "http.h"
#include "net.h"
#include "rawtcp.h"
#include "storage.h"
#include "ui.h"

/*
 * Browsers open speculative connections that may never carry a request. Serving
 * strictly in accept order would stall on such a socket until it timed out, so
 * accepted HTTP sockets are parked here and served in the order requests arrive.
 * Still only one request is processed at a time.
 */
#define MAX_PARKED 8
#define PARK_IDLE_MS 15000

typedef struct {
	int s;
	int len;
	u64 since;
	char peer[16];
	char buf[HTTP_HDR_MAX];
} parked_t;

static parked_t parked[MAX_PARKED];

static void park(int c, const char *peer)
{
	int slot = -1;
	u64 oldest = ~0ULL;
	for (int i = 0; i < MAX_PARKED; i++) {
		if (parked[i].s < 0) {
			slot = i;
			break;
		}
		if (parked[i].since < oldest) {
			oldest = parked[i].since;
			slot = i;
		}
	}
	if (parked[slot].s >= 0)
		sock_abort(parked[slot].s);
	parked[slot].s = c;
	parked[slot].len = 0;
	parked[slot].since = now_ms();
	snprintf(parked[slot].peer, sizeof parked[slot].peer, "%s", peer);
}

/* Serves at most one parked connection that has sent data. Returns 1 if it did. */
static int serve_parked(void)
{
	for (int i = 0; i < MAX_PARKED; i++) {
		parked_t *p = &parked[i];
		if (p->s < 0)
			continue;
		int n = p->len < HTTP_HDR_MAX
		        ? sock_recv_t(p->s, p->buf + p->len, HTTP_HDR_MAX - p->len, 0)
		        : NET_ETIMEOUT;
		if (n > 0) {
			p->len += n;
		} else if (n != NET_ETIMEOUT || (p->len == 0 && now_ms() - p->since > PARK_IDLE_MS)) {
			sock_abort(p->s);
			p->s = -1;
			continue;
		}
		if (p->len > 0) {
			http_handle(p->s, p->peer, p->buf, p->len);
			sock_close(p->s);
			p->s = -1;
			return 1;
		}
	}
	return 0;
}

static void wait_for_exit(void)
{
	printf("\n Press HOME / START to exit.\n");
	while (!g_quit) {
		ui_poll();
		VIDEO_WaitVSync();
	}
}

int main(int argc, char **argv)
{
	ui_init();
	/* HBC passes the full path, e.g. "usb:/apps/WiiTTP/boot.dol" (wiiload passes what we send). */
	if (argc > 0 && argv && argv[0] && strstr(argv[0], ":/") && strlen(argv[0]) < MAX_PATH_LEN)
		snprintf(g_self, sizeof g_self, "%s", argv[0]);
	for (int i = 0; i < MAX_PARKED; i++)
		parked[i].s = -1;
	printf("\n %s v%s - SD/USB file server\n", APP_NAME, APP_VERSION);
	printf(" ------------------------------------------------\n");

	storage_init();
	int any = 0;
	for (int i = 0; i < storage_count(); i++)
		any |= storage_get(i)->mounted;
	if (!any)
		printf(" Warning: no SD card or USB drive mounted.\n");

	printf("\n Starting network (DHCP)...\n");
	char ip[16];
	int hs = -1, rs = -1, us = -1, net_up = 0;
	if (wnet_start(ip, sizeof ip) < 0) {
		printf(" Network init failed. Check the Wii's Internet settings.\n");
		wait_for_exit();
		goto out;
	}
	net_up = 1;

	hs = tcp_listen(HTTP_PORT);
	rs = tcp_listen(RAW_PORT);
	us = udp_listen(DISCOVERY_PORT);
	if (hs < 0) {
		printf(" Cannot listen on port %d.\n", HTTP_PORT);
		wait_for_exit();
		goto out;
	}

	printf("\n Browser : http://%s/\n", ip);
	if (rs >= 0)
		printf(" Raw TCP : %s:%d  (tools/wiittp.py)\n", ip, RAW_PORT);
	if (us >= 0)
		printf(" Discovery: UDP %d (WiiTTP PC finds this Wii)\n", DISCOVERY_PORT);
	printf(" HOME / START / Reset: exit to loader   D-pad: scroll the log\n\n");

	/*
	 * One connection at a time: further clients wait in the listen backlog until
	 * the current transfer completes, so IOS never juggles parallel streams.
	 */
	int failures = 0;
	while (!g_quit) {
		char peer[16];
		int served = 0;

		ui_poll();

		int c;
		while ((c = sock_accept(hs, peer, sizeof peer)) >= 0)
			park(c, peer);
		/* IOS sometimes loses the network (Wi-Fi drop, DHCP renewal): bring it back. */
		failures = c == -2 ? failures + 1 : 0;
		if (failures >= 30) {
			failures = 0;
			printf("\n Network lost, restarting it...\n");
			for (int i = 0; i < MAX_PARKED; i++) {
				sock_abort(parked[i].s);
				parked[i].s = -1;
			}
			sock_abort(hs);
			sock_abort(rs);
			sock_abort(us);
			hs = rs = us = -1;
			wnet_stop();
			while (!g_quit && (wnet_start(ip, sizeof ip) < 0 || (hs = tcp_listen(HTTP_PORT)) < 0)) {
				for (int t = 0; t < 120 && !g_quit; t++) {
					ui_poll();
					VIDEO_WaitVSync();
				}
			}
			rs = tcp_listen(RAW_PORT);
			us = udp_listen(DISCOVERY_PORT);
			printf(" Network is back: http://%s/\n\n", ip);
			continue;
		}
		served = serve_parked();

		if (rs >= 0 && !g_quit) {
			c = sock_accept(rs, peer, sizeof peer);
			if (c >= 0) {
				raw_handle(c, peer);
				sock_close(c);
				served = 1;
			}
		}
		discovery_poll(us);
		if (g_restart) {
			printf("\n %s was replaced: restarting through the loader...\n", g_self);
			break;
		}
		if (!served)
			storage_watchdog();
		if (!served)
			VIDEO_WaitVSync();
	}

out:
	printf("\n Shutting down...\n");
	for (int i = 0; i < MAX_PARKED; i++)
		sock_abort(parked[i].s);
	sock_abort(hs);
	sock_abort(rs);
	sock_abort(us);
	if (net_up)
		wnet_stop();
	storage_shutdown();
	if (g_poweroff)
		SYS_ResetSystem(SYS_POWEROFF, 0, 0);
	exit(0);
	return 0;
}
