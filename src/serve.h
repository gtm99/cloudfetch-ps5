#ifndef CF_SERVE_H
#define CF_SERVE_H

#include "common.h"
#include "httpd.h"
#include "resolve.h"

/* Things the PS5's own installer may fetch from us over 127.0.0.1:
 *   /srv/<token>/<name>    a downloaded local file (Range supported)
 *   /proxy/<token>/<name>  a remote file streamed through us (install straight from the URL)
 * Tokens are random and only answered for loopback clients. */

int serve_register_file(const char *path, char *url_out, size_t cap);
int serve_register_proxy(const resolved_t *r, char *url_out, size_t cap);
void serve_forget(const char *url);
/* Returns 1 if the request was a /srv/ or /proxy/ request (and was answered). */
int serve_handle(http_req_t *req);
void serve_set_port(int port);

#endif
