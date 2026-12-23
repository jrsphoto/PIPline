/*
 * card.h - read a RomWBW CompactFlash card in a PC reader.
 *
 * Nothing here knows about the window, the serial port, the network or an
 * archive. It opens a card, or an image of one, works out how RomWBW laid it
 * out, and reads CP/M files off it. Reading only, on purpose: nothing in here
 * opens anything for writing, and neither does the one piece that runs as root.
 *
 * The point of it is speed. The same listing over the serial console runs at
 * 3.6 KB a second; here it is a disk read.
 *
 * The layout is not guessed. RomWBW's own Source/HBIOS/hbios.asm decides it
 * this way, in EXT_SLICE: a card whose first sector ends in 55 AA and holds a
 * partition of type 2E is hd1k, and its slices start at that partition. A card
 * with no partition table, or none of type 2E, is the older hd512, and its
 * slices start at the front of the card. The two differ in slice size
 * (SPS_HD1K $4000 sectors and SPS_HD512 $4100) and in how much of each slice is
 * reserved ahead of the directory. Those numbers come from that file and from
 * Source/Images/diskdefs, and were checked against a real card image.
 */
#ifndef CARD_H
#define CARD_H

#include <gio/gio.h>

#define CARD_ERROR (card_error_quark())
GQuark card_error_quark(void);
enum { CARD_FAILED, CARD_NO_ACCESS, CARD_CANCELLED };

#define CARD_SECTOR 512
#define CARD_BLOCK 4096                 /* allocation block, both layouts */

/* Which of the two layouts RomWBW put on the card. */
typedef enum { CARD_UNKNOWN, CARD_HD512, CARD_HD1K } CardKind;

typedef struct {
    CardKind kind;
    guint64 base;                       /* byte offset of slice 0 */
    guint64 span;                       /* bytes available to slices from there */
    guint32 slices;                     /* how many whole slices fit in that span */
} CardLayout;

/*
 * One file in a slice's directory. Unlike a listing read over the console this
 * one knows the user area, because the directory says so and STAT cannot.
 */
typedef struct {
    char *name;                         /* NAME.EXT, as CP/M stores it */
    int records;                        /* 128 bytes each */
    int user;                           /* 0 to 15 */
    gboolean read_only, system;
    GArray *blocks;                     /* guint16, in order. Where the bytes are */
} CardFile;

void card_file_free(CardFile *f);

/* --- the layout and the directory. Pure, so these are what the tests use. - */

/*
 * Works out the layout from the card's first sector and its total size. FALSE
 * only when the sector is too short to be read.
 */
gboolean card_layout(const guint8 *first, gsize n, guint64 size, CardLayout *out);

/* Where a slice starts, where its directory is, and how big that is. */
guint64 card_slice_at(const CardLayout *l, guint32 slice);
guint64 card_dir_at(const CardLayout *l, guint32 slice);
gsize card_dir_size(const CardLayout *l);

/*
 * Whether bytes read off a slice are a CP/M directory at all, given how many
 * entries in them were unreadable. `n` is the size in bytes of the directory.
 *
 * A slice that was never formatted holds whatever was on the card before, and
 * enough of that passes for a directory entry to put a few nonsense names in a
 * listing. Measured on a real card: the six slices in use have no unreadable
 * entries at all, and the fifty-eight never formatted have over a thousand each
 * out of 1024. An eighth sits nowhere near either, and leaves room for a real
 * directory with a little damage in it.
 */
gboolean card_dir_is_cpm(gsize n, guint junk);

/*
 * Turns a directory into a list of CardFile. `junk`, when given, is set to the
 * number of entries that were neither a file, free space, nor a label.
 *
 * When those bytes are not a directory at all the list comes back empty, rather
 * than holding the handful of entries random data threw up. Ask
 * card_dir_is_cpm to tell that from a slice that is merely empty.
 */
GPtrArray *card_parse_dir(const guint8 *dir, gsize n, guint *junk);

/* Where a file's nth block sits on the card. */
guint64 card_block_at(const CardLayout *l, guint32 slice, guint16 block);

/* --- getting at the card ------------------------------------------------- */

typedef struct _Card Card;

const char *card_path(Card *c);
guint64 card_size(Card *c);
gboolean card_is_device(Card *c);
const CardLayout *card_get_layout(Card *c);
void card_close(Card *c);

/*
 * Which slices hold a CP/M directory, as guint32 slice numbers in order. Worked
 * out once when the card is opened, by reading every directory on it, so that
 * the window can offer the slices that are really there rather than all the
 * room the card has: this card has 64 slices and six in use.
 *
 * The test is whether there is a directory, not whether there are files, so a
 * slice just cleared with CLRDIR stays in the list instead of disappearing.
 */
const GArray *card_used_slices(Card *c);

/*
 * All three of these work on a thread of their own and call back in the main
 * loop, the way arc.c does, because a card read is neither the serial port nor
 * the network and the window must not sit still while the password box is up.
 *
 * A path that is a plain file is an image of a card and needs no permission at
 * all. A path that is a device goes through `pipline-card`, started as root by
 * pkexec so the desktop asks for the password once, and then answering reads
 * down a pipe for the rest of the session. That program is the only part of
 * PIPLine that runs as root: it holds the card open read only and can do
 * nothing else. It is looked for next to the running program.
 */
typedef void (*CardOpened)(Card *card, GError *error, gpointer user);
typedef void (*CardListed)(GPtrArray *files, guint junk, GError *error, gpointer user);
typedef void (*CardFetched)(GBytes *data, GError *error, gpointer user);
typedef void (*CardProgress)(gsize done, gsize total, gpointer user);

void card_open_async(const char *path, CardOpened done, gpointer user);
void card_list_async(Card *c, guint32 slice, CardListed done, gpointer user);
void card_fetch_async(Card *c, guint32 slice, const CardFile *f, CardProgress progress,
                      CardFetched done, gpointer user);
void card_cancel(void);

/*
 * What is in a reader now. A multi-slot reader shows every slot as a drive of
 * its own whether or not it holds a card, so a slot reading zero sectors is
 * left out: it is empty, not a card.
 */
typedef struct {
    char *path;
    guint64 size;
} CardDevice;

void card_device_free(CardDevice *d);
GPtrArray *card_devices(void);          /* CardDevice, by path */

#endif
