#ifndef WIITTP_FSOPS_H
#define WIITTP_FSOPS_H

#include <errno.h>
#include <gccore.h>

#ifndef ECANCELED
#define ECANCELED 140
#endif

/* What to do when a target file already exists. */
#define FSOP_FAIL      0
#define FSOP_OVERWRITE 1
#define FSOP_SKIP      2

typedef struct {
	u32 files;
	u32 skipped;
	u64 done;
	u64 total;
} fsop_stats_t;

/* Called at most ~4 times a second during copy/move. Non-zero return cancels the operation. */
typedef int (*fsop_progress_fn)(const char *file, const fsop_stats_t *st, void *ctx);

/* All return 0 or -errno. Paths must already have passed storage_check_path. */
int fsop_rename(const char *src, const char *dst, int overwrite);
/* Recursive copy (move = copy then remove the source; a plain rename when both are on one drive). */
int fsop_copy(const char *src, const char *dst, int move, int exists,
              fsop_progress_fn cb, void *ctx, fsop_stats_t *st);
int fsop_delete_tree(const char *path);

#endif
