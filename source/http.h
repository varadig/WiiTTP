#ifndef WIITTP_HTTP_H
#define WIITTP_HTTP_H

/* Serves exactly one request on `s` (Connection: close). Caller closes the socket. */
void http_handle(int s, const char *peer, const char *pre, int prelen);

#endif
