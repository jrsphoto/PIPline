/* arc.c - see arc.h */
#include "arc.h"

#include <archive.h>
#include <archive_entry.h>
#include <string.h>

G_DEFINE_QUARK(arc-error-quark, arc_error)

#define FAIL(error, ...) g_set_error(error, ARC_ERROR, ARC_FAILED, __VA_ARGS__)

#define BLOCK 65536
#define ENTRY_MAX 4096              /* a path longer than this is not a real one */

static GCancellable *stop;

/* --- names --------------------------------------------------------------- */

/*
 * Worth opening, going by the name. libarchive would tell us for certain, but
 * only by opening the file, and this is asked of every row in a list.
 */
gboolean arc_is_archive(const char *name)
{
    static const char *const ends[] = {
        ".zip", ".tar", ".tar.gz", ".tgz", ".tar.bz2", ".tbz", ".tar.xz", ".txz",
        ".gz", ".bz2", ".xz", ".7z", ".lzh", ".lha", ".cab", ".rar", ".iso",
    };
    if (!name)
        return FALSE;
    char *lower = g_ascii_strdown(name, -1);
    gboolean yes = FALSE;
    for (gsize i = 0; i < G_N_ELEMENTS(ends) && !yes; i++)
        yes = g_str_has_suffix(lower, ends[i]);
    g_free(lower);
    return yes;
}

/*
 * The name an entry may be written under, or NULL.
 *
 * An archive is somebody else's file, so a name in it is not trusted: it can be
 * absolute, or climb out with .., or use backslashes. Anything with .. in it is
 * refused outright rather than resolved, which is simpler to be sure about.
 */
char *arc_safe_name(const char *entry)
{
    if (!entry || !*entry || strlen(entry) > ENTRY_MAX || g_path_is_absolute(entry))
        return NULL;
    if (entry[0] && entry[1] == ':')        /* a Windows drive letter */
        return NULL;
    char **parts = g_strsplit_set(entry, "/\\", -1);
    GPtrArray *keep = g_ptr_array_new();
    gboolean bad = FALSE;
    for (char **p = parts; *p && !bad; p++) {
        if (!**p || !strcmp(*p, "."))
            continue;
        if (!strcmp(*p, ".."))
            bad = TRUE;
        else
            g_ptr_array_add(keep, *p);
    }
    char *out = NULL;
    if (!bad && keep->len) {
        g_ptr_array_add(keep, NULL);
        out = g_build_filenamev((char **)keep->pdata);
    }
    g_ptr_array_unref(keep);
    g_strfreev(parts);
    return out;
}

/* --- unpacking ----------------------------------------------------------- */

typedef struct {
    char *path, *folder;
    ArcProgress progress;
    gpointer user;
    int done;
} Work;

static void work_free(Work *w)
{
    g_free(w->path);
    g_free(w->folder);
    g_free(w);
}

/*
 * Progress is reported from the thread, so it goes back through the main loop.
 * It carries the callback and the user pointer by value, and goes in at the
 * priority a GTask finishes at, so that it cannot arrive after the done callback
 * and cannot outlive the Work, which the task frees when it finishes.
 *
 * Nothing here was seen to go wrong, because say_entry is called before the
 * file is written and that write gives the loop time to empty the queue. The
 * same shape in card.c, where the last one was queued with nothing after it,
 * crashed on the first copy off a card. Being right by accident of ordering is
 * not worth keeping when being right costs two lines.
 */
typedef struct {
    ArcProgress progress;
    gpointer user;
    char *name;
    int done;
} Tick;

static gboolean tick(gpointer data)
{
    Tick *t = data;
    t->progress(t->name, t->done, t->user);
    g_free(t->name);
    g_free(t);
    return G_SOURCE_REMOVE;
}

static void say_entry(Work *w, const char *name)
{
    if (!w->progress)
        return;
    Tick *t = g_new0(Tick, 1);
    t->progress = w->progress;
    t->user = w->user;
    t->name = g_strdup(name);
    t->done = w->done;
    g_idle_add_full(G_PRIORITY_DEFAULT, tick, t, NULL);
}

