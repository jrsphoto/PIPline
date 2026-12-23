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

/* The loader's menu, as RomWBW's romldr.asm prints it. */
#define BOOT_HELP \
    "H\r\n" \
    "\r\n  <u>[.<s>]   - Boot from Disk <Unit>[.<Slice>]" \
    "\r\n  D           - Device Inventory" \
    "\r\n  S           - Slice Inventory" \
    "\r\n  W           - RomWBW Configure" \
    "\r\n  M           - Monitor" \
    "\r\n  C           - CP/M 2.2" \
    "\r\n  Z           - Z-System" \
    "\r\n  F           - Forth" \
    "\r\n  X           - XModem Flash Updater" \
    "\r\n  I <u> [<b>] - Console Interface <Unit> [<Baud>]" \
    "\r\n  V [<v>]     - View/Set HBIOS Diagnostic [Verbosity>]" \
    "\r\n  R           - Reboot System" \
    "\r\n\r\nBoot [H=Help]: "

static void test_where(void)
{
    /* The Boot prompt wins wherever it appears. */
    g_assert_cmpint(link_classify("\r\nSCZ180 Boot Loader\r\n\r\nBoot [H=Help]: ", NULL, FALSE),
                    ==, WHERE_BOOT);
    /* A ROM application is forgotten once the loader is back. */
    g_assert_cmpint(link_classify("\r\nBoot [H=Help]: ", "Forth", FALSE), ==, WHERE_BOOT);

    g_assert_cmpint(link_classify("\r\nB>", NULL, FALSE), ==, WHERE_CPM);
    /* CP/M 2.2 and Z-System hand over to a CP/M prompt. */
    g_assert_cmpint(link_classify("\r\nB>", "CP/M 2.2", FALSE), ==, WHERE_CPM);
    g_assert_cmpint(link_classify("\r\nA0>", "Z-System", FALSE), ==, WHERE_CPM);

    /*
     * The Monitor shows the memory bank and '>', so 8E> is also a valid CP/M
     * prompt for user 8 drive E. Only the loader's "Loading Monitor" tells
     * them apart, which is why the app name is passed in.
     */
    g_assert_cmpint(link_classify("\r\n8E>", "Monitor", TRUE), ==, WHERE_MONITOR);
    g_assert_cmpint(link_classify("\r\n00>", "Monitor", TRUE), ==, WHERE_MONITOR);
    g_assert_cmpint(link_classify("\r\n8E>", NULL, FALSE), ==, WHERE_CPM);

    g_assert_cmpint(link_classify("\r\nForth\r\n", "Forth", FALSE), ==, WHERE_APP);

    /*
     * The ok that Forth and both BASICs wait at, which is all that is left when
     * PIPLine never saw the loader start them. Each spelling is what its own
     * source prints: CamelForth "ok " lowercase, Nascom BASIC "Ok" then CRLF,
     * Tasty BASIC "OK" then a bare CR.
     */
    g_assert_cmpint(link_classify("\r\nok ", NULL, FALSE), ==, WHERE_APP);
    g_assert_cmpint(link_classify("\r\nOk\r\n", NULL, FALSE), ==, WHERE_APP);
    g_assert_cmpint(link_classify("OK\r", NULL, FALSE), ==, WHERE_APP);

    /* A dozen RomWBW drivers print OK on the end of a line while booting. Those
     * are not a prompt, and neither is any of the three monitors in the ROM. */
    g_assert_cmpint(link_classify("\r\nIDE0: SanDisk SDCFB-64 OK\r\n", NULL, FALSE), ==, WHERE_BUSY);
    g_assert_cmpint(link_classify("\r\nUnit 0 status OK", NULL, FALSE), ==, WHERE_BUSY);
    g_assert_cmpint(link_classify("\r\n8E>", NULL, FALSE), ==, WHERE_CPM);    /* RomWBW Monitor */
    g_assert_cmpint(link_classify("\r\n*", NULL, FALSE), ==, WHERE_BUSY);     /* chip U2's SCM */
    g_assert_cmpint(link_classify("\r\nbootdev: ", NULL, FALSE), ==, WHERE_BOOTDEV);

    /*
     * RomWBW hands the console to whichever port asks for it, and says so. On
     * a machine with a video card it can say it many times over. Nothing else
     * on the screen means anything while the console is elsewhere, so this
     * beats every other reading.
     */
    g_assert_cmpint(link_classify("\r\n\r\n  Console on Unit #2", NULL, FALSE), ==, WHERE_AWAY);
    g_assert_cmpint(link_classify("  Console on Unit #2  Console on Unit #2\r\n", NULL, FALSE),
                    ==, WHERE_AWAY);
    /* Once it is back, the prompt underneath reads normally again. */
    g_assert_cmpint(link_classify("  Console on Unit #0\r\n\r\nBoot [H=Help]: ", NULL, FALSE),
                    ==, WHERE_BOOT);
    g_assert_cmpint(link_classify("", NULL, FALSE), ==, WHERE_UNKNOWN);
    g_assert_cmpint(link_classify("\r\nCopying files", NULL, FALSE), ==, WHERE_BUSY);

    char *text = link_where_text(WHERE_APP, "Tasty BASIC");
    g_assert_cmpstr(text, ==, "Tasty BASIC is running");
    g_free(text);
    text = link_where_text(WHERE_APP, NULL);
    g_assert_cmpstr(text, ==, "Waiting at an ok prompt");
    g_free(text);
    text = link_where_text(WHERE_AWAY, NULL);
    g_assert_cmpstr(text, ==, "The console is on the video screen");
    g_free(text);
}

