/*
 * card.c - read a RomWBW CompactFlash card in a PC reader. See card.h.
 *
 * Read only, deliberately. Nothing in here opens anything for writing, and
 * pipline-card, the one piece that runs as root, has no write in it either.
 */
#include "card.h"

#include <gio/gunixinputstream.h>
#include <gio/gunixoutputstream.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/stat.h>

GQuark card_error_quark(void) { return g_quark_from_static_string("card-error"); }

void card_file_free(CardFile *f)
{
    g_clear_pointer(&f->blocks, g_array_unref);
    g_free(f->name);
    g_free(f);
}

/*
 * The two layouts, from RomWBW's Source/HBIOS/hbios.inc and
 * Source/Images/diskdefs. `reserved` is what CP/M calls the boot tracks: the
 * directory starts after it, and so does block 0.
 */
typedef struct {
    guint32 sectors;                    /* per slice */
    guint32 reserved;                   /* bytes ahead of the directory */
    guint32 entries;                    /* directory entries */
} Shape;

static const Shape shapes[] = {
    [CARD_HD512] = { 0x4100, 16 * 16 * CARD_SECTOR, 512 },      /* SPS_HD512, boottrk 16 */
    [CARD_HD1K]  = { 0x4000,  2 * 16 * CARD_SECTOR, 1024 },     /* SPS_HD1K,  boottrk 2 */
};

#define PART_AT 0x1BE                   /* the four partition entries in the first sector */
#define PART_CPM 0x2E                   /* RomWBW's own partition type */

/*
 * RomWBW keeps the slice number in one byte: SLICE_SLICE in
 * Source/HBIOS/hbios.asm is a .DB. A slice past 255 cannot be reached from the
 * machine at all, so there is nothing to be gained by reading one, and this
 * stops a large drive opened by mistake turning into thousands of slices and a
 * survey that reads for minutes.
 */
#define CARD_MAX_SLICES 256

static guint32 le32(const guint8 *p)
{
    return (guint32)p[0] | ((guint32)p[1] << 8) | ((guint32)p[2] << 16) | ((guint32)p[3] << 24);
}

gboolean card_layout(const guint8 *first, gsize n, guint64 size, CardLayout *out)
{
    if (n < CARD_SECTOR)
        return FALSE;
    memset(out, 0, sizeof *out);

    /*
     * EXT_SLICE in hbios.asm, step by step: a partition table at all, then a
     * CP/M partition in it. Where there is no CP/M partition, the first foreign
     * one marks how far the older layout may reach, which is what RomWBW's
     * STRICTPART does.
     */
    gboolean table = first[510] == 0x55 && first[511] == 0xAA;
    guint64 foreign = 0;
    if (table)
        for (int i = 0; i < 4; i++) {
            const guint8 *e = first + PART_AT + i * 16;
            guint64 start = (guint64)le32(e + 8) * CARD_SECTOR;
            guint64 count = (guint64)le32(e + 12) * CARD_SECTOR;
            if (e[4] == PART_CPM && count) {
                out->kind = CARD_HD1K;
                out->base = start;
                out->span = MIN(count, size > start ? size - start : 0);
                break;
            }
            if (e[4] && count && start && (!foreign || start < foreign))
                foreign = start;
        }
    if (out->kind == CARD_UNKNOWN) {
        /* No CP/M partition: the older layout, from the front of the card. */
        out->kind = CARD_HD512;
        out->base = 0;
        out->span = foreign && foreign < size ? foreign : size;
    }
    out->slices = (guint32)(out->span / ((guint64)shapes[out->kind].sectors * CARD_SECTOR));
    out->slices = MIN(out->slices, CARD_MAX_SLICES);
    return TRUE;
}

guint64 card_slice_at(const CardLayout *l, guint32 slice)
{
    return l->base + (guint64)slice * shapes[l->kind].sectors * CARD_SECTOR;
}

guint64 card_dir_at(const CardLayout *l, guint32 slice)
{
    return card_slice_at(l, slice) + shapes[l->kind].reserved;
}

gsize card_dir_size(const CardLayout *l) { return (gsize)shapes[l->kind].entries * 32; }

