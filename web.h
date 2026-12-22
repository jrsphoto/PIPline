/*
 * web.h - read a web page listing of files, and fetch one.
 *
 * Nothing here knows about the window or the serial port. It is for the sort of
 * plain index page that software mirrors put up, where every file in a folder
 * is an ordinary link. A page that builds its list with JavaScript has no links
 * to find, and nothing can be done about that.
 */
#ifndef WEB_H
#define WEB_H

#include <gio/gio.h>

#define WEB_ERROR (web_error_quark())
GQuark web_error_quark(void);
enum { WEB_FAILED };

/* CP/M holds at most 8 MB in one file. Anything larger is a wrong turn. */
#define WEB_MAX (8u << 20)

typedef struct {
    char *name;                 /* what to show, with %20 and friends undone */
    char *url;                  /* where it is, made absolute */
    gboolean folder;
} WebItem;

void web_item_free(WebItem *w);

/* Text and addresses. These need no network. */
gboolean web_is_url(const char *text);
char *web_tidy(const char *text);               /* adds https:// if it is missing */
char *web_name(const char *url);                /* the last part, for a file name */
char *web_parent(const char *url);              /* one folder up, or NULL at the top */
GPtrArray *web_parse_links(const char *base, const char *html);

/* Fetching. Both call done in the main loop when they finish. */
typedef void (*WebDone)(GPtrArray *items, GBytes *data, GError *error, gpointer user);
typedef void (*WebProgress)(gsize done, gsize total, gpointer user);

void web_start(void);
void web_stop(void);
void web_cancel(void);                          /* stops whatever is in flight */
void web_list(const char *url, WebDone done, gpointer user);
/* The bytes go into out, so a big file never sits in memory. */
void web_fetch_to(const char *url, GOutputStream *out, gsize expect, WebProgress progress,
                  WebDone done, gpointer user);

#endif
