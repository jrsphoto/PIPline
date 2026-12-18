/* Checks that need no machine. Run: make check */
#include "link.h"

#include <string.h>

static void check_name(const char *pc, const char *cpm)
{
    char *got = link_cpm_name(pc, NULL);
    g_assert_cmpstr(got, ==, cpm);
    g_free(got);
}

static void test_names(void)
{
    check_name("life.f", "LIFE.F");
    check_name("my_long_name.text", "MY-LONG-.TEX");
    check_name("a.b.c", "AB.C");
    check_name(".bashrc", "BASHRC");
    check_name("README", "README");
    check_name("été.txt", "T.TXT");
    check_name("***", "FILE");

    GHashTable *taken = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    const char *want[] = { "LONGNAME.TXT", "LONGNA~1.TXT", "LONGNA~2.TXT" };
    for (int i = 0; i < 3; i++) {
        char *got = link_cpm_name("longname-x.txt", taken);
        g_assert_cmpstr(got, ==, want[i]);
        g_hash_table_add(taken, got);
    }
    g_hash_table_unref(taken);
}

static void check_text(GBytes *(*convert)(GBytes *), const char *in, gsize in_len,
                       const char *out, gsize out_len)
{
    GBytes *a = g_bytes_new(in, in_len), *b = convert(a);
    gsize n;
    const void *p = g_bytes_get_data(b, &n);
    g_assert_cmpmem(p, n, out, out_len);
    g_bytes_unref(a);
    g_bytes_unref(b);
}

static void test_text(void)
{
    check_text(link_to_cpm_text, "a\nb\r\n", 5, "a\r\nb\r\n", 6);
    check_text(link_to_cpm_text, "\0\n\1", 3, "\0\n\1", 3);     /* not text: left alone */
    check_text(link_to_cpm_text, "", 0, "", 0);
    char block[128];
    memset(block, 0x1a, sizeof block);
    memcpy(block, "a\r\nb\r\n", 6);
    check_text(link_from_cpm_text, block, sizeof block, "a\nb\n", 4);
    char program[256];
    for (int i = 0; i < 256; i++)
        program[i] = i % 128;
    check_text(link_from_cpm_text, program, sizeof program, program, sizeof program);
}

static void test_prompts(void)
{
    const char *yes[] = { "\r\nA>", "\r\n1A>", "\r\nA0>", "\r\nJ0:WORK>", "\nC>  ",
                          "\r01:42 A0:SYSTEM>" };
    const char *no[] = { "J>DIR", "\r\nBoot [H=Help]: ", "\r\n# ", "A->", "\r\nOK>", "" };
    for (gsize i = 0; i < G_N_ELEMENTS(yes); i++)
        g_assert_true(link_ends_in_prompt(yes[i]));
    for (gsize i = 0; i < G_N_ELEMENTS(no); i++)
        g_assert_false(link_ends_in_prompt(no[i]));
}

static void test_stat(void)
{
    GPtrArray *files = link_parse_files(
        "\r\n Recs  Bytes  Ext Acc\r\n   41     6k    1 R/W B:STAT.COM\r\n"
        "   32     4k    1 R/O B:(!!!TIME&.DAT)\r\nBytes Remaining On B: 146k\r\n", 'B');
    g_assert_cmpint(files->len, ==, 2);
    CpmFile *a = files->pdata[0], *b = files->pdata[1];
    g_assert_cmpstr(a->name, ==, "!!!TIME&.DAT");
    g_assert_true(a->read_only && a->system);
    g_assert_cmpstr(b->name, ==, "STAT.COM");
    g_assert_cmpint(b->records, ==, 41);
    g_assert_false(b->read_only || b->system);
    g_ptr_array_unref(files);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/names", test_names);
    g_test_add_func("/text", test_text);
    g_test_add_func("/prompts", test_prompts);
    g_test_add_func("/stat", test_stat);
    return g_test_run();
}
