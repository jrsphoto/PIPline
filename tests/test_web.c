/* Checks that need no network. Run: make check */
#include "web.h"

#include <string.h>

/* What an Apache index looks like, sorting links and all. */
#define INDEX \
    "<html><head><title>Index of /forth</title></head><body>" \
    "<h1>Index of /forth</h1><table>" \
    "<tr><th><a href=\"?C=N;O=D\">Name</a></th>" \
    "<th><a href=\"?C=S;O=A\">Size</a></th></tr>" \
    "<tr><td><a href=\"/\">Parent Directory</a></td></tr>" \
    "<tr><td><a href=\"demos/\">demos/</a></td><td>-</td></tr>" \
    "<tr><td><a href=\"DXFORTH.ZIP\">DXFORTH.ZIP</a></td><td>190K</td></tr>" \
    "<tr><td><a href=\"read%20me.txt\">read me.txt</a></td><td>2.0K</td></tr>" \
    "<tr><td><a href=\"https://example.com/other.zip\">somewhere else</a></td></tr>" \
    "<tr><td><a href=\"../up.txt\">up a level</a></td></tr>" \
    "</table></body></html>"

static const WebItem *find(GPtrArray *items, const char *name)
{
    for (guint i = 0; i < items->len; i++)
        if (!strcmp(((WebItem *)items->pdata[i])->name, name))
            return items->pdata[i];
    return NULL;
}

static void test_urls(void)
{
    g_assert_true(web_is_url("http://a.b/"));
    g_assert_true(web_is_url("https://a.b/"));
    g_assert_false(web_is_url("/home/john"));
    g_assert_false(web_is_url("ftp://a.b/"));

    char *t = web_tidy("  dxforth.example.com/forth/  ");
    g_assert_cmpstr(t, ==, "https://dxforth.example.com/forth/");
    g_free(t);
    t = web_tidy("http://a.b/c");
    g_assert_cmpstr(t, ==, "http://a.b/c");
    g_free(t);

    char *n = web_name("https://a.b/forth/read%20me.txt");
    g_assert_cmpstr(n, ==, "read me.txt");
    g_free(n);
    n = web_name("https://a.b/forth/");
    g_assert_cmpstr(n, ==, "forth");
    g_free(n);
    /* A name is one path part, so nothing that could climb out is allowed. */
    g_assert_null(web_name("https://a.b/x/%2e%2e"));

    char *up = web_parent("https://a.b/forth/demos/");
    g_assert_cmpstr(up, ==, "https://a.b/forth/");
    g_free(up);
    up = web_parent("https://a.b/forth/DX.ZIP");
    g_assert_cmpstr(up, ==, "https://a.b/forth/");
    g_free(up);
    g_assert_null(web_parent("https://a.b/"));
}

static void test_links(void)
{
    GPtrArray *items = web_parse_links("https://a.b/forth/", INDEX);

    /* Only things inside this folder. */
    g_assert_cmpint(items->len, ==, 3);
    g_assert_null(find(items, "Parent Directory"));
    g_assert_null(find(items, "somewhere else"));   /* another site */
    g_assert_null(find(items, "up a level"));       /* above this folder */
    g_assert_null(find(items, "Name"));             /* a sorting link, it has a query */

    const WebItem *d = find(items, "demos");
    g_assert_nonnull(d);
    g_assert_true(d->folder);
    g_assert_cmpstr(d->url, ==, "https://a.b/forth/demos/");

    const WebItem *z = find(items, "DXFORTH.ZIP");
    g_assert_nonnull(z);
    g_assert_false(z->folder);
    g_assert_cmpstr(z->url, ==, "https://a.b/forth/DXFORTH.ZIP");

    /* %20 is undone for showing, and kept for fetching. */
    const WebItem *r = find(items, "read me.txt");
    g_assert_nonnull(r);
    g_assert_cmpstr(r->url, ==, "https://a.b/forth/read%20me.txt");

    g_ptr_array_unref(items);
}

static void test_nothing_to_list(void)
{
    /* A page that builds its list as you look at it has no links to find. */
    GPtrArray *items = web_parse_links("https://a.b/forth/",
                                       "<html><body><div id=\"app\"></div>"
                                       "<script src=\"app.js\"></script></body></html>");
    g_assert_cmpint(items->len, ==, 0);
    g_ptr_array_unref(items);

    /* The same link twice is listed once. */
    items = web_parse_links("https://a.b/f/",
                            "<a href=\"x.zip\">x</a><a href='x.zip'>x again</a>");
    g_assert_cmpint(items->len, ==, 1);
    g_ptr_array_unref(items);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/urls", test_urls);
    g_test_add_func("/links", test_links);
    g_test_add_func("/nothing", test_nothing_to_list);
    return g_test_run();
}