/* Block 0 is the start of the directory, so blocks are counted from there. */
guint64 card_block_at(const CardLayout *l, guint32 slice, guint16 block)
{
    return card_dir_at(l, slice) + (guint64)block * CARD_BLOCK;
}

/* --- the directory ------------------------------------------------------- */

/*
 * A CP/M 2.2 directory entry is 32 bytes: the user area, eight name bytes,
 * three extension bytes, the extent number split across two fields, a record
 * count, and then the blocks the file is made of.
 *
 * The high bit of the first extension byte means read only and of the second
 * means system, which is why a name has to be masked to seven bits.
 *
 * Both RomWBW layouts hold more than 255 blocks in a slice, so block numbers
 * are two bytes and there are eight of them in an entry: hd1k has
 * (1024-2)*16*512/4096 = 2043 blocks and hd512 has (1040-16)*16*512/4096 =
 * 2048. That is why there is no one-byte case here.
 *
 * Eight blocks of 4096 is 32768 bytes, which is 256 records, which is two of
 * CP/M's 128 record extents. So one entry covers two extent numbers, and the
 * entry holding extent E carries the blocks for file offset (E & ~1) * 16 KB.
 * Getting that wrong puts a long file's halves in the wrong order, which is
 * why the test checks a file longer than 32 KB against cpmtools.
 */
#define ENTRY 32
#define PER_ENTRY 8                     /* two byte block numbers in one entry */
#define EXTENT_MASK 1                   /* one entry spans two extent numbers */

static gboolean name_ok(const guint8 *e)
{
    for (int i = 1; i < 12; i++) {
        guint8 c = e[i] & 0x7f;
        if (c < 0x20 || c == 0x7f)
            return FALSE;
    }
    return TRUE;
}

static char *entry_name(const guint8 *e)
{
    char name[13];
    int at = 0;
    for (int i = 1; i < 9; i++)
        if ((e[i] & 0x7f) != ' ')
            name[at++] = (char)(e[i] & 0x7f);
    int stem = at;
    for (int i = 9; i < 12; i++)
        if ((e[i] & 0x7f) != ' ')
            name[at++] = (char)(e[i] & 0x7f);
    if (at > stem) {                    /* a file with no extension gets no dot */
        memmove(name + stem + 1, name + stem, (size_t)(at - stem));
        name[stem] = '.';
        at++;
    }
    name[at] = 0;
    return g_strdup(name);
}

/* Put this entry's blocks where they belong, however the extents arrived. */
static void place_blocks(CardFile *f, const guint8 *e, int extent)
{
    guint slot = (guint)(extent & ~EXTENT_MASK) / (EXTENT_MASK + 1) * PER_ENTRY;
    if (f->blocks->len < slot + PER_ENTRY)
        g_array_set_size(f->blocks, slot + PER_ENTRY);
    for (int k = 0; k < PER_ENTRY; k++) {
        guint16 b = (guint16)(e[16 + k * 2] | (e[17 + k * 2] << 8));
        g_array_index(f->blocks, guint16, slot + k) = b;
    }
}

gboolean card_dir_is_cpm(gsize n, guint junk)
{
    return (gsize)junk * 8 <= n / ENTRY;
}

GPtrArray *card_parse_dir(const guint8 *dir, gsize n, guint *junk)
{
    GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)card_file_free);
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    guint bad = 0;

    for (gsize i = 0; i + ENTRY <= n; i += ENTRY) {
        const guint8 *e = dir + i;
        if (e[0] == 0xE5)
            continue;                   /* free */
        if (e[0] == 0x20 || e[0] == 0x21)
            continue;                   /* a CP/M 3 disk label, or its time stamps */
        if (e[0] > 15 || !name_ok(e)) {
            bad++;                      /* not a directory at all, most likely */
            continue;
        }
        char *name = entry_name(e);
        if (!*name) {
            g_free(name);
            bad++;
            continue;
        }
        /* EX counts 128 record extents, with S2 carrying the high bits. */
        int extent = e[14] * 32 + e[12];
        int records = extent * 128 + e[15];
        char *key = g_strdup_printf("%d:%s", e[0], name);
        CardFile *f = g_hash_table_lookup(seen, key);
        if (f) {
            /* Another extent of a file already seen. The highest decides its
             * length: a file shortened in place leaves its old extents behind. */
            if (records > f->records)
                f->records = records;
            place_blocks(f, e, extent);
            g_free(key);
            g_free(name);
            continue;
        }
        f = g_new0(CardFile, 1);
        f->name = name;                 /* takes it */
        f->user = e[0];
        f->records = records;
        f->read_only = (e[9] & 0x80) != 0;
        f->system = (e[10] & 0x80) != 0;
        f->blocks = g_array_new(FALSE, TRUE, sizeof(guint16));
        place_blocks(f, e, extent);
        g_ptr_array_add(out, f);
        g_hash_table_insert(seen, key, f);      /* takes the key */
    }
    /*
     * Random bytes pass the test for one entry about once in four hundred, so
     * an unformatted slice of 1024 entries throws up two or three names that
     * look like files and are not. Whether these bytes are a directory is a
     * question about the whole of it, not about one entry at a time.
     */
    if (!card_dir_is_cpm(n, bad))
        g_ptr_array_set_size(out, 0);
    g_hash_table_unref(seen);
    if (junk)
        *junk = bad;
    return out;
}

