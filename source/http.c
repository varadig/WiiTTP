#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>

#include "common.h"
#include "fsops.h"
#include "http.h"
#include "net.h"
#include "storage.h"
#include "ui.h"
#include "xfer.h"
#include "index_html.h"

#define HDR_MAX       HTTP_HDR_MAX
#define PART_HDR_MAX  8192
#define DRAIN_MAX     (256 * 1024)

typedef struct {
	char method[8];
	char route[64];
	char path[MAX_PATH_LEN];
	char name[256];
	char to[MAX_PATH_LEN];
	int refresh;
	int exists;
	int recursive;
	int has_offset;
	u64 offset;
	long long content_length;
	int chunked;
	int has_range;
	u64 range_start;
	char boundary[72];
	const u8 *body;
	int body_len;
} request_t;

static char g_hdr[HDR_MAX + 1];
static request_t g_req;

/* ---------------------------------------------------------------- parsing */

static int hexval(int c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static void url_decode(char *dst, size_t cap, const char *src, size_t n)
{
	size_t o = 0;
	for (size_t i = 0; i < n && o + 1 < cap; i++) {
		int h, l;
		if (src[i] == '%' && i + 2 < n && (h = hexval(src[i + 1])) >= 0 &&
		    (l = hexval(src[i + 2])) >= 0) {
			dst[o++] = (char)(h * 16 + l);
			i += 2;
		} else {
			dst[o++] = src[i] == '+' ? ' ' : src[i];
		}
	}
	dst[o] = 0;
}

static void parse_query(request_t *r, char *q)
{
	while (q && *q) {
		char *amp = strchr(q, '&');
		size_t n = amp ? (size_t)(amp - q) : strlen(q);
		char *eq = memchr(q, '=', n);
		if (eq) {
			size_t kl = eq - q, vl = n - kl - 1;
			if (kl == 4 && !strncmp(q, "path", 4))
				url_decode(r->path, sizeof r->path, eq + 1, vl);
			else if (kl == 4 && !strncmp(q, "name", 4))
				url_decode(r->name, sizeof r->name, eq + 1, vl);
			else if (kl == 2 && !strncmp(q, "to", 2))
				url_decode(r->to, sizeof r->to, eq + 1, vl);
			else if (kl == 7 && !strncmp(q, "refresh", 7))
				r->refresh = eq[1] == '1';
			else if (kl == 6 && !strncmp(q, "offset", 6)) {
				r->has_offset = 1;
				r->offset = strtoull(eq + 1, NULL, 10);
			} else if (kl == 9 && !strncmp(q, "recursive", 9))
				r->recursive = eq[1] == '1';
			else if (kl == 9 && !strncmp(q, "overwrite", 9))
				r->exists = eq[1] == '1' ? FSOP_OVERWRITE : FSOP_FAIL;
			else if (kl == 6 && !strncmp(q, "exists", 6))
				r->exists = !strncmp(eq + 1, "overwrite", 9) ? FSOP_OVERWRITE :
				            !strncmp(eq + 1, "skip", 4) ? FSOP_SKIP : FSOP_FAIL;
		}
		q = amp ? amp + 1 : NULL;
	}
}

static void parse_header(request_t *r, char *k, char *v)
{
	if (!strcasecmp(k, "Content-Length")) {
		r->content_length = strtoll(v, NULL, 10);
	} else if (!strcasecmp(k, "Transfer-Encoding")) {
		r->chunked = strcasecmp(v, "identity") != 0;
	} else if (!strcasecmp(k, "Range")) {
		if (!strncasecmp(v, "bytes=", 6)) {
			char *e;
			unsigned long long st = strtoull(v + 6, &e, 10);
			if (e != v + 6 && *e == '-') {
				r->has_range = 1;
				r->range_start = st;
			}
		}
	} else if (!strcasecmp(k, "Content-Type")) {
		if (strncasecmp(v, "multipart/form-data", 19))
			return;
		char *b = strstr(v, "boundary=");
		if (!b)
			return;
		b += 9;
		if (*b == '"')
			b++;
		size_t n = strcspn(b, "\";");
		if (n == 0 || n >= sizeof r->boundary)
			return;
		memcpy(r->boundary, b, n);
		r->boundary[n] = 0;
	}
}

/* 0 ok, > 0 HTTP error code to send, < 0 connection dead. */
static int read_request(int s, request_t *r, const char *pre, int prelen)
{
	int len = prelen > HDR_MAX ? HDR_MAX : prelen;
	char *end;

	memset(r, 0, sizeof *r);
	r->content_length = -1;
	memcpy(g_hdr, pre, len);
	g_hdr[len] = 0;
	end = strstr(g_hdr, "\r\n\r\n");

	while (!end) {
		if (len >= HDR_MAX)
			return 431;
		int n = sock_recv(s, g_hdr + len, HDR_MAX - len);
		if (n <= 0)
			return -1;
		len += n;
		g_hdr[len] = 0;
		end = strstr(g_hdr, "\r\n\r\n");
	}
	*end = 0;
	r->body = (const u8 *)end + 4;
	r->body_len = len - (int)((char *)r->body - g_hdr);

	char *line = g_hdr;
	char *eol = strstr(line, "\r\n");
	if (eol)
		*eol = 0;

	char *sp1 = strchr(line, ' ');
	if (!sp1 || sp1 - line >= (int)sizeof r->method)
		return 400;
	memcpy(r->method, line, sp1 - line);
	char *target = sp1 + 1;
	char *sp2 = strchr(target, ' ');
	if (!sp2)
		return 400;
	*sp2 = 0;

	char *q = strchr(target, '?');
	if (q)
		*q++ = 0;
	if (strlen(target) >= sizeof r->route)
		return 404;
	strcpy(r->route, target);
	if (q)
		parse_query(r, q);

	line = eol ? eol + 2 : NULL;
	while (line && *line) {
		eol = strstr(line, "\r\n");
		if (eol)
			*eol = 0;
		char *colon = strchr(line, ':');
		if (colon) {
			*colon = 0;
			char *v = colon + 1;
			while (*v == ' ' || *v == '\t')
				v++;
			parse_header(r, line, v);
		}
		line = eol ? eol + 2 : NULL;
	}
	return 0;
}

/* -------------------------------------------------------------- responses */

static const char *reason(int code)
{
	switch (code) {
	case 200: return "OK";
	case 201: return "Created";
	case 204: return "No Content";
	case 206: return "Partial Content";
	case 400: return "Bad Request";
	case 403: return "Forbidden";
	case 404: return "Not Found";
	case 405: return "Method Not Allowed";
	case 409: return "Conflict";
	case 411: return "Length Required";
	case 413: return "Payload Too Large";
	case 416: return "Range Not Satisfiable";
	case 431: return "Request Header Fields Too Large";
	case 499: return "Client Closed Request";
	case 507: return "Insufficient Storage";
	default:  return "Internal Server Error";
	}
}

static int send_head(int s, int code, const char *ctype, long long clen, const char *extra)
{
	char h[768];
	int n = snprintf(h, sizeof h,
	                 "HTTP/1.1 %d %s\r\n"
	                 "Server: " APP_NAME "/" APP_VERSION "\r\n"
	                 "Connection: close\r\n"
	                 "Cache-Control: no-store\r\n"
	                 "Content-Type: %s\r\n",
	                 code, reason(code), ctype);
	if (clen >= 0)
		n += snprintf(h + n, sizeof h - n, "Content-Length: %lld\r\n", clen);
	if (extra)
		n += snprintf(h + n, sizeof h - n, "%s", extra);
	n += snprintf(h + n, sizeof h - n, "\r\n");
	if (n >= (int)sizeof h)
		return -1;
	return sock_send_all(s, h, n);
}

static void send_json(int s, int code, const char *body)
{
	if (send_head(s, code, "application/json", strlen(body), NULL) == 0)
		sock_send_all(s, body, strlen(body));
}

static void send_error(int s, int code, const char *msg)
{
	char b[256];
	snprintf(b, sizeof b, "{\"ok\":false,\"error\":\"%s\"}", msg);
	send_json(s, code, b);
}

static const char *errno_msg(int err, int *code)
{
	switch (err) {
	case ENOENT:       *code = 404; return "not found";
	case EACCES:       *code = 403; return "path not allowed";
	case ENOTEMPTY:    *code = 409; return "directory not empty";
	case EEXIST:       *code = 409; return "already exists";
	case ENOSPC:       *code = 507; return "disk full";
	case EISDIR:       *code = 409; return "target is a directory";
	case EINVAL:       *code = 400; return "cannot copy or move a folder into itself";
	case EFBIG:        *code = 413; return "file too large for FAT32 (4 GB limit)";
	case ENAMETOOLONG: *code = 400; return "path too long";
	case ELOOP:        *code = 400; return "folders nested too deep";
	case ENOMEM:       *code = 500; return "out of memory";
	case ECANCELED:    *code = 499; return "cancelled";
	default:           *code = 500; return "I/O error";
	}
}

static void send_errno(int s, int err)
{
	int code;
	const char *m = errno_msg(err, &code);
	send_error(s, code, m);
}

/* Close-delimited JSON writer: lists of any length go out in small sends. */
typedef struct {
	int s, len, err;
	char buf[2048];
} jw_t;
static jw_t g_jw;

/* Chunked encoding: IOS resets connections on close, and Windows then discards
 * unread data, so a close-delimited body is not reliable. */
static void jw_flush(jw_t *w)
{
	char h[12];
	if (w->len && !w->err) {
		int n = snprintf(h, sizeof h, "%x\r\n", w->len);
		if (sock_send_all(w->s, h, n) < 0 || sock_send_all(w->s, w->buf, w->len) < 0 ||
		    sock_send_all(w->s, "\r\n", 2) < 0)
			w->err = 1;
	}
	w->len = 0;
}

static void jw_end(jw_t *w)
{
	jw_flush(w);
	if (!w->err && sock_send_all(w->s, "0\r\n\r\n", 5) < 0)
		w->err = 1;
}

#define CHUNKED_HDR "Transfer-Encoding: chunked\r\n"

static void jw_ch(jw_t *w, char c)
{
	if (w->len == (int)sizeof w->buf)
		jw_flush(w);
	w->buf[w->len++] = c;
}

static void jw_raw(jw_t *w, const char *t)
{
	while (*t)
		jw_ch(w, *t++);
}

static void jw_str(jw_t *w, const char *t)
{
	static const char hex[] = "0123456789abcdef";
	jw_ch(w, '"');
	for (; *t; t++) {
		unsigned char c = *t;
		if (c == '"' || c == '\\') {
			jw_ch(w, '\\');
			jw_ch(w, c);
		} else if (c < 0x20) {
			jw_raw(w, "\\u00");
			jw_ch(w, hex[c >> 4]);
			jw_ch(w, hex[c & 15]);
		} else {
			jw_ch(w, c);
		}
	}
	jw_ch(w, '"');
}

static void jw_num(jw_t *w, u64 v)
{
	char t[24];
	snprintf(t, sizeof t, "%llu", (unsigned long long)v);
	jw_raw(w, t);
}

/* ----------------------------------------------------------------- routes */

static void route_index(int s)
{
	if (send_head(s, 200, "text/html; charset=utf-8", index_html_size, NULL) == 0)
		sock_send_all(s, index_html, index_html_size);
}

static void route_info(int s, request_t *r)
{
	jw_t *w = &g_jw;
	if (r->refresh)
		storage_refresh();
	if (send_head(s, 200, "application/json", -1, CHUNKED_HDR) < 0)
		return;
	memset(w, 0, sizeof *w);
	w->s = s;
	jw_raw(w, "{\"ok\":true,\"version\":\"" APP_VERSION "\",\"features\":[\"resume\",\"discovery\",\"restart\"],\"self\":");
	jw_str(w, g_self);
	jw_raw(w, ",\"drives\":[");
	for (int i = 0; i < storage_count(); i++) {
		const drive_t *d = storage_get(i);
		if (i)
			jw_ch(w, ',');
		jw_raw(w, "{\"name\":");
		jw_str(w, d->name);
		jw_raw(w, ",\"root\":");
		jw_str(w, d->root);
		jw_raw(w, ",\"fs\":");
		jw_str(w, d->fs);
		jw_raw(w, d->mounted ? ",\"mounted\":true,\"total\":" : ",\"mounted\":false,\"total\":");
		jw_num(w, d->total);
		jw_raw(w, ",\"free\":");
		jw_num(w, d->free);
		jw_ch(w, '}');
	}
	jw_raw(w, "]}");
	jw_end(w);
}

static void route_list(int s, request_t *r)
{
	static char dir[MAX_PATH_LEN], full[MAX_PATH_LEN];
	jw_t *w = &g_jw;

	if (storage_check_path(r->path) < 0) {
		send_error(s, 403, "path not allowed");
		return;
	}
	size_t dl = snprintf(dir, sizeof dir, "%s", r->path);
	if (dir[dl - 1] != '/') {
		dir[dl++] = '/';
		dir[dl] = 0;
	}

	DIR *d = opendir(dir);
	if (!d && errno != ENOENT && storage_recover(dir))
		d = opendir(dir);
	if (!d) {
		send_error(s, 404, "cannot open directory");
		return;
	}
	if (send_head(s, 200, "application/json", -1, CHUNKED_HDR) < 0) {
		closedir(d);
		return;
	}

	memset(w, 0, sizeof *w);
	w->s = s;
	jw_raw(w, "{\"ok\":true,\"path\":");
	jw_str(w, dir);
	jw_raw(w, ",\"entries\":[");

	struct dirent *e;
	struct stat st;
	int count = 0;
	while (!w->err && (e = readdir(d)) != NULL) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		int isdir = 0;
		u64 size = 0;
		long long mtime = 0;
		if (snprintf(full, sizeof full, "%s%s", dir, e->d_name) < (int)sizeof full &&
		    stat(full, &st) == 0) {
			isdir = S_ISDIR(st.st_mode);
			size = isdir ? 0 : st_size64(&st);
			mtime = (long long)st.st_mtime;
		}
		if (count++)
			jw_ch(w, ',');
		jw_raw(w, "{\"name\":");
		jw_str(w, e->d_name);
		jw_raw(w, isdir ? ",\"dir\":true,\"size\":" : ",\"dir\":false,\"size\":");
		jw_num(w, size);
		if (mtime > 0) {
			jw_raw(w, ",\"mtime\":");
			jw_num(w, (u64)mtime);
		}
		jw_ch(w, '}');
		if ((count & 31) == 0 && ui_should_abort())
			break;
	}
	closedir(d);
	jw_raw(w, "]}");
	jw_end(w);
}

