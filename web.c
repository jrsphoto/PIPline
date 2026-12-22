/* web.c - see web.h */
#include "web.h"

#include <libsoup/soup.h>
#include <string.h>

#define AGENT "PIPLine"
#define CHUNK 65536

G_DEFINE_QUARK(web-error-quark, web_error)

#define FAIL(error, ...) g_set_error(error, WEB_ERROR, WEB_FAILED, __VA_ARGS__)

static SoupSession *session;
static GCancellable *stop;

void web_item_free(WebItem *w)
{
    if (w) {
        g_free(w->name);
        g_free(w->url);
    }
    g_free(w);
}

/* --- addresses ----------------------------------------------------------- */

gboolean web_is_url(const char *text)
{
    return text && (g_str_has_prefix(text, "http://") || g_str_has_prefix(text, "https://"));
}

/*
 * What someone types in the box. A bare host gets https, because a mirror that
 * only speaks plain http is rare now and the wrong guess is easy to correct.
 */
char *web_tidy(const char *text)
{
    char *s = g_strstrip(g_strdup(text));
    if (web_is_url(s))
        return s;
    char *out = g_strconcat("https://", s, NULL);
    g_free(s);
    return out;
}

/* The last part of the path, undone, for use as a file name. */
char *web_name(const char *url)
{
    GUri *u = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
    if (!u)
        return NULL;
    char **parts = g_strsplit(g_uri_get_path(u), "/", -1);
    char *last = NULL;
    for (char **p = parts; *p; p++)
        if (**p)
            last = *p;
    char *name = last ? g_uri_unescape_string(last, NULL) : NULL;
    g_strfreev(parts);
    g_uri_unref(u);
    /* A name is one path part. Anything with a separator left in it is refused. */
    if (name && (strchr(name, '/') || !strcmp(name, "..") || !strcmp(name, ".")))
        g_clear_pointer(&name, g_free);
    return name;
}

char *web_parent(const char *url)
{
    GUri *u = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
    if (!u)
        return NULL;
    char *path = g_strdup(g_uri_get_path(u));
    /* Whether it names a folder or a file, step back to the slash before it. */
    gsize n = strlen(path);
    if (n && path[n - 1] == '/')
        path[--n] = 0;
    char *cut = strrchr(path, '/');
    char *out = NULL;
    if (cut) {
        cut[1] = 0;
        GUri *parent = g_uri_build(G_URI_FLAGS_NONE, g_uri_get_scheme(u), NULL, g_uri_get_host(u),
                                   g_uri_get_port(u), path, NULL, NULL);
        out = g_uri_to_string(parent);
        g_uri_unref(parent);
    }
    g_free(path);
    g_uri_unref(u);
    return out;
}

/* Is want inside, or the same as, the folder at base? */
static gboolean inside(GUri *base, GUri *want)
{
    if (g_strcmp0(g_uri_get_scheme(base), g_uri_get_scheme(want)) ||
        g_strcmp0(g_uri_get_host(base), g_uri_get_host(want)) ||
        g_uri_get_port(base) != g_uri_get_port(want))
        return FALSE;
    const char *a = g_uri_get_path(base), *b = g_uri_get_path(want);
    /* The base is a folder, so compare against it with a trailing slash. */
    char *dir = g_str_has_suffix(a, "/") ? g_strdup(a) : g_strconcat(a, "/", NULL);
    gboolean under = g_str_has_prefix(b, dir) && strlen(b) > strlen(dir);
    g_free(dir);
    return under;
}

/*
 * Pull the file links out of an index page.
 *
 * Only links that lead further into the same folder are kept. That is what
 * leaves out the parent link, the column sorting links an Apache index adds
 * (they carry a query), and anything pointing at another site.
 */