/* --- getting at the card ------------------------------------------------- */

struct _Card {
    char *path;
    gboolean device;
    /*
     * One read at a time. The pipe to pipline-card carries a request and then
     * its answer, so two threads using it at once would read each other's
     * bytes. The window only runs one card job at a time, but a lock here means
     * that staying true is not something the window has to remember.
     */
    GMutex lock;
    guint64 size;
    CardLayout layout;
    GArray *used;                       /* guint32, the slices holding a directory */
    GFileInputStream *file;             /* an image, read as ourselves */
    /* a device, read by pipline-card through pkexec */
    GPid pid;
    GOutputStream *to;
    GInputStream *from;
};

const char *card_path(Card *c) { return c->path; }
guint64 card_size(Card *c) { return c->size; }
gboolean card_is_device(Card *c) { return c->device; }
const CardLayout *card_get_layout(Card *c) { return &c->layout; }
const GArray *card_used_slices(Card *c) { return c->used; }

/* One at a time, like web.c's: a cancelled GCancellable stays cancelled. */
static GCancellable *stop;

static GCancellable *fresh(void)
{
    g_clear_object(&stop);
    stop = g_cancellable_new();
    return stop;
}

void card_cancel(void)
{
    if (stop && !g_cancellable_is_cancelled(stop))
        g_cancellable_cancel(stop);
}

static void put64(guint8 *p, guint64 v)
{
    for (int i = 0; i < 8; i++)
        p[i] = (guint8)(v >> (8 * i));
}

static guint64 get64(const guint8 *p)
{
    guint64 v = 0;
    for (int i = 0; i < 8; i++)
        v |= (guint64)p[i] << (8 * i);
    return v;
}

/* Where pipline-card is: next to the program that is running. */
static char *reader_path(void)
{
    char *self = g_file_read_link("/proc/self/exe", NULL);
    char *dir = self ? g_path_get_dirname(self) : NULL;
    char *out = dir ? g_build_filename(dir, "pipline-card", NULL) : NULL;
    g_free(self);
    g_free(dir);
    return out;
}

static void card_stop_reader(Card *c)
{
    if (c->to) {
        /* A length of nought asks it to stop, which is tidier than a signal. */
        guint8 req[12] = { 0 };
        g_output_stream_write_all(c->to, req, sizeof req, NULL, NULL, NULL);
        g_output_stream_close(c->to, NULL, NULL);
    }
    g_clear_object(&c->to);
    g_clear_object(&c->from);
    if (c->pid) {
        g_spawn_close_pid(c->pid);
        c->pid = 0;
    }
}

void card_close(Card *c)
{
    if (!c)
        return;
    card_stop_reader(c);
    g_clear_object(&c->file);
    g_clear_pointer(&c->used, g_array_unref);
    g_mutex_clear(&c->lock);
    g_free(c->path);
    g_free(c);
}

/* --- reading, on the task thread ----------------------------------------- */

/*
 * One megabyte at a time, which is what pipline-card will answer with. A
 * directory is 32 KB and the biggest CP/M file is 8 MB, so this is only ever a
 * handful of turns.
 */
#define CHUNK (1024u * 1024u)

