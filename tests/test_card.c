/*
 * The pure parts of card.c: which layout a card has, where a slice and its
 * directory sit, and what a directory says. Needs no card and no reader.
 *
 * The numbers these check against come from RomWBW's Source/HBIOS/hbios.inc
 * and Source/Images/diskdefs, and were confirmed against a real card image.
 */
#include "card.h"
#include <string.h>

/* A first sector with a partition table carrying the entries given. */
static void mbr(guint8 *s, const guint8 types[4], const guint32 starts[4], const guint32 counts[4])
{
    memset(s, 0, CARD_SECTOR);
    s[510] = 0x55;
    s[511] = 0xAA;
    for (int i = 0; i < 4; i++) {
        guint8 *e = s + 0x1BE + i * 16;
        e[4] = types[i];
        for (int k = 0; k < 4; k++) {
            e[8 + k] = (guint8)(starts[i] >> (8 * k));
            e[12 + k] = (guint8)(counts[i] >> (8 * k));
        }
    }
}

static void test_layout(void)
{
    guint8 s[CARD_SECTOR];
    CardLayout l;

    /* His own card: a 2E partition at sector 2048, then a FAT one. */
    const guint8 t1[4] = { 0x2E, 0x06, 0, 0 };
    const guint32 a1[4] = { 2048, 1050624, 0, 0 };
    const guint32 n1[4] = { 1048576, 786432, 0, 0 };
    mbr(s, t1, a1, n1);
    g_assert_true(card_layout(s, sizeof s, 3865470976ULL, &l));
    g_assert_cmpint(l.kind, ==, CARD_HD1K);
    g_assert_cmpuint(l.base, ==, 2048ULL * 512);
    g_assert_cmpuint(l.span, ==, 1048576ULL * 512);
    g_assert_cmpuint(l.slices, ==, 64);                 /* 512 MB of 8 MB slices */

    /* The slice spacing write-update.sh relies on: slice 6 at 48 MB. */
    g_assert_cmpuint(card_slice_at(&l, 0), ==, 1048576ULL);
    g_assert_cmpuint(card_slice_at(&l, 6) - card_slice_at(&l, 0), ==, 48ULL * 1024 * 1024);
    g_assert_cmpuint(card_dir_at(&l, 0) - card_slice_at(&l, 0), ==, 16ULL * 1024);
    g_assert_cmpuint(card_dir_size(&l), ==, 1024 * 32);
    /* Block 0 is the directory itself. */
    g_assert_cmpuint(card_block_at(&l, 0, 0), ==, card_dir_at(&l, 0));
    g_assert_cmpuint(card_block_at(&l, 0, 8), ==, card_dir_at(&l, 0) + 8 * CARD_BLOCK);

    /* No partition table at all: the older layout, from the front. */
    memset(s, 0, sizeof s);
    g_assert_true(card_layout(s, sizeof s, 64ULL * 1024 * 1024, &l));
    g_assert_cmpint(l.kind, ==, CARD_HD512);
    g_assert_cmpuint(l.base, ==, 0);
    g_assert_cmpuint(card_dir_at(&l, 0), ==, 128ULL * 1024);    /* boottrk 16 */
    g_assert_cmpuint(card_dir_size(&l), ==, 512 * 32);
    /* 8.125 MB a slice, so seven fit in 64 MB and not eight. */
    g_assert_cmpuint(l.slices, ==, 7);
    g_assert_cmpuint(card_slice_at(&l, 1), ==, 0x4100ULL * 512);

    /* A table with no CP/M partition: still hd512, but it stops at the first
     * partition that belongs to somebody else. */
    const guint8 t2[4] = { 0x0C, 0, 0, 0 };
    const guint32 a2[4] = { 40960, 0, 0, 0 };           /* 20 MB in */
    const guint32 n2[4] = { 100000, 0, 0, 0 };
    mbr(s, t2, a2, n2);
    g_assert_true(card_layout(s, sizeof s, 1024ULL * 1024 * 1024, &l));
    g_assert_cmpint(l.kind, ==, CARD_HD512);
    g_assert_cmpuint(l.span, ==, 40960ULL * 512);
    g_assert_cmpuint(l.slices, ==, 2);

    /*
     * A big drive opened by mistake. RomWBW keeps a slice number in one byte,
     * so nothing past 255 can be reached from the machine and there is no point
     * reading it: a terabyte must not become a hundred thousand slices.
     */
    memset(s, 0, sizeof s);
    g_assert_true(card_layout(s, sizeof s, 1000ULL * 1000 * 1000 * 1000, &l));
    g_assert_cmpuint(l.slices, ==, 256);

    /* Too little to read. */
    g_assert_false(card_layout(s, 100, 1024, &l));
}

/* One directory entry. */
static void entry(guint8 *e, int user, const char *name, const char *ext, int extent, int rc,
                  const guint16 *blocks, int n)
{
    memset(e, 0, 32);
    e[0] = (guint8)user;
    memset(e + 1, ' ', 11);
    for (int i = 0; i < 8 && name[i]; i++)
        e[1 + i] = (guint8)name[i];
    for (int i = 0; i < 3 && ext[i]; i++)
        e[9 + i] = (guint8)ext[i];
    e[12] = (guint8)(extent & 31);
    e[14] = (guint8)(extent >> 5);
    e[15] = (guint8)rc;
    for (int i = 0; i < n; i++) {
        e[16 + i * 2] = (guint8)(blocks[i] & 0xff);
        e[17 + i * 2] = (guint8)(blocks[i] >> 8);
    }
}