static const char *base_name(const char *p)
{
	const char *b = p;
	for (; *p; p++)
		if (*p == '/' || *p == '\\' || *p == ':')
			b = p + 1;
	return b;
}

static void route_download(int s, request_t *r)
{
	if (storage_check_path(r->path) < 0) {
		send_error(s, 403, "path not allowed");
		return;
	}
	int fd = open(r->path, O_RDONLY);
	if (fd < 0) {
		send_error(s, 404, "not found");
		return;
	}
	struct stat st;
	if (fstat(fd, &st) != 0 || S_ISDIR(st.st_mode)) {
		close(fd);
		send_error(s, 400, "not a file");
		return;
	}
	u64 size = st_size64(&st), start = 0;
	int code = 200;
	char extra[384], fname[128];

	snprintf(fname, sizeof fname, "%s", base_name(r->path));
	for (char *c = fname; *c; c++)
		if (*c == '"' || (unsigned char)*c < 0x20)
			*c = '_';

	int n = snprintf(extra, sizeof extra,
	                 "Accept-Ranges: bytes\r\n"
	                 "Content-Disposition: attachment; filename=\"%s\"\r\n", fname);

	if (r->has_range && size > 0) {
		if (r->range_start >= size || fd_seek64(fd, r->range_start) < 0) {
			close(fd);
			snprintf(extra, sizeof extra, "Content-Range: bytes */%llu\r\n",
			         (unsigned long long)size);
			send_head(s, 416, "application/json", 0, extra);
			return;
		}
		start = r->range_start;
		code = 206;
		snprintf(extra + n, sizeof extra - n, "Content-Range: bytes %llu-%llu/%llu\r\n",
		         (unsigned long long)start, (unsigned long long)(size - 1),
		         (unsigned long long)size);
	}

	if (send_head(s, code, "application/octet-stream", (long long)(size - start), extra) == 0)
		xfer_fd_to_sock(fd, s, size - start, r->path, NULL);
	close(fd);
}

