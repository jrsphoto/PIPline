/* Checks that need no archive. Run: make check */
#include "arc.h"

#include <string.h>

static void test_names(void)
{
    g_assert_true(arc_is_archive("DXFORTH.ZIP"));
    g_assert_true(arc_is_archive("stuff.tar.gz"));
    g_assert_true(arc_is_archive("old.lzh"));
    g_assert_false(arc_is_archive("LIFE.FTH"));
    g_assert_false(arc_is_archive("readme"));
    g_assert_false(arc_is_archive(NULL));
    /* CP/M's own archive is left to NULU on the machine. */
    g_assert_false(arc_is_archive("TOOLS.LBR"));
}

static void check_safe(const char *in, const char *want)
{
    char *got = arc_safe_name(in);
    g_assert_cmpstr(got, ==, want);
    g_free(got);
}

static void test_safe(void)
{
    check_safe("life.fth", "life.fth");
    check_safe("demos/life.fth", "demos/life.fth");
    /* A backslash is a separator too, and empty parts fall out. */
    check_safe("demos\\\\life.fth", "demos/life.fth");
    check_safe("./demos//life.fth", "demos/life.fth");

    /* An archive is somebody else's file, so none of these are written. */
    g_assert_null(arc_safe_name("/etc/passwd"));
    g_assert_null(arc_safe_name("../../.bashrc"));
    g_assert_null(arc_safe_name("demos/../../out.txt"));
    g_assert_null(arc_safe_name("C:\\\\windows\\\\x"));
    g_assert_null(arc_safe_name(""));
    g_assert_null(arc_safe_name("."));
    g_assert_null(arc_safe_name(NULL));
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/arc-names", test_names);
    g_test_add_func("/arc-safe", test_safe);
    return g_test_run();
}