static gboolean read_once(Card *c, guint64 offset, void *buf, gsize n, GError **error)
{
    if (c->size && (offset > c->size || n > c->size - offset)) {
        g_set_error(error, CARD_ERROR, CARD_FAILED, "That is past the end of the card.");
        return FALSE;
    }
    if (c->file) {
        GError *e = NULL;
        if (!g_seekable_seek(G_SEEKABLE(c->file), (goffset)offset, G_SEEK_SET, NULL, &e)) {
            g_set_error(error, CARD_ERROR, CARD_FAILED, "Cannot read the card: %s", e->message);
            g_clear_error(&e);
            return FALSE;
        }
        gsize got = 0;
        if (!g_input_stream_read_all(G_INPUT_STREAM(c->file), buf, n, &got, NULL, &e) ||
            got != n) {
            g_set_error(error, CARD_ERROR, CARD_FAILED, "Cannot read the card: %s",
                        e ? e->message : "it ended sooner than expected");
            g_clear_error(&e);
            return FALSE;
        }
        return TRUE;
    }
    if (!c->to || !c->from) {
        g_set_error(error, CARD_ERROR, CARD_NO_ACCESS, "The card is no longer open.");
        return FALSE;
    }
    guint8 *p = buf;
    while (n) {
        guint32 want = n > CHUNK ? CHUNK : (guint32)n;
        guint8 req[12];
        put64(req, offset);
        for (int i = 0; i < 4; i++)
            req[8 + i] = (guint8)(want >> (8 * i));
        guint8 ok = 0;
        gsize got = 0;
        if (!g_output_stream_write_all(c->to, req, sizeof req, NULL, NULL, NULL) ||
            !g_output_stream_flush(c->to, NULL, NULL) ||
            !g_input_stream_read_all(c->from, &ok, 1, &got, NULL, NULL) || got != 1 || !ok ||
            !g_input_stream_read_all(c->from, p, want, &got, NULL, NULL) || got != want) {
            g_set_error(error, CARD_ERROR, CARD_FAILED,
                        "The card stopped answering. Check it is still in the reader.");
            return FALSE;
        }
        p += want;
        offset += want;
        n -= want;
    }
    return TRUE;
}

static gboolean read_at(Card *c, guint64 offset, void *buf, gsize n, GError **error)
{
    if (!n)
        return TRUE;
    g_mutex_lock(&c->lock);
    gboolean ok = read_once(c, offset, buf, n, error);
    g_mutex_unlock(&c->lock);
    return ok;
}

static gboolean start_reader(Card *c, GError **error)
{
    char *reader = reader_path();
    if (!reader || !g_file_test(reader, G_FILE_TEST_IS_EXECUTABLE)) {
        g_set_error(error, CARD_ERROR, CARD_FAILED,
                    "The card reading helper is missing. Run make, or install.sh, and try again.");
        g_free(reader);
        return FALSE;
    }
    char *argv[] = { (char *)"pkexec", reader, c->path, NULL };
    int in = -1, out = -1;
    GError *e = NULL;
    gboolean ok = g_spawn_async_with_pipes(NULL, argv, NULL, G_SPAWN_SEARCH_PATH,
                                           NULL, NULL, &c->pid, &in, &out, NULL, &e);
    g_free(reader);
    if (!ok) {
        g_set_error(error, CARD_ERROR, CARD_FAILED,
                    "Cannot ask for permission to read the card: %s", e->message);
        g_clear_error(&e);
        return FALSE;
    }
    c->to = g_unix_output_stream_new(in, TRUE);
    c->from = g_unix_input_stream_new(out, TRUE);

    /*
     * Nothing comes back until the password box has been answered, and nothing
     * comes back at all if it is cancelled, so a short read here is what a
     * cancel looks like from this end.
     */
    guint8 head[16];
    gsize got = 0;
    if (!g_input_stream_read_all(c->from, head, sizeof head, &got, NULL, NULL) ||
        got != sizeof head || memcmp(head, "PIPCARD1", 8) != 0) {
        card_stop_reader(c);
        g_set_error(error, CARD_ERROR, CARD_NO_ACCESS,
                    "The card was not opened. Reading it needs permission, so the password box "
                    "has to be answered.");
        return FALSE;
    }
    c->size = get64(head + 8);
    return TRUE;
}