/* Resolves the final file name: `path` itself, or `path` + `name` when path is a directory. */
static int build_target(const char *path, const char *name, char *out)
{
	size_t pl = strlen(path);
	if (pl == 0)
		return -1;
	if (path[pl - 1] == '/') {
		if (!name || !*name || strpbrk(name, "/\\:") || !strcmp(name, ".") || !strcmp(name, ".."))
			return -1;
		if (snprintf(out, MAX_PATH_LEN, "%s%s", path, name) >= MAX_PATH_LEN)
			return -1;
	} else if (snprintf(out, MAX_PATH_LEN, "%s", path) >= MAX_PATH_LEN) {
		return -1;
	}
	return (storage_check_path(out) >= 0 && !storage_is_root(out)) ? 0 : -1;
}

static int mem_find(const u8 *h, int hl, const char *n, int nl, int from)
{
	for (int i = from; i + nl <= hl; i++) {
		const u8 *p = memchr(h + i, n[0], hl - nl + 1 - i);
		if (!p)
			return -1;
		i = p - h;
		if (!memcmp(p, n, nl))
			return i;
	}
	return -1;
}

/*
 * Streams the first file part of a multipart/form-data body to disk.
 * The buffer always keeps the last (delimiter length - 1) bytes unwritten so a
 * boundary split across two recv() calls is still found.
 * Returns 0, or an HTTP error code; *remaining is what is still unread on the socket.
 */
