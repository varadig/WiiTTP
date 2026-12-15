#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdbool.h>
#include <gccore.h>
#include <wiiuse/wpad.h>
#include <ogc/lwp_watchdog.h>

#include "common.h"
#include "ui.h"

volatile int g_quit = 0;
volatile int g_poweroff = 0;
volatile int g_restart = 0;
char g_self[MAX_PATH_LEN];

void note_written(const char *path)
{
	if (g_self[0] && !strcasecmp(path, g_self))
		g_restart = 1;
}

static void *xfb;
static GXRModeObj *rmode;
static u64 last_poll;

static const char *p_verb;
static char p_name[40];
static u64 p_total, p_start, p_last;

static void on_power(void) { g_poweroff = 1; g_quit = 1; }
static void on_wpad_power(s32 chan) { g_poweroff = 1; g_quit = 1; }

u64 now_ms(void) { return ticks_to_millisecs(gettime()); }

void ui_init(void)
{
	VIDEO_Init();
	WPAD_Init();
	PAD_Init();

	rmode = VIDEO_GetPreferredMode(NULL);
	xfb = MEM_K0_TO_K1(SYS_AllocateFramebuffer(rmode));
	console_init(xfb, 20, 20, rmode->fbWidth, rmode->xfbHeight,
	             rmode->fbWidth * VI_DISPLAY_PIX_SZ);
	VIDEO_Configure(rmode);
	VIDEO_SetNextFramebuffer(xfb);
	VIDEO_SetBlack(false);
	VIDEO_Flush();
	VIDEO_WaitVSync();
	if (rmode->viTVMode & VI_NON_INTERLACE)
		VIDEO_WaitVSync();

	SYS_SetPowerCallback(on_power);
	WPAD_SetPowerButtonCallback(on_wpad_power);
	last_poll = now_ms();
}

u32 ui_poll(void)
{
	u32 out = 0;
	WPAD_ScanPads();
	PAD_ScanPads();
	u32 w = WPAD_ButtonsDown(0);
	u16 p = PAD_ButtonsDown(0);

	if ((w & (WPAD_BUTTON_HOME | WPAD_CLASSIC_BUTTON_HOME)) || (p & PAD_BUTTON_START) ||
	    SYS_ResetButtonDown()) {
		out |= UI_HOME;
		g_quit = 1;
	}
	if ((w & (WPAD_BUTTON_A | WPAD_CLASSIC_BUTTON_A)) || (p & PAD_BUTTON_A))
		out |= UI_A;

	last_poll = now_ms();
	return out;
}

int ui_should_abort(void)
{
	if (now_ms() - last_poll >= 100)
		ui_poll();
	return g_quit;
}

static void shorten(char *dst, size_t cap, const char *src)
{
	size_t n = strlen(src);
	if (n < cap) {
		memcpy(dst, src, n + 1);
		return;
	}
	snprintf(dst, cap, "...%s", src + n - (cap - 4));
}

static void print_line(u64 done, int final)
{
	u64 el = now_ms() - p_start;
	double mb = done / 1048576.0;
	double rate = el ? (done / 1048576.0) / (el / 1000.0) : 0.0;
	if (p_total)
		printf("\r %-4s %-30s %7.1f/%-7.1f MB %5.2f MB/s ", p_verb, p_name, mb,
		       p_total / 1048576.0, rate);
	else
		printf("\r %-4s %-30s %7.1f MB %5.2f MB/s         ", p_verb, p_name, mb, rate);
	if (final)
		printf("\n");
	fflush(stdout);
}

void ui_progress_begin(const char *verb, const char *path, u64 total)
{
	p_verb = verb;
	shorten(p_name, sizeof p_name - 9, path);
	p_total = total;
	p_start = p_last = now_ms();
	print_line(0, 0);
}

void ui_progress(u64 done)
{
	u64 t = now_ms();
	if (t - p_last < 500)
		return;
	p_last = t;
	print_line(done, 0);
}

void ui_progress_end(u64 done, int ok)
{
	print_line(done, 0);
	printf(ok ? "OK\n" : "FAILED\n");
}
