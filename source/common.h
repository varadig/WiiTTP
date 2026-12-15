#ifndef WIITTP_COMMON_H
#define WIITTP_COMMON_H

#include <gccore.h>

#define APP_NAME "WiiTTP"
#ifndef APP_VERSION
#define APP_VERSION "dev"
#endif

#define HTTP_PORT     80
#define RAW_PORT      8081
/* UDP: answers "WIITTP?" so PC tools can find the Wii without knowing its address. */
#define DISCOVERY_PORT 8082
#define LISTEN_BACKLOG 3

/* Never hand IOS more than this per net_send/net_recv call. */
#define NET_CHUNK     8192
/* Disk side batches several network chunks into one FAT write. */
#define DISK_BUF      (64 * 1024)
/* A transfer is aborted after this long without a single byte of progress. */
#define IO_TIMEOUT_MS 20000

#define MAX_PATH_LEN  512
#define HTTP_HDR_MAX  4096

extern volatile int g_quit;
extern volatile int g_poweroff;
/* Path this boot.dol was started from (argv[0] from the loader), or "" if unknown. */
extern char g_self[MAX_PATH_LEN];
/* Set when an upload replaced g_self: the main loop exits to the loader so the new build runs. */
extern volatile int g_restart;
void note_written(const char *path);

#endif