static int upload_multipart(int s, request_t *r, char *target, char *tmp,
                            long long *remaining, u64 *written)
{
	u8 *buf = xfer_buffer();
	int len = r->body_len, he, n;
	long long rem = r->content_length;

	if (len > rem)
		len = (int)rem;
	memcpy(buf, r->body, len);
	rem -= len;

	while ((he = mem_find(buf, len, "\r\n\r\n", 4, 0)) < 0) {
		if (len >= PART_HDR_MAX || rem <= 0) {
			*remaining = rem;
			return 400;
		}
		n = sock_recv(s, buf + len, (int)(rem < PART_HDR_MAX - len ? rem : PART_HDR_MAX - len));
		if (n <= 0) {
			*remaining = 0;
			return -1;
		}
		len += n;
		rem -= n;
	}
	buf[he] = 0;

	char fname[256] = {0};
	char *fn = strstr((char *)buf, "filename=\"");
	if (fn) {
		fn += 10;
		char *qe = strchr(fn, '"');
		if (qe) {
			size_t fl = qe - fn;
			if (fl >= sizeof fname)
				fl = sizeof fname - 1;
			memcpy(fname, fn, fl);
		}
	}
	const char *name = r->name[0] ? r->name : base_name(fname);
	if (build_target(r->path, name, target) < 0) {
		*remaining = rem;
		return 403;
	}
	snprintf(tmp, MAX_PATH_LEN, "%s.part", target);

	int consumed = he + 4;
	memmove(buf, buf + consumed, len - consumed);
	len -= consumed;

	char delim[80];
	int dl = snprintf(delim, sizeof delim, "\r\n--%s", r->boundary);

	int fd = storage_open_write(tmp);
	if (fd < 0) {
		*remaining = rem;
		return 500;
	}

	int rc = 0, scanned = 0;
	u64 total_in = r->content_length - rem;
	ui_progress_begin("UP", target, r->content_length);
	for (;;) {
		int at = mem_find(buf, len, delim, dl, scanned);
		if (at >= 0) {
			if (write_all(fd, buf, at) < 0)
				rc = 507;
			else
				*written += at;
			break;
		}
		scanned = len > dl ? len - dl + 1 : 0;
		if (rem <= 0) {
			rc = 400;
			break;
		}
		if (len > DISK_BUF - NET_CHUNK) {
			int keep = dl - 1, out = len - keep;
			if (write_all(fd, buf, out) < 0) {
				rc = 507;
				break;
			}
			*written += out;
			memmove(buf, buf + out, keep);
			len = keep;
			scanned = 0;
			ui_progress(total_in);
		}
		n = sock_recv(s, buf + len, (int)(rem < NET_CHUNK ? rem : NET_CHUNK));
		if (n <= 0) {
			rc = -1;
			rem = 0;
			break;
		}
		len += n;
		rem -= n;
		total_in += n;
	}
	close(fd);
	ui_progress_end(total_in, rc == 0);

	/* the closing "--boundary--\r\n" (and any further parts) are discarded */
	while (rc == 0 && rem > 0) {
		n = sock_recv(s, buf, (int)(rem < NET_CHUNK ? rem : NET_CHUNK));
		if (n <= 0)
			break;
		rem -= n;
	}
	*remaining = rem;
	return rc;
}