static void test_leave(void)
{
    /* Forth's word is lowercase in the ROM, and CamelForth is case sensitive. */
    g_assert_cmpstr(link_leave_default("Forth"), ==, "bye");
    g_assert_cmpstr(link_leave_default("BASIC"), ==, "BYE");
    g_assert_cmpstr(link_leave_default("Tasty BASIC"), ==, "BYE");
    g_assert_cmpstr(link_leave_default("Monitor"), ==, "B");
    /* Nothing is guessed for the rest: the window says so instead. */
    g_assert_null(link_leave_default("Play a Game"));
    g_assert_null(link_leave_default("CP/M 2.2"));
    g_assert_null(link_leave_default(NULL));
}

static void test_line_wrong(void)
{
    /* CamelForth types the word it did not know, then '?'. */
    g_assert_true(link_line_wrong(" SQUARE?\r\n", NULL));
    /* Nascom BASIC, built here with the long messages, not the two letter codes. */
    g_assert_true(link_line_wrong("\r\n?Syntax Error\r\nOk\r\n", NULL));
    /* Tasty BASIC, all in capitals. */
    g_assert_true(link_line_wrong("WHAT?\r", NULL));
    g_assert_true(link_line_wrong("HOW?\r", NULL));
    g_assert_true(link_line_wrong("SORRY\r", NULL));

    /* A line that went in. Forth says ok, BASIC stores it without a word. */
    g_assert_false(link_line_wrong(" \r\nok ", NULL));
    g_assert_false(link_line_wrong("", NULL));
    g_assert_false(link_line_wrong("\r\nOk\r\n", NULL));
    /* A question mark inside what the program itself printed is not an error. */
    g_assert_false(link_line_wrong("\r\nWhat is your name? \r\n", NULL));

    /* A Forth or BASIC that is not in the ROM answers however it likes, so the
     * wording can be added in settings. It is added to the built-in rules, not
     * put in their place, so the careful cases above still hold. */
    const char *const mine[] = { "Huh?", "NOT FOUND", NULL };
    g_assert_true(link_line_wrong("\r\nNOT FOUND\r\n", mine));
    g_assert_true(link_line_wrong("\r\nHuh?\r\n", mine));
    g_assert_false(link_line_wrong("\r\nok ", mine));
    g_assert_true(link_line_wrong(" SQUARE?\r\n", mine));
}

static const BootItem *find_key(GPtrArray *items, char key)
{
    for (guint i = 0; i < items->len; i++)
        if (((BootItem *)items->pdata[i])->key == key)
            return items->pdata[i];
    return NULL;
}

static void test_boot_help(void)
{
    GPtrArray *items = link_parse_boot_help(BOOT_HELP);

    /* Entries that need arguments are left out, and so is the disk-boot line. */
    g_assert_null(find_key(items, 'I'));
    g_assert_null(find_key(items, 'V'));
    for (guint i = 0; i < items->len; i++)
        g_assert_cmpint(((BootItem *)items->pdata[i])->unit, ==, 0);

    const BootItem *mon = find_key(items, 'M');
    g_assert_nonnull(mon);
    g_assert_cmpstr(mon->name, ==, "Monitor");
    g_assert_true(mon->offer);
    g_assert_cmpstr(find_key(items, 'C')->name, ==, "CP/M 2.2");
    g_assert_true(find_key(items, 'F')->offer);

    /* These are read, so they can be shown, but never put on a button. */
    g_assert_false(find_key(items, 'W')->offer);        /* writes the clock chip settings */
    g_assert_false(find_key(items, 'X')->offer);        /* writes the ROM */
    g_assert_false(find_key(items, 'R')->offer);        /* reboots, boots nothing */
    g_assert_false(find_key(items, 'S')->offer);        /* prints and comes back */

    char *label = boot_item_label(mon), *cmd = boot_item_command(mon);
    g_assert_cmpstr(label, ==, "M  Monitor");
    g_assert_cmpstr(cmd, ==, "M");
    g_free(label);
    g_free(cmd);
    g_ptr_array_unref(items);
}

static void test_slices(void)
{
    GPtrArray *items = link_parse_slices(
        "S\r\n\r\nUn.Sl Label           \r\n----- ----------------\r\n"
        "2.0   Unlabeled\r\n2.1   Unlabeled\r\n0.12  CP/M 3\r\n\r\nBoot [H=Help]: ");
    g_assert_cmpint(items->len, ==, 3);
    BootItem *a = items->pdata[0], *c = items->pdata[2];
    g_assert_cmpint(a->unit, ==, 2);
    g_assert_cmpint(a->slice, ==, 0);
    g_assert_cmpint(a->key, ==, 0);
    g_assert_null(a->name);                 /* "Unlabeled" is not a name */
    g_assert_cmpint(c->slice, ==, 12);
    g_assert_cmpstr(c->name, ==, "CP/M 3");

    char *label = boot_item_label(c), *cmd = boot_item_command(c);
    g_assert_cmpstr(label, ==, "0.12  CP/M 3");
    g_assert_cmpstr(cmd, ==, "0.12");
    g_free(label);
    g_free(cmd);
    g_ptr_array_unref(items);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/names", test_names);
    g_test_add_func("/text", test_text);
    g_test_add_func("/prompts", test_prompts);
    g_test_add_func("/stat", test_stat);
    g_test_add_func("/where", test_where);
    g_test_add_func("/leave", test_leave);
    g_test_add_func("/line-wrong", test_line_wrong);
    g_test_add_func("/boot-help", test_boot_help);
    g_test_add_func("/slices", test_slices);
    return g_test_run();
}