GPtrArray *web_parse_links(const char *base, const char *html)
{
    GPtrArray *items = g_ptr_array_new_with_free_func((GDestroyNotify)web_item_free);
    GUri *from = g_uri_parse(base, G_URI_FLAGS_NONE, NULL);
    if (!from)
        return items;
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GRegex *re = g_regex_new("<a\\s[^>]*?href\\s*=\\s*[\"']([^\"'#]+)[\"']",
                             G_REGEX_CASELESS | G_REGEX_DOTALL, 0, NULL);
    GMatchInfo *m;
    g_regex_match(re, html, 0, &m);
    for (; g_match_info_matches(m); g_match_info_next(m, NULL)) {
        char *href = g_match_info_fetch(m, 1);
        char *full = g_uri_resolve_relative(base, href, G_URI_FLAGS_NONE, NULL);
        GUri *to = full ? g_uri_parse(full, G_URI_FLAGS_NONE, NULL) : NULL;
        /* A query means it is a view of this folder, not a thing in it. */
        if (to && !g_uri_get_query(to) && inside(from, to)) {
            char *name = web_name(full);
            if (name && g_hash_table_add(seen, g_strdup(full))) {
                WebItem *w = g_new0(WebItem, 1);
                w->folder = g_str_has_suffix(g_uri_get_path(to), "/");
                w->name = name;
                w->url = g_strdup(full);
                g_ptr_array_add(items, w);
                name = NULL;
            }
            g_free(name);
        }
        g_clear_pointer(&to, g_uri_unref);
        g_free(full);
        g_free(href);
    }
    g_match_info_free(m);
    g_regex_unref(re);
    g_hash_table_unref(seen);
    g_uri_unref(from);
    return items;
}

/* --- fetching ------------------------------------------------------------ */

void web_start(void)
{
    if (!session)
        session = soup_session_new_with_options("user-agent", AGENT "/1.0 ", NULL);
    if (!stop)
        stop = g_cancellable_new();
}

void web_stop(void)
{
    web_cancel();
    g_clear_object(&stop);
    g_clear_object(&session);
}

void web_cancel(void)
{
    if (stop && !g_cancellable_is_cancelled(stop))
        g_cancellable_cancel(stop);
}

/* A cancelled GCancellable stays cancelled, so each job gets a fresh one. */
static GCancellable *fresh(void)
{
    if (g_cancellable_is_cancelled(stop)) {
        g_object_unref(stop);
        stop = g_cancellable_new();
    }
    return stop;
}

typedef struct {
    char *url;
    WebDone done;
    WebProgress progress;
    gpointer user;
    SoupMessage *msg;           /* kept for the length it reports */
    GOutputStream *out;
    GInputStream *in;
    gsize got, total;
    guint8 buf[CHUNK];
} Work;

static void work_finish(Work *w, GPtrArray *items, GBytes *data, GError *error)
{
    w->done(items, data, error, w->user);
    g_clear_pointer(&items, g_ptr_array_unref);
    g_clear_pointer(&data, g_bytes_unref);
    g_clear_error(&error);
    g_clear_object(&w->in);
    g_clear_object(&w->out);
    g_clear_object(&w->msg);
    g_free(w->url);
    g_free(w);
}

/* Turn whatever went wrong into something worth reading. */
static GError *plain(const char *url, GError *e)
{
    if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return e;
    GError *out = NULL;
    FAIL(&out, "Cannot read %s: %s", url, e->message);
    g_error_free(e);
    return out;
}

static void listed(GObject *source, GAsyncResult *result, gpointer user)
{
    Work *w = user;
    GError *e = NULL;
    GBytes *body = soup_session_send_and_read_finish(SOUP_SESSION(source), result, &e);
    if (!body) {
        work_finish(w, NULL, NULL, plain(w->url, e));
        return;
    }
    gsize n;
    const char *p = g_bytes_get_data(body, &n);
    char *html = g_strndup(p, n);
    g_bytes_unref(body);
    GPtrArray *items = web_parse_links(w->url, html);
    g_free(html);
    if (!items->len) {
        g_ptr_array_unref(items);
        FAIL(&e, "Nothing that looks like a list of files is on %s. It may be a page that "
                 "builds its list as you look at it, which cannot be read here.", w->url);
        work_finish(w, NULL, NULL, e);
        return;
    }
    work_finish(w, items, NULL, NULL);
}