static void route_upload(int s, request_t *r)
{
	static char target[MAX_PATH_LEN], tmp[MAX_PATH_LEN];
	long long remaining;
	u64 written = 0;
	int rc;

	tmp[0] = 0;

	if (r->chunked || r->content_length < 0) {
		send_error(s, 411, "Content-Length required (chunked uploads are not supported)");
		sock_drain(s, DRAIN_MAX);
		return;
	}

	if (r->boundary[0]) {
		rc = upload_multipart(s, r, target, tmp, &remaining, &written);
	} else {
		remaining = r->content_length;
		if (build_target(r->path, r->name, target) < 0) {
			rc = 403;
		} else {
			snprintf(tmp, sizeof tmp, "%s.part", target);
			int fd;
			if (r->has_offset && r->offset > 0) {
				/* Resume: append to the .part a dropped connection left behind. */
				struct stat st;
				u64 have = stat(tmp, &st) == 0 ? st_size64(&st) : 0;
				if (have != r->offset) {
					char b[96];
					snprintf(b, sizeof b, "{\"ok\":false,\"error\":\"offset mismatch\",\"part\":%llu}",
					         (unsigned long long)have);
					send_json(s, 409, b);
					sock_drain(s, DRAIN_MAX);
					return;
				}
				fd = open(tmp, O_WRONLY | O_APPEND);
			} else {
				fd = storage_open_write(tmp);
			}
			if (fd < 0) {
				rc = 500;
			} else {
				int x = xfer_sock_to_fd(s, fd, r->content_length, r->body, r->body_len,
				                        target, &written);
				close(fd);
				rc = x == XFER_OK ? 0 : x == XFER_EDISK ? 507 : -1;
				remaining = x == XFER_EDISK ? r->content_length - (long long)written : 0;
				if (r->has_offset)
					written += r->offset;
			}
		}
	}

	if (rc == 507)
		storage_recover(target);
	/* A dropped connection keeps the .part so the client can resume with offset=. */
	if (rc != 0 && tmp[0] && !(rc == -1 && !r->boundary[0]))
		unlink(tmp);

	if (rc == 0) {
		int c = storage_commit(tmp, target);
		if (c < 0) {
			unlink(tmp);
			send_errno(s, -c);
			return;
		}
		char b[MAX_PATH_LEN + 96];
		snprintf(b, sizeof b, "{\"ok\":true,\"size\":%llu}", (unsigned long long)written);
		send_json(s, 201, b);
		return;
	}
	if (rc < 0)
		return;
	send_error(s, rc, rc == 403 ? "invalid target path" : rc == 507 ? "write failed (disk full?)" :
	                  rc == 400 ? "malformed upload" : "cannot create file");
	if (remaining > 0)
		sock_drain(s, DRAIN_MAX);
}