static CardFile *find(GPtrArray *files, const char *name)
{
    for (guint i = 0; i < files->len; i++) {
        CardFile *f = files->pdata[i];
        if (!strcmp(f->name, name))
            return f;
    }
    return NULL;
}

static void test_dir(void)
{
    guint8 d[32 * 10];
    memset(d, 0xE5, sizeof d);
    guint junk = 99;

    const guint16 one[8] = { 10, 11, 12, 0, 0, 0, 0, 0 };
    entry(d, 0, "HELLO", "TXT", 0, 40, one, 8);
    /* Read only and system live in the top bits of the extension. */
    const guint16 two[8] = { 20, 0, 0, 0, 0, 0, 0, 0 };
    entry(d + 32, 3, "LOCKED", "COM", 0, 8, two, 8);
    d[32 + 9] |= 0x80;
    d[32 + 10] |= 0x80;
    /* A name with no extension gets no dot. */
    const guint16 three[8] = { 30, 0, 0, 0, 0, 0, 0, 0 };
    entry(d + 64, 0, "README", "", 0, 4, three, 8);
    /* A disk label and a time stamp entry are not files and are not junk. */
    d[96] = 0x20;
    d[128] = 0x21;
    /* Something that is not a directory at all. */
    memset(d + 160, 0x7f, 32);

    GPtrArray *files = card_parse_dir(d, sizeof d, &junk);
    g_assert_cmpuint(files->len, ==, 3);
    g_assert_cmpuint(junk, ==, 1);

    CardFile *f = find(files, "HELLO.TXT");
    g_assert_nonnull(f);
    g_assert_cmpint(f->records, ==, 40);
    g_assert_cmpint(f->user, ==, 0);
    g_assert_false(f->read_only);
    g_assert_cmpint(g_array_index(f->blocks, guint16, 0), ==, 10);
    g_assert_cmpint(g_array_index(f->blocks, guint16, 2), ==, 12);

    f = find(files, "LOCKED.COM");
    g_assert_nonnull(f);
    g_assert_cmpint(f->user, ==, 3);
    g_assert_true(f->read_only);
    g_assert_true(f->system);

    g_assert_nonnull(find(files, "README"));
    g_ptr_array_unref(files);
}

/*
 * A file longer than one directory entry can describe. Eight blocks of 4096 is
 * 32 KB, which is two of CP/M's 128 record extents, so a 48 KB file has two
 * entries: extent 0 and extent 2. The blocks of the second must land after the
 * blocks of the first, whichever order the entries appear in, or the halves of
 * the file come back swapped.
 */
static void test_long(void)
{
    guint8 d[32 * 4];
    memset(d, 0xE5, sizeof d);
    const guint16 second[8] = { 200, 201, 202, 203, 0, 0, 0, 0 };
    const guint16 first[8] = { 100, 101, 102, 103, 104, 105, 106, 107 };
    /* Deliberately the wrong way round in the directory. */
    entry(d, 0, "BIG", "DAT", 2, 128, second, 8);
    entry(d + 32, 0, "BIG", "DAT", 0, 128, first, 8);

    GPtrArray *files = card_parse_dir(d, sizeof d, NULL);
    g_assert_cmpuint(files->len, ==, 1);
    CardFile *f = files->pdata[0];
    /* Three extents of 128 records: 384 records, 48 KB. */
    g_assert_cmpint(f->records, ==, 3 * 128);
    g_assert_cmpuint(f->blocks->len, ==, 16);
    for (int i = 0; i < 8; i++)
        g_assert_cmpint(g_array_index(f->blocks, guint16, i), ==, 100 + i);
    for (int i = 0; i < 4; i++)
        g_assert_cmpint(g_array_index(f->blocks, guint16, 8 + i), ==, 200 + i);
    g_ptr_array_unref(files);
}

/*
 * A slice that was never used holds whatever was on the card before, not an
 * empty directory. Enough random bytes pass for an entry that a few nonsense
 * names used to reach the listing, so nothing at all must come back.
 */
static void test_unformatted(void)
{
    guint8 d[32 * 1024];
    guint32 seed = 1;
    for (gsize i = 0; i < sizeof d; i++) {
        seed = seed * 1103515245 + 12345;
        d[i] = (guint8)(seed >> 16);
    }
    guint junk = 0;
    GPtrArray *files = card_parse_dir(d, sizeof d, &junk);
    g_assert_cmpuint(junk, >, 900);             /* nearly all of it unreadable */
    g_assert_false(card_dir_is_cpm(sizeof d, junk));
    g_assert_cmpuint(files->len, ==, 0);        /* and not one name gets through */
    g_ptr_array_unref(files);

    /* An empty slice really is empty: all free, and still a CP/M directory. */
    memset(d, 0xE5, sizeof d);
    files = card_parse_dir(d, sizeof d, &junk);
    g_assert_cmpuint(junk, ==, 0);
    g_assert_true(card_dir_is_cpm(sizeof d, junk));
    g_assert_cmpuint(files->len, ==, 0);
    g_ptr_array_unref(files);

    /* A directory with a little damage is still a directory. */
    memset(d, 0xE5, sizeof d);
    for (int i = 0; i < 8; i++)
        memset(d + i * 32, 0x7f, 32);
    files = card_parse_dir(d, sizeof d, &junk);
    g_assert_cmpuint(junk, ==, 8);
    g_assert_true(card_dir_is_cpm(sizeof d, junk));
    g_ptr_array_unref(files);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    g_test_add_func("/layout", test_layout);
    g_test_add_func("/dir", test_dir);
    g_test_add_func("/long-file", test_long);
    g_test_add_func("/unformatted", test_unformatted);
    return g_test_run();
}