/*
 * Read every directory on the card and note which slices have one. A directory
 * is 32 KB, so this is 2 MB for a 64 slice card, once, when it is opened. That
 * buys a slice chooser that offers what is actually on the card.
 */
static gboolean survey(Card *c, GCancellable *cancel, GError **error)
{
    gsize n = card_dir_size(&c->layout);
    guint8 *dir = g_malloc(n);
    c->used = g_array_new(FALSE, FALSE, sizeof(guint32));
    gboolean ok = TRUE;
    for (guint32 i = 0; i < c->layout.slices; i++) {
        if (g_cancellable_is_cancelled(cancel)) {
            g_set_error(error, CARD_ERROR, CARD_CANCELLED, "Stopped.");
            ok = FALSE;
            break;
        }
        if (!(ok = read_at(c, card_dir_at(&c->layout, i), dir, n, error)))
            break;
        guint junk = 0;
        GPtrArray *files = card_parse_dir(dir, n, &junk);
        g_ptr_array_unref(files);
        if (card_dir_is_cpm(n, junk))
            g_array_append_val(c->used, i);
    }
    g_free(dir);
    return ok;
}

/* --- open --------------------------------------------------------------- */

typedef struct {
    char *path;
    Card *card;
    CardOpened done;
    gpointer user;
} OpenJob;

static Card *open_card(const char *path, GCancellable *cancel, GError **error)
{
    Card *c = g_new0(Card, 1);
    c->path = g_strdup(path);
    g_mutex_init(&c->lock);

    GStatBuf st;
    if (g_stat(path, &st) != 0) {
        g_set_error(error, CARD_ERROR, CARD_FAILED, "%s is not there.", path);
        card_close(c);
        return NULL;
    }
    c->device = S_ISBLK(st.st_mode);

    if (c->device) {
        if (!start_reader(c, error)) {
            card_close(c);
            return NULL;
        }
    } else {
        /* An image of a card. Nobody needs permission for a file of their own. */
        GFile *f = g_file_new_for_path(path);
        GError *e = NULL;
        c->file = g_file_read(f, NULL, &e);
        g_object_unref(f);
        if (!c->file) {
            g_set_error(error, CARD_ERROR, CARD_FAILED, "Cannot read %s: %s", path, e->message);
            g_clear_error(&e);
            card_close(c);
            return NULL;
        }
        c->size = (guint64)st.st_size;
    }

    guint8 first[CARD_SECTOR];
    if (!read_at(c, 0, first, sizeof first, error)) {
        card_close(c);
        return NULL;
    }
    card_layout(first, sizeof first, c->size, &c->layout);
    if (!c->layout.slices) {
        g_set_error(error, CARD_ERROR, CARD_FAILED,
                    "There is no room for a CP/M slice on %s. It may not be a RomWBW card.",
                    path);
        card_close(c);
        return NULL;
    }
    if (!survey(c, cancel, error)) {
        card_close(c);
        return NULL;
    }
    if (!c->used->len) {
        g_set_error(error, CARD_ERROR, CARD_FAILED,
                    "No slice on %s has a CP/M directory. It may not be a RomWBW card, or no "
                    "slice has been through CLRDIR yet.", path);
        card_close(c);
        return NULL;
    }
    return c;
}

static void open_thread(GTask *task, gpointer src, gpointer data, GCancellable *cancel)
{
    OpenJob *j = data;
    (void)src;
    GError *e = NULL;
    j->card = open_card(j->path, cancel, &e);
    if (e)
        g_task_return_error(task, e);
    else
        g_task_return_boolean(task, TRUE);
}

static void open_landed(GObject *src, GAsyncResult *result, gpointer data)
{
    OpenJob *j = data;
    (void)src;
    GError *e = NULL;
    g_task_propagate_boolean(G_TASK(result), &e);
    j->done(j->card, e, j->user);
    g_clear_error(&e);
    g_free(j->path);
    g_free(j);
}

void card_open_async(const char *path, CardOpened done, gpointer user)
{
    OpenJob *j = g_new0(OpenJob, 1);
    j->path = g_strdup(path);
    j->done = done;
    j->user = user;
    GTask *task = g_task_new(NULL, fresh(), open_landed, j);
    g_task_set_task_data(task, j, NULL);
    g_task_run_in_thread(task, open_thread);
    g_object_unref(task);
}