static void route_delete(int s, request_t *r)
{
	int rc = r->recursive ? fsop_delete_tree(r->path) : storage_delete(r->path);
	if (rc < 0) {
		send_errno(s, -rc);
		return;
	}
	printf(" DEL  %s\n", r->path);
	send_json(s, 200, "{\"ok\":true}");
}

static void route_mkdir(int s, request_t *r)
{
	int rc = storage_mkdir(r->path);
	if (rc < 0) {
		send_errno(s, -rc);
		return;
	}
	send_json(s, 201, "{\"ok\":true}");
}

static int check_pair(int s, request_t *r)
{
	if (storage_check_path(r->path) < 0 || storage_check_path(r->to) < 0 ||
	    storage_is_root(r->path) || storage_is_root(r->to)) {
		send_error(s, 403, "path not allowed");
		return -1;
	}
	return 0;
}

static void route_rename(int s, request_t *r)
{
	if (check_pair(s, r) < 0)
		return;
	if (storage_check_path(r->path) != storage_check_path(r->to)) {
		send_error(s, 400, "rename works within one drive; use move");
		return;
	}
	int rc = fsop_rename(r->path, r->to, r->exists == FSOP_OVERWRITE);
	if (rc < 0) {
		send_errno(s, -rc);
		return;
	}
	printf(" REN  %s\n", r->to);
	send_json(s, 200, "{\"ok\":true}");
}

