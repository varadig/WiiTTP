#ifndef WIITTP_UI_H
#define WIITTP_UI_H

#include <gccore.h>

#define UI_HOME 0x1
#define UI_A    0x2

void ui_init(void);
u64  now_ms(void);

/* Scans Wii Remote / GameCube pad / Reset button. Sets g_quit on HOME/START/Reset. */
u32  ui_poll(void);
/* Cheap: rescans input at most every 100 ms. Returns non-zero if the user wants out. */
int  ui_should_abort(void);

void ui_progress_begin(const char *verb, const char *path, u64 total);
void ui_progress(u64 done);
void ui_progress_end(u64 done, int ok);

#endif