/* --- list a slice -------------------------------------------------------- */

typedef struct {
    Card *card;
    guint32 slice;
    GPtrArray *files;
    guint junk;
    CardListed done;
    gpointer user;
} ListJob;

static void list_thread(GTask *task, gpointer src, gpointer data, GCancellable *cancel)
{
    ListJob *j = data;
    (void)src;
    (void)cancel;
    const CardLayout *l = &j->card->layout;
    gsize n = card_dir_size(l);
    guint8 *dir = g_malloc(n);
    GError *e = NULL;
    if (read_at(j->card, card_dir_at(l, j->slice), dir, n, &e))
        j->files = card_parse_dir(dir, n, &j->junk);
    g_free(dir);
    if (e)
        g_task_return_error(task, e);
    else
        g_task_return_boolean(task, TRUE);
}

static void list_landed(GObject *src, GAsyncResult *result, gpointer data)
{
    ListJob *j = data;
    (void)src;
    GError *e = NULL;
    g_task_propagate_boolean(G_TASK(result), &e);
    j->done(j->files, j->junk, e, j->user);
    g_clear_error(&e);
    g_clear_pointer(&j->files, g_ptr_array_unref);
    g_free(j);
}

void card_list_async(Card *c, guint32 slice, CardListed done, gpointer user)
{
    ListJob *j = g_new0(ListJob, 1);
    j->card = c;
    j->slice = slice;
    j->done = done;
    j->user = user;
    GTask *task = g_task_new(NULL, fresh(), list_landed, j);
    g_task_set_task_data(task, j, NULL);
    g_task_run_in_thread(task, list_thread);
    g_object_unref(task);
}

/* --- fetch one file ------------------------------------------------------ */

typedef struct {
    Card *card;
    guint32 slice;
    char *name;
    int records;
    GArray *blocks;
    GBytes *data;
    CardProgress progress;
    CardFetched done;
    gpointer user;
    gsize did, total;                   /* for the progress callback */
} FetchJob;

/*
 * Progress has to cross to the main thread, and the two rules below are what
 * stop it arriving after the job it belongs to has gone. Getting either wrong
 * crashes on the first copy, which is how it was found.
 *
 * It carries the callback and the user pointer **by value**, not a pointer to
 * the FetchJob. fetch_landed frees that job, so a tick still in the queue
 * holding a pointer to it would be reading freed memory.
 */
typedef struct {
    CardProgress progress;
    gpointer user;
    gsize done, total;
} Tick;

static gboolean tick(gpointer data)
{
    Tick *t = data;
    t->progress(t->done, t->total, t->user);
    g_free(t);
    return G_SOURCE_REMOVE;
}

static void say_progress(FetchJob *j, gsize done, gsize total)
{
    if (!j->progress)
        return;
    Tick *t = g_new0(Tick, 1);
    t->progress = j->progress;
    t->user = j->user;
    t->done = done;
    t->total = total;
    /*
     * At the same priority a GTask finishes at, so the two stay in the order
     * they were queued and no progress can arrive after the done callback.
     * g_idle_add would put this at idle priority, below the completion, so the
     * window would be told a copy had finished and then told how it was getting
     * on, with its own bookkeeping already freed. The serial side gets this
     * ordering for nothing, because every message there goes through one queue.
     */
    g_idle_add_full(G_PRIORITY_DEFAULT, tick, t, NULL);
}