static void jw_stats(jw_t *w, const fsop_stats_t *st)
{
	jw_raw(w, ",\"files\":");
	jw_num(w, st->files);
	jw_raw(w, ",\"skipped\":");
	jw_num(w, st->skipped);
	jw_raw(w, ",\"done\":");
	jw_num(w, st->done);
	jw_raw(w, ",\"total\":");
	jw_num(w, st->total);
}

static int copy_progress(const char *file, const fsop_stats_t *st, void *ctx)
{
	jw_t *w = ctx;
	jw_raw(w, "{\"file\":");
	jw_str(w, file);
	jw_stats(w, st);
	jw_raw(w, "}\n");
	jw_flush(w);
	return w->err;
}

/* The reply is NDJSON: progress lines while the work runs, then one line with "ok". */
static void route_copy(int s, request_t *r, int move)
{
	struct stat st;
	fsop_stats_t stats;
	jw_t *w = &g_jw;

	if (check_pair(s, r) < 0)
		return;
	if (stat(r->path, &st) != 0) {
		send_error(s, 404, "not found");
		return;
	}
	if (r->exists == FSOP_FAIL && stat(r->to, &st) == 0) {
		send_error(s, 409, "already exists");
		return;
	}
	if (send_head(s, 200, "application/x-ndjson", -1, CHUNKED_HDR) < 0)
		return;
	memset(w, 0, sizeof *w);
	w->s = s;

	int rc = fsop_copy(r->path, r->to, move, r->exists, copy_progress, w, &stats);
	if (w->err) {
		printf(" %s cancelled by client\n", move ? "MOVE" : "COPY");
		return;
	}
	if (rc < 0) {
		int code;
		jw_raw(w, "{\"ok\":false,\"error\":");
		jw_str(w, errno_msg(-rc, &code));
	} else {
		jw_raw(w, "{\"ok\":true");
	}
	jw_stats(w, &stats);
	jw_raw(w, "}\n");
	jw_end(w);
}

void http_handle(int s, const char *peer, const char *pre, int prelen)
{
	request_t *r = &g_req;
	int rc = read_request(s, r, pre, prelen);
	if (rc < 0)
		return;
	if (rc > 0) {
		send_error(s, rc, reason(rc));
		return;
	}

	const char *m = r->method, *p = r->route;
	printf(" %-6s %s %.48s\n", m, p, r->path);
	int get = !strcmp(m, "GET"), post = !strcmp(m, "POST");

	if (get && (!strcmp(p, "/") || !strcmp(p, "/index.html")))
		route_index(s);
	else if (get && !strcmp(p, "/info"))
		route_info(s, r);
	else if (get && !strcmp(p, "/list"))
		route_list(s, r);
	else if (get && !strcmp(p, "/download"))
		route_download(s, r);
	else if ((post || !strcmp(m, "PUT")) && !strcmp(p, "/upload"))
		route_upload(s, r);
	else if ((post || !strcmp(m, "DELETE")) && !strcmp(p, "/delete"))
		route_delete(s, r);
	else if (post && !strcmp(p, "/mkdir"))
		route_mkdir(s, r);
	else if (post && !strcmp(p, "/rename"))
		route_rename(s, r);
	else if (post && !strcmp(p, "/copy"))
		route_copy(s, r, 0);
	else if (post && !strcmp(p, "/move"))
		route_copy(s, r, 1);
	else if (!strcmp(p, "/favicon.ico"))
		send_head(s, 204, "image/x-icon", 0, NULL);
	else
		send_error(s, 404, "no such endpoint");
}