static gboolean write_entry(struct archive *a, const char *path, GError **error)
{
    GFile *f = g_file_new_for_path(path);
    GFileOutputStream *out = g_file_replace(f, NULL, FALSE, G_FILE_CREATE_NONE, NULL, error);
    g_object_unref(f);
    if (!out)
        return FALSE;
    const void *buf;
    size_t n;
    la_int64_t at;
    int r;
    gboolean ok = TRUE;
    while (ok && (r = archive_read_data_block(a, &buf, &n, &at)) == ARCHIVE_OK)
        ok = g_output_stream_write_all(G_OUTPUT_STREAM(out), buf, n, NULL, NULL, error);
    if (ok && r != ARCHIVE_EOF) {
        FAIL(error, "%s", archive_error_string(a));
        ok = FALSE;
    }
    if (ok)
        ok = g_output_stream_close(G_OUTPUT_STREAM(out), NULL, error);
    g_object_unref(out);
    return ok;
}

static void unpack_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source;
    Work *w = data;
    GError *e = NULL;
    struct archive *a = archive_read_new();
    archive_read_support_filter_all(a);
    archive_read_support_format_all(a);
    if (archive_read_open_filename(a, w->path, BLOCK) != ARCHIVE_OK) {
        FAIL(&e, "Cannot open %s: %s", w->path, archive_error_string(a));
        archive_read_free(a);
        g_task_return_error(task, e);
        return;
    }
    struct archive_entry *entry;
    int r;
    while ((r = archive_read_next_header(a, &entry)) == ARCHIVE_OK) {
        if (g_cancellable_set_error_if_cancelled(cancel, &e))
            break;
        const char *raw = archive_entry_pathname(entry);
        char *name = arc_safe_name(raw);
        if (!name) {
            /* "./" and the like are ordinary, so only a real file is worth a word.
             * Either way the rest of the archive is still fine. */
            if (archive_entry_filetype(entry) == AE_IFREG)
                g_warning("skipped %s, which is not a name this can write",
                          raw ? raw : "an entry");
            continue;
        }
        char *path = g_build_filename(w->folder, name, NULL);
        char *dir = g_path_get_dirname(path);
        g_mkdir_with_parents(dir, 0755);
        g_free(dir);
        mode_t kind = archive_entry_filetype(entry);
        if (kind == AE_IFDIR) {
            g_mkdir_with_parents(path, 0755);
        } else if (kind == AE_IFREG) {
            say_entry(w, name);
            if (write_entry(a, path, &e)) {
                w->done++;
            } else {
                g_prefix_error(&e, "%s: ", name);
                g_free(path);
                g_free(name);
                break;
            }
        }
        /* Anything else in there, a link or a device, is left alone. */
        g_free(path);
        g_free(name);
    }
    if (!e && r != ARCHIVE_EOF && r != ARCHIVE_OK)
        FAIL(&e, "%s", archive_error_string(a));
    archive_read_free(a);
    if (!e && !w->done)
        FAIL(&e, "There are no files in %s.", w->path);
    if (e)
        g_task_return_error(task, e);
    else
        g_task_return_int(task, w->done);
}

static void unpacked(GObject *source, GAsyncResult *result, gpointer user)
{
    (void)source;
    Work *w = g_task_get_task_data(G_TASK(result));
    ArcDone done = user;
    GError *e = NULL;
    g_task_propagate_int(G_TASK(result), &e);
    done(e ? NULL : w->folder, e, w->user);
    g_clear_error(&e);
}

void arc_unpack(const char *path, const char *folder, ArcProgress progress, ArcDone done,
                gpointer user)
{
    if (!stop || g_cancellable_is_cancelled(stop)) {
        g_clear_object(&stop);
        stop = g_cancellable_new();
    }
    Work *w = g_new0(Work, 1);
    w->path = g_strdup(path);
    w->folder = g_strdup(folder);
    w->progress = progress;
    w->user = user;
    GTask *task = g_task_new(NULL, stop, unpacked, done);
    g_task_set_task_data(task, w, (GDestroyNotify)work_free);
    g_task_run_in_thread(task, unpack_thread);
    g_object_unref(task);
}

void arc_cancel(void)
{
    if (stop && !g_cancellable_is_cancelled(stop))
        g_cancellable_cancel(stop);
}
