#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <stdbool.h>
#include <sys/iosupport.h>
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

/*
 * stdout goes into a ring of lines instead of straight to the console, so the
 * D-pad can scroll back; the console only draws the visible window.
 */
#define LOG_LINES 400
#define LOG_COLS  80
#define MAX_ROWS  40

static char log_buf[LOG_LINES][LOG_COLS + 1];
static int log_head, log_count = 1, log_col;
static int scr_cols = LOG_COLS, scr_rows = 1, scroll;
static char shown[MAX_ROWS][LOG_COLS + 1];
static const devoptab_t *con_out;

static const char *log_line(int i)
{
	return log_buf[(log_head - log_count + 1 + i + LOG_LINES) % LOG_LINES];
}

static void log_newline(void)
{
	log_head = (log_head + 1) % LOG_LINES;
	memset(log_buf[log_head], 0, sizeof log_buf[log_head]);
	if (log_count < LOG_LINES) {
		log_count++;
		if (scroll)
			scroll++;
	}
	log_col = 0;
}

static void con_write(const char *s, int n)
{
	con_out->write_r(_REENT, NULL, s, n);
}

static void log_render(void)
{
	int max = log_count > scr_rows ? log_count - scr_rows + 1 : 0;
	if (scroll > max)
		scroll = max;
	if (scroll < 0)
		scroll = 0;
	int text_rows = scroll ? scr_rows - 1 : scr_rows;
	int first = log_count - scroll - text_rows;
	if (first < 0)
		first = 0;

	char row[LOG_COLS + 1], esc[16];
	for (int r = 0; r < scr_rows; r++) {
		const char *t = "";
		char note[LOG_COLS + 1];
		if (r < text_rows) {
			if (first + r < log_count)
				t = log_line(first + r);
		} else {
			snprintf(note, sizeof note, " --- %d more line%s below: D-pad down ---", scroll,
			         scroll == 1 ? "" : "s");
			t = note;
		}
		snprintf(row, (size_t)scr_cols + 1, "%-*s", scr_cols, t);
		if (!strcmp(row, shown[r]))
			continue;
		memcpy(shown[r], row, sizeof row);
		con_write(esc, snprintf(esc, sizeof esc, "\x1b[%d;1H", r + 1));
		con_write(row, scr_cols);
	}
}

static ssize_t log_write(struct _reent *r, void *fd, const char *ptr, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		char c = ptr[i];
		if (c == '\n') {
			log_newline();
		} else if (c == '\r') {
			log_col = 0;
		} else if ((unsigned char)c >= 32 || c == '\t') {
			char *line = log_buf[log_head];
			if (log_col >= scr_cols) {
				log_newline();
				line = log_buf[log_head];
			}
			line[log_col++] = c == '\t' ? ' ' : c;
		}
	}
	log_render();
	return len;
}

static const devoptab_t dotab_log = {
	.name = "stdout",
	.write_r = log_write,
};

static void log_scroll(int d)
{
	scroll += d;
	log_render();
}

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
	VIDEO_ClearFrameBuffer(rmode, xfb, COLOR_BLACK);
	/* Margins keep the text inside the TV's overscan; CON_Init subtracts the origin
	 * from the size it is given. */
	console_init(xfb, 24, 24, rmode->fbWidth - 24, rmode->xfbHeight - 40,
	             rmode->fbWidth * VI_DISPLAY_PIX_SZ);
	CON_GetMetrics(&scr_cols, &scr_rows);
	if (scr_cols > LOG_COLS)
		scr_cols = LOG_COLS;
	if (scr_rows > MAX_ROWS)
		scr_rows = MAX_ROWS;
	con_out = devoptab_list[STD_OUT];
	devoptab_list[STD_OUT] = &dotab_log;
	devoptab_list[STD_ERR] = &dotab_log;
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

	/* Up/down scroll a line, left/right a page; holding repeats. */
	static int last_dir;
	static u64 next_step;
	u32 wh = WPAD_ButtonsHeld(0);
	u16 ph = PAD_ButtonsHeld(0);
	int page = scr_rows - 2, dir = 0;
	if ((wh & (WPAD_BUTTON_UP | WPAD_CLASSIC_BUTTON_UP)) || (ph & PAD_BUTTON_UP))
		dir = 1;
	else if ((wh & (WPAD_BUTTON_DOWN | WPAD_CLASSIC_BUTTON_DOWN)) || (ph & PAD_BUTTON_DOWN))
		dir = -1;
	else if ((wh & (WPAD_BUTTON_LEFT | WPAD_CLASSIC_BUTTON_LEFT)) || (ph & PAD_BUTTON_LEFT))
		dir = page;
	else if ((wh & (WPAD_BUTTON_RIGHT | WPAD_CLASSIC_BUTTON_RIGHT)) || (ph & PAD_BUTTON_RIGHT))
		dir = -page;
	u64 t = now_ms();
	if (dir && dir != last_dir) {
		log_scroll(dir);
		next_step = t + 400;
	} else if (dir && t >= next_step) {
		log_scroll(dir);
		next_step = t + 60;
	}
	last_dir = dir;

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