void web_list(const char *url, WebDone done, gpointer user)
{
    web_start();
    Work *w = g_new0(Work, 1);
    w->url = g_strdup(url);
    w->done = done;
    w->user = user;
    SoupMessage *m = soup_message_new(SOUP_METHOD_GET, url);
    if (!m) {
        GError *e = NULL;
        FAIL(&e, "%s is not an address that can be read.", url);
        work_finish(w, NULL, NULL, e);
        return;
    }
    soup_session_send_and_read_async(session, m, G_PRIORITY_DEFAULT, fresh(), listed, w);
    g_object_unref(m);
}

static void read_some(Work *w);

static void wrote(GObject *source, GAsyncResult *result, gpointer user)
{
    Work *w = user;
    GError *e = NULL;
    if (g_output_stream_write_all_finish(G_OUTPUT_STREAM(source), result, NULL, &e)) {
        read_some(w);
        return;
    }
    work_finish(w, NULL, NULL, plain(w->url, e));
}

static void got_some(GObject *source, GAsyncResult *result, gpointer user)
{
    Work *w = user;
    GError *e = NULL;
    gssize n = g_input_stream_read_finish(G_INPUT_STREAM(source), result, &e);
    if (n < 0) {
        work_finish(w, NULL, NULL, plain(w->url, e));
        return;
    }
    if (n == 0) {
        /* All of it. The bytes are in the file the caller gave us. */
        if (!g_output_stream_close(w->out, NULL, &e))
            work_finish(w, NULL, NULL, plain(w->url, e));
        else
            work_finish(w, NULL, NULL, NULL);
        return;
    }
    w->got += n;
    if (w->got > WEB_MAX) {
        FAIL(&e, "%s is larger than %u MB, which is more than CP/M holds in one file.",
             w->url, WEB_MAX >> 20);
        work_finish(w, NULL, NULL, e);
        return;
    }
    if (w->progress)
        w->progress(w->got, w->total, w->user);
    g_output_stream_write_all_async(w->out, w->buf, n, G_PRIORITY_DEFAULT, fresh(), wrote, w);
}

static void read_some(Work *w)
{
    g_input_stream_read_async(w->in, w->buf, sizeof w->buf, G_PRIORITY_DEFAULT, fresh(),
                              got_some, w);
}

static void fetched(GObject *source, GAsyncResult *result, gpointer user)
{
    Work *w = user;
    GError *e = NULL;
    GInputStream *in = soup_session_send_finish(SOUP_SESSION(source), result, &e);
    if (!in) {
        work_finish(w, NULL, NULL, plain(w->url, e));
        return;
    }
    w->in = in;
    /* The server usually says how big it is, which makes the bar mean something. */
    if (!w->total && w->msg) {
        goffset len = soup_message_headers_get_content_length(
            soup_message_get_response_headers(w->msg));
        if (len > 0)
            w->total = len;
    }
    read_some(w);
}

/*
 * Fetch one file into the stream the caller set up, a chunk at a time, so that
 * a big file never has to sit in memory and progress can be shown.
 */
void web_fetch_to(const char *url, GOutputStream *out, gsize expect, WebProgress progress,
                  WebDone done, gpointer user)
{
    web_start();
    Work *w = g_new0(Work, 1);
    w->url = g_strdup(url);
    w->done = done;
    w->progress = progress;
    w->user = user;
    w->out = g_object_ref(out);
    w->total = expect;
    SoupMessage *m = soup_message_new(SOUP_METHOD_GET, url);
    if (!m) {
        GError *e = NULL;
        FAIL(&e, "%s is not an address that can be read.", url);
        work_finish(w, NULL, NULL, e);
        return;
    }
    w->msg = m;                 /* kept, not unreffed, until the work is finished */
    soup_session_send_async(session, m, G_PRIORITY_DEFAULT, fresh(), fetched, w);
}
