/* Built-in web control page + JSON API. Developed by X-F1REBALL-X. */
#ifndef HEARBRIDGE_HTTP_H
#define HEARBRIDGE_HTTP_H

#include "ctl.h"

#define HB_HTTP_PORT 6767   /* 1.4.1: was 8090, which ps5-tailscale also uses (#41) */
#define HB_HTTP_PORTS 6     /* HB_HTTP_PORT .. +5 */
/* Reply buffer of the server: the whole page must fit in it. */
#define HB_HTTP_OUT_MAX 393216
/* Optional: a number (1024-65535) in this file replaces HB_HTTP_PORT. */
#define HB_PORT_PATH "/data/hearbridge/port"

/* Placeholder in the page (index.html) replaced by hb_ctl.token when the
 * page is served; same length as the token. */
#define HB_TOKEN_SLOT "HBTOKENxxxxxxxxxxxxxxxxxxxxxxxxx"

/* Reads (GET): /, /api/status, /api/devices, /api/saved, /api/diag.
 * Everything that changes state must be a POST carrying the page's token
 * in an X-HB-Token header (405 for GET, 403 for a missing/wrong token), so
 * other web pages or LAN devices cannot drive HearBridge blindly. */
/* Pure request handler (host testable): req = raw HTTP request bytes.
 * Writes a complete HTTP response into out; returns its length. */
/* 1 when req is "GET /api/gameicon?id=<title id>" (id copied out). */
int http_gameicon_id(const char *req, int reqlen, char *id, int idmax);

int http_handle(hb_ctl *c, const char *req, int reqlen, char *out, int max);
/* 1 = peer (IPv4, network order) is the console itself: 127.x or one of
 * its own interface addresses own[0..n_own-1]. */
int http_addr_is_console(unsigned peer, const unsigned *own, int n_own);

/* Start the server thread on HB_HTTP_PORT (tries the next few ports if
 * taken). Fills url ("http://ip:port") on success; returns port or 0. */
int  http_start(hb_ctl *c, char *url, int url_max);
void http_stop(void);
/* 1 = /api/hcilog and /api/hci also answer other machines on the LAN
 * (default: the console itself only). */
void http_hci_allow_lan(int on);
/* Base port in use (HB_PORT_PATH or HB_HTTP_PORT) and the port actually bound. */
int  http_base_port(void);
int  http_port(void);

#endif