static void fetch_thread(GTask *task, gpointer src, gpointer data, GCancellable *cancel)
{
    FetchJob *j = data;
    (void)src;
    const CardLayout *l = &j->card->layout;
    /*
     * Whole 128 byte records, because that is all CP/M records: there is no
     * byte length anywhere, so the padding at the end of the last record cannot
     * be told from data. cpmtools trims trailing zeros and so hands back a
     * slightly shorter file. Whole records is what XM gives over the serial
     * port, and the same file copied the two ways has to come out the same.
     */
    gsize want = (gsize)j->records * 128;
    GByteArray *out = g_byte_array_new();
    GError *e = NULL;
    guint8 block[CARD_BLOCK];

    for (guint i = 0; i < j->blocks->len && out->len < want; i++) {
        if (g_cancellable_is_cancelled(cancel)) {
            g_set_error(&e, CARD_ERROR, CARD_CANCELLED, "Stopped.");
            break;
        }
        guint16 b = g_array_index(j->blocks, guint16, i);
        if (!b)
            continue;                   /* a hole: CP/M leaves these in sparse files */
        if (!read_at(j->card, card_block_at(l, j->slice, b), block, sizeof block, &e))
            break;
        gsize take = MIN((gsize)CARD_BLOCK, want - out->len);
        g_byte_array_append(out, block, (guint)take);
        say_progress(j, out->len, want);
    }
    if (e) {
        g_byte_array_unref(out);
        g_task_return_error(task, e);
        return;
    }
    j->data = g_byte_array_free_to_bytes(out);
    g_task_return_boolean(task, TRUE);
}

static void fetch_landed(GObject *src, GAsyncResult *result, gpointer data)
{
    FetchJob *j = data;
    (void)src;
    GError *e = NULL;
    g_task_propagate_boolean(G_TASK(result), &e);
    j->done(j->data, e, j->user);
    g_clear_error(&e);
    g_clear_pointer(&j->data, g_bytes_unref);
    g_array_unref(j->blocks);
    g_free(j->name);
    g_free(j);
}

void card_fetch_async(Card *c, guint32 slice, const CardFile *f, CardProgress progress,
                      CardFetched done, gpointer user)
{
    FetchJob *j = g_new0(FetchJob, 1);
    j->card = c;
    j->slice = slice;
    j->name = g_strdup(f->name);
    j->records = f->records;
    j->blocks = g_array_ref(f->blocks);
    j->progress = progress;
    j->done = done;
    j->user = user;
    GTask *task = g_task_new(NULL, fresh(), fetch_landed, j);
    g_task_set_task_data(task, j, NULL);
    g_task_run_in_thread(task, fetch_thread);
    g_object_unref(task);
}

/* --- what is in the reader ----------------------------------------------- */

void card_device_free(CardDevice *d)
{
    g_free(d->path);
    g_free(d);
}

static char *sysfs(const char *name, const char *what)
{
    char *path = g_build_filename("/sys/block", name, what, NULL);
    char *body = NULL;
    if (!g_file_get_contents(path, &body, NULL, NULL))
        body = NULL;
    g_free(path);
    return body ? g_strstrip(body) : NULL;
}

static int by_path(gconstpointer a, gconstpointer b)
{
    const CardDevice *x = *(CardDevice *const *)a, *y = *(CardDevice *const *)b;
    return g_strcmp0(x->path, y->path);
}

/*
 * Whole drives that say they are removable. Partitions are left out: RomWBW's
 * slices live inside the card's own partition and card_layout finds it, so the
 * thing to open is the drive itself.
 *
 * Asking the drive, rather than guessing from its name, is what keeps a fixed
 * disk out of the list: all three drives in this PC report 0 for removable.
 *
 * A slot of a multi-slot reader with no card in it is removable as well, and
 * reads as a drive of nought sectors. Offering those as cards is no use to
 * anybody, so a drive with no size is left out. A reader that wrongly reports
 * neither would show nothing, which is why an image file can also be opened.
 */
GPtrArray *card_devices(void)
{
    GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)card_device_free);
    GDir *d = g_dir_open("/sys/block", 0, NULL);
    for (const char *name; d && (name = g_dir_read_name(d));) {
        char *flag = sysfs(name, "removable");
        gboolean removable = flag && !strcmp(flag, "1");
        g_free(flag);
        if (!removable)
            continue;
        /* Always 512 byte sectors here, whatever the drive's own size is. */
        char *count = sysfs(name, "size");
        guint64 sectors = count ? g_ascii_strtoull(count, NULL, 10) : 0;
        g_free(count);
        if (!sectors)
            continue;                   /* an empty slot, not a card */
        CardDevice *c = g_new0(CardDevice, 1);
        c->path = g_strdup_printf("/dev/%s", name);
        c->size = sectors * CARD_SECTOR;
        g_ptr_array_add(out, c);
    }
    if (d)
        g_dir_close(d);
    g_ptr_array_sort(out, by_path);
    return out;
}
