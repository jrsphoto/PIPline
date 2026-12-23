/*
 * PIPLine - copy files between this PC and a RomWBW CP/M machine.
 *
 * The PC folder is on the left and a CP/M drive is on the right. The terminal
 * below is the machine's serial console. See README.md.
 *
 * Two threads: the window, and a worker that owns the serial port. The window
 * gives the worker keys and jobs. The worker gives everything back with post().
 */
#include "link.h"
#include "web.h"
#include "arc.h"
#include "card.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <gtk/gtk.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vte/vte.h>

#define APP_ID "org.rcbus.PIPLine"
#define PICTURE "/org/rcbus/PIPLine/pipline.png"

/* --- one line in a file list --------------------------------------------- */

#define ROW_TYPE (row_get_type())
G_DECLARE_FINAL_TYPE(Row, row, PIPLINE, ROW, GObject)
struct _Row {
    GObject parent;
    char *name, *path, *notes;
    gint64 size, time;
    gboolean folder, read_only;
    int user;                           /* the CP/M user area. A card row only */
};
G_DEFINE_FINAL_TYPE(Row, row, G_TYPE_OBJECT)

static void row_finalize(GObject *o)
{
    Row *r = PIPLINE_ROW(o);
    g_free(r->name);
    g_free(r->path);
    g_free(r->notes);
    G_OBJECT_CLASS(row_parent_class)->finalize(o);
}
static void row_class_init(RowClass *c) { G_OBJECT_CLASS(c)->finalize = row_finalize; }
static void row_init(Row *r) { (void)r; }

typedef enum { COL_NAME, COL_SIZE, COL_BYTES, COL_DATE, COL_NOTES } Column;

/* --- one of the two file panels ------------------------------------------ */

/*
 * Either panel can show any of these. The bar above it changes to match, and so
 * do the columns, because a CP/M drive has notes and no date while a folder has
 * a date and no notes.
 */
typedef enum { PLACE_PC, PLACE_WEB, PLACE_CPM, PLACE_CARD } PlaceKind;

typedef struct {
    int which;                          /* 0 left, 1 right. Only for the settings keys */
    PlaceKind kind;

    /* Where it is. One of these matters, depending on kind. */
    char *folder;                       /* PLACE_PC */
    char *url;                          /* PLACE_WEB */
    char *drive_letter;                 /* PLACE_CPM, the letter last chosen */
    GPtrArray *drive_list;              /* PLACE_CPM, what the machine offers */
    guint32 slice;                      /* PLACE_CARD, which slice is showing */
    GPtrArray *card_files;              /* PLACE_CARD, CardFile, for their blocks */
    GPtrArray *card_paths;              /* PLACE_CARD, what each chooser row means */

    GtkColumnView *view;
    GListStore *files;
    GtkMultiSelection *pick;
    GtkWidget *menu;                    /* the right-click menu */
    GtkWidget *bars;                    /* holds the two header rows, one showing */
    GtkWidget *path;                    /* the folder and page row */
    GtkDropDown *drives;                /* the CP/M row */
    GtkWidget *refresh;
    GtkDropDown *cards, *slice_pick;    /* the card row */
    GtkWidget *card_refresh;
    GtkDropDown *kind_pick;             /* what this panel is showing */
    GtkWidget *box;                     /* the whole panel: header row and list */
    GtkWidget *up, *browse_b;
    GtkColumnViewColumn *c_size, *c_bytes, *c_date, *c_notes;
    GFileMonitor *watch;
    gboolean filling;                   /* the drive list is being rebuilt, ignore changes */
} Side;

/* --- the worker ---------------------------------------------------------- */

typedef struct {
    char *path, *name;          /* on the PC, and on CP/M */
    gboolean replace;
    int records;                /* size to expect on CP/M after the copy */
} Item;

typedef struct Job Job;
typedef struct Worker Worker;
typedef struct Edit Edit;
struct Job {
    void (*run)(Job *j, Link *l);       /* in the worker */
    void (*done)(Job *j);               /* in the window */
    GError *error;
    GBytes *data;                       /* a file to view */
    char *to;                           /* a new name */
    Drive *drive;
    char want;                          /* drive letter to show */
    Side *side;                         /* the panel it is for */
    gboolean quiet, convert, cancelled, came_back;
    char *folder;
    GPtrArray *drives, *files, *items;
    int good;
    GString *bad;
    Worker *worker;                     /* these two are for on_progress */
    char *label;
    char *line;                         /* one line to type at the machine */
    BootItem *boot;                     /* what to start */
    GPtrArray *found;                   /* what the loader says it can start */
    Edit *edit;                         /* the Editing window that asked, if any */
};

struct Worker {
    int number;                 /* tells an old worker's messages from a new one's */
    char *port;
    GThread *thread;
    GAsyncQueue *keys, *jobs;
    gint quit;                  /* atomic */
    GMutex lock;                /* for link, which the window uses only to cancel */
    Link *link;
    Where said;                 /* what the window was last told, so it is not told twice */
    char *said_app;
    gint64 looked;
};

/* Everything the window has. */
static struct {
    GtkWindow *window;
    GtkDropDown *ports, *rows;
    GtkWidget *connect, *takeover, *convert, *cancel, *bar, *status;
    GtkWidget *side_label, *del, *ren, *view, *edit, *mkdir, *type_in, *send, *get;
    Side side[2];
    int active;                         /* the panel used last, 0 or 1 */
    GtkWidget *panes, *split, *term_area, *term, *term_size;
    char **port_names;
    char *temp;                         /* where fetched copies go for this session */
    Card *card;                         /* the open card, shared by both panels */
    char *card_path;                    /* what it was opened from */
    GPtrArray *edits;                   /* Edit, one per Editing window on screen */
    GKeyFile *settings;
    Worker *worker;
    int worker_number;
    gboolean connected, busy, filling;
    guint reload_timer, fit_timer;
    GtkCssProvider *look_css;
    GtkWidget *look_window;
    gboolean filling_look;
    /* the command box */
    GtkWidget *cmd, *cmd_go, *past_button, *past_rows;
    GPtrArray *past;                    /* lines typed before, newest first */
    int past_at;                        /* where up and down have walked to */
    gboolean take_keys;                 /* a typed line is running: keys go through */
    FILE *log;                          /* the terminal text, when it is being kept */
    guint hand_over;                    /* timer that gives the terminal the keyboard */
    /* the loader */
    GtkDropDown *boots;
    GtkWidget *boot_go, *boot_setup, *where_label;
    GPtrArray *boot_list;               /* BootItem, saved in the settings */
    GtkWidget *boot_window, *boot_rows;
    Where where;
    char *where_app;
    /* command line */
    char *port_option;
    gboolean no_connect;
} app;

typedef enum { MSG_TEXT, MSG_CONNECTED, MSG_LOST, MSG_PROGRESS, MSG_JOB, MSG_WHERE } MessageKind;
typedef struct {
    MessageKind kind;
    int worker;
    GBytes *bytes;
    char *text;
    gsize done, total;
    Job *job;
    Where where;
} Message;

static void item_free(Item *i)
{
    g_free(i->path);
    g_free(i->name);
    g_free(i);
}

static Job *job_new(void (*run)(Job *, Link *), void (*done)(Job *))
{
    Job *j = g_new0(Job, 1);
    j->run = run;
    j->done = done;
    j->bad = g_string_new(NULL);
    return j;
}

static void job_free(Job *j)
{
    g_clear_error(&j->error);
    g_clear_pointer(&j->data, g_bytes_unref);
    g_free(j->to);
    drive_free(j->drive);
    g_free(j->folder);
    g_free(j->label);
    g_clear_pointer(&j->drives, g_ptr_array_unref);
    g_clear_pointer(&j->files, g_ptr_array_unref);
    g_clear_pointer(&j->items, g_ptr_array_unref);
    g_free(j->line);
    g_clear_pointer(&j->boot, boot_item_free);
    g_clear_pointer(&j->found, g_ptr_array_unref);
    g_string_free(j->bad, TRUE);
    g_free(j);
}

static gboolean deliver(gpointer data);

static void message_free(gpointer data)
{
    Message *m = data;
    if (m->bytes)
        g_bytes_unref(m->bytes);
    if (m->job)
        job_free(m->job);
    g_free(m->text);
    g_free(m);
}

static void post(Worker *w, Message m)
{
    m.worker = w->number;
    g_idle_add_full(G_PRIORITY_DEFAULT, deliver, g_memdup2(&m, sizeof m), message_free);
}

static void on_text(const guint8 *data, gsize len, gpointer user)
{
    post(user, (Message){ .kind = MSG_TEXT, .bytes = g_bytes_new(data, len) });
}

/* What the user typed, for link_run to pass on while it waits. */
static GBytes *typed_key(gpointer user)
{
    return g_async_queue_try_pop(((Worker *)user)->keys);
}

static void on_progress(gsize done, gsize total, gpointer user)
{
    Job *j = user;
    post(j->worker, (Message){ .kind = MSG_PROGRESS, .text = g_strdup(j->label),
                               .done = done, .total = total });
}

/* Tell the window where the machine is, when that changes. */
static void report_where(Worker *w, Link *l)
{
    Where now = link_where(l);
    const char *app_name = link_app(l);
    if (now == w->said && !g_strcmp0(app_name, w->said_app))
        return;
    w->said = now;
    g_free(w->said_app);
    w->said_app = g_strdup(app_name);
    post(w, (Message){ .kind = MSG_WHERE, .where = now, .text = g_strdup(app_name) });
}

static void worker_step(Worker *w, Link *l)
{
    Job *j = g_async_queue_try_pop(w->jobs);
    if (j) {
        j->worker = w;
        j->run(j, l);
        /* Cancel stops this job, not every job after it. Some run functions clear
         * it earlier, so that the listing they do afterwards still happens. */
        link_cancel(l, FALSE);
        report_where(w, l);
        post(w, (Message){ .kind = MSG_JOB, .job = j });
        return;
    }
    GBytes *key = g_async_queue_try_pop(w->keys);
    if (key) {
        gsize n;
        const void *p = g_bytes_get_data(key, &n);
        link_write(l, p, n);
        g_bytes_unref(key);
        g_usleep(3000);
        link_touched(l);            /* the drive letters can change through anything typed */
    }
    if (link_poll(l))
        link_touched(l);
    /* Working this out means looking over the whole screen, so not every turn. */
    gint64 t = g_get_monotonic_time();
    if (t - w->looked > 200000) {
        w->looked = t;
        report_where(w, l);
    }
}

static gpointer worker_main(gpointer data)
{
    Worker *w = data;
    GError *e = NULL;
    Link *l = link_open(w->port, on_text, w, &e);
    if (!l) {
        post(w, (Message){ .kind = MSG_LOST, .text = g_strdup(e->message) });
        g_error_free(e);
        return NULL;
    }
    link_set_keys(l, typed_key, w);
    g_mutex_lock(&w->lock);
    w->link = l;
    g_mutex_unlock(&w->lock);
    post(w, (Message){ .kind = MSG_CONNECTED });
    while (!g_atomic_int_get(&w->quit) && !link_dead(l))
        worker_step(w, l);
    if (link_dead(l))
        post(w, (Message){ .kind = MSG_LOST, .text = g_strdup(link_dead(l)) });
    g_mutex_lock(&w->lock);
    w->link = NULL;
    g_mutex_unlock(&w->lock);
    link_close(l);
    return NULL;
}

static void worker_cancel(Worker *w)
{
    g_mutex_lock(&w->lock);
    if (w->link)
        link_cancel(w->link, TRUE);
    g_mutex_unlock(&w->lock);
}

static Worker *worker_start(const char *port)
{
    Worker *w = g_new0(Worker, 1);
    w->number = ++app.worker_number;
    w->port = g_strdup(port);
    w->keys = g_async_queue_new_full((GDestroyNotify)g_bytes_unref);
    w->jobs = g_async_queue_new_full((GDestroyNotify)job_free);
    g_mutex_init(&w->lock);
    w->thread = g_thread_new("serial", worker_main, w);
    return w;
}

static void worker_stop(Worker *w)
{
    g_atomic_int_set(&w->quit, 1);
    worker_cancel(w);
    g_thread_join(w->thread);
    g_async_queue_unref(w->keys);
    g_async_queue_unref(w->jobs);
    g_mutex_clear(&w->lock);
    g_free(w->port);
    g_free(w->said_app);
    g_free(w);
}

/* Every tooltip goes through here, so Config can turn them all off. */
static gboolean tips_on = TRUE;

static void set_tip(GtkWidget *w, const char *text)
{
    g_object_set_data_full(G_OBJECT(w), "tip", g_strdup(text), g_free);
    gtk_widget_set_tooltip_text(w, tips_on ? text : NULL);
}

static void retip(GtkWidget *w)
{
    const char *text = g_object_get_data(G_OBJECT(w), "tip");
    if (text)
        gtk_widget_set_tooltip_text(w, tips_on ? text : NULL);
    for (GtkWidget *c = gtk_widget_get_first_child(w); c; c = gtk_widget_get_next_sibling(c))
        retip(c);
}

static void show_tips(gboolean on)
{
    tips_on = on;
    GListModel *all = gtk_window_get_toplevels();
    for (guint i = 0; i < g_list_model_get_n_items(all); i++) {
        GtkWidget *w = g_list_model_get_item(all, i);
        retip(w);
        g_object_unref(w);
    }
}

static GtkWidget *hbox(void) { return gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6); }
static GtkWidget *vbox(void) { return gtk_box_new(GTK_ORIENTATION_VERTICAL, 6); }
static void add(GtkWidget *box, GtkWidget *child) { gtk_box_append(GTK_BOX(box), child); }
static GtkWidget *button(const char *label, const char *tip, GCallback clicked);
static void set_url(Side *s, const char *url);
static gboolean open_in_editor(const char *path, const char *name);
static void edits_sensitive(gboolean on);
static void unpack_row(Side *s, Row *r);
static void send_rules(void);
static void unpack_clicked(void);
static void set_busy(gboolean on, const char *message);
static void show_place(Side *s, PlaceKind want);
static const char *temp_folder(void);
static gboolean confirm(const char *title, const char *text, GPtrArray *names, const char *yes);
static gboolean can_copy(Side *from, Side *to);
static gboolean needs_fetch(Side *s);
static void save_sides(void);
static void load_sides(void);

/* --- messages to the user ------------------------------------------------ */

static void say(const char *text) { gtk_label_set_text(GTK_LABEL(app.status), text); }

/* The panel used last. The middle buttons act on it. */
static Side *here(void) { return &app.side[app.active]; }

/*
 * Show the header row and the columns that suit what this panel holds. A drive
 * and a card have notes and an exact byte count; a folder has a date and a
 * rounded size; a web page has neither, because the page does not say.
 */
static void make_menu(Side *s);

static void place_shown(Side *s)
{
    if (!s->bars)
        return;                         /* the panel is still being built */
    gboolean cpm = s->kind == PLACE_CPM, card = s->kind == PLACE_CARD;
    gtk_stack_set_visible_child_name(GTK_STACK(s->bars),
                                     cpm ? "drive" : card ? "card" : "files");
    /* A card holds CP/M files, so it shows what a drive shows: exact bytes, and
     * notes, which is also where its user area goes. */
    gtk_column_view_column_set_visible(s->c_size, s->kind == PLACE_PC);
    gtk_column_view_column_set_visible(s->c_bytes, cpm || card);
    gtk_column_view_column_set_visible(s->c_date, s->kind == PLACE_PC);
    gtk_column_view_column_set_visible(s->c_notes, cpm || card);
    /* Setting this fires its own signal, which would send us round again. */
    s->filling = TRUE;
    gtk_drop_down_set_selected(s->kind_pick, s->kind);
    s->filling = FALSE;
    make_menu(s);
}

static void complain(const char *text)
{
    say(text);
    GtkAlertDialog *d = gtk_alert_dialog_new("PIPLine");
    gtk_alert_dialog_set_detail(d, text);
    gtk_alert_dialog_show(d, app.window);
    g_object_unref(d);
}

typedef struct {
    GMainLoop *loop;
    int answer;
} Question;

static void answered(GObject *dialog, GAsyncResult *result, gpointer user)
{
    Question *q = user;
    q->answer = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(dialog), result, NULL);
    g_main_loop_quit(q->loop);
}

enum { ANSWER_CANCEL, ANSWER_SKIP, ANSWER_YES };

/* Ask about some files, and wait for the answer. */
static int ask(const char *title, const char *text, GPtrArray *names, const char *yes)
{
    const char *buttons[] = { "Cancel", "Skip these", yes, NULL };
    GString *detail = g_string_new(text);
    g_string_append_c(detail, '\n');
    for (guint i = 0; i < names->len && i < 15; i++)
        g_string_append_printf(detail, "\n%s", (char *)names->pdata[i]);
    if (names->len > 15)
        g_string_append_printf(detail, "\nand %u more", names->len - 15);
    GtkAlertDialog *d = gtk_alert_dialog_new("%s", title);
    gtk_alert_dialog_set_detail(d, detail->str);
    gtk_alert_dialog_set_buttons(d, buttons);
    gtk_alert_dialog_set_cancel_button(d, ANSWER_CANCEL);
    gtk_alert_dialog_set_default_button(d, ANSWER_CANCEL);
    Question q = { g_main_loop_new(NULL, FALSE), ANSWER_CANCEL };
    gtk_alert_dialog_choose(d, app.window, NULL, answered, &q);
    g_main_loop_run(q.loop);
    g_main_loop_unref(q.loop);
    g_object_unref(d);
    g_string_free(detail, TRUE);
    return CLAMP(q.answer, ANSWER_CANCEL, ANSWER_YES);
}

/* --- what is chosen, and which buttons work ------------------------------ */

/* The panel showing the machine, or NULL when neither is. */
static Side *cpm_panel(void)
{
    for (int i = 0; i < 2; i++)
        if (app.side[i].kind == PLACE_CPM)
            return &app.side[i];
    return NULL;
}

static Drive *side_drive(Side *s)
{
    if (!s || s->kind != PLACE_CPM)
        return NULL;
    guint i = gtk_drop_down_get_selected(s->drives);
    return s->drive_list && i < s->drive_list->len ? s->drive_list->pdata[i] : NULL;
}

static Drive *chosen_drive(void) { return side_drive(cpm_panel()); }

/* The chosen rows, without folders. Free with g_ptr_array_unref. */
static GPtrArray *chosen(GtkMultiSelection *pick)
{
    GPtrArray *out = g_ptr_array_new_with_free_func(g_object_unref);
    GtkBitset *set = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(pick));
    for (guint64 i = 0; i < gtk_bitset_get_size(set); i++) {
        Row *r = g_list_model_get_item(G_LIST_MODEL(pick), gtk_bitset_get_nth(set, i));
        if (r && !r->folder)
            g_ptr_array_add(out, r);
        else if (r)
            g_object_unref(r);
    }
    gtk_bitset_unref(set);
    return out;
}

/* How many rows are selected, folders included. */
static guint picked_count(GtkMultiSelection *pick)
{
    GtkBitset *set = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(pick));
    guint n = gtk_bitset_get_size(set);
    gtk_bitset_unref(set);
    return n;
}

/* The one selected row, folder or not, or NULL. */
static Row *picked_one(GtkMultiSelection *pick)
{
    GtkBitset *set = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(pick));
    Row *r = gtk_bitset_get_size(set) == 1
                 ? g_list_model_get_item(G_LIST_MODEL(pick), gtk_bitset_get_nth(set, 0))
                 : NULL;
    gtk_bitset_unref(set);
    return r;
}

static gboolean any_chosen(GtkMultiSelection *pick)
{
    GPtrArray *a = chosen(pick);
    gboolean any = a->len > 0;
    g_ptr_array_unref(a);
    return any;
}

/* What a panel holds, in words, for the copy buttons and the label. */
static char *place_name(Side *s)
{
    if (s->kind == PLACE_CPM) {
        Drive *d = side_drive(s);
        return d ? g_strdup_printf("%c:", d->letter) : g_strdup("the machine");
    }
    if (s->kind == PLACE_WEB)
        return g_strdup("the page");
    if (s->kind == PLACE_CARD)
        return app.card ? g_strdup_printf("slice %u", s->slice) : g_strdup("the card");
    char *base = s->folder ? g_path_get_basename(s->folder) : NULL;
    return base && *base ? base : (g_free(base), g_strdup("this PC"));
}

/* The copy buttons name where the files would land, so the way is never a guess. */
static void set_copy_label(GtkWidget *b, Side *from, Side *to, gboolean rightwards)
{
    char *where = place_name(to), *mine = place_name(from);
    /* Both panels can hold the same sort of thing, two drives with no letter
     * chosen being the plainest case, and then naming it says nothing. */
    if (!strcmp(where, mine)) {
        g_free(where);
        where = g_strdup(to->which ? "the right list" : "the left list");
    }
    g_free(mine);
    char *text = rightwards ? g_strdup_printf("Copy to %s  \xe2\x86\x92", where)
                            : g_strdup_printf("\xe2\x86\x90  Copy to %s", where);
    gtk_button_set_label(GTK_BUTTON(b), text);
    gtk_widget_set_sensitive(b, can_copy(from, to));
    g_free(text);
    g_free(where);
}

static void update_buttons(void)
{
    gboolean ready = app.connected && !app.busy;
    Drive *d = chosen_drive();
    gtk_widget_set_sensitive(GTK_WIDGET(app.ports), !app.worker);
    gtk_button_set_label(GTK_BUTTON(app.connect), app.worker ? "Disconnect" : "Connect");
    gtk_widget_set_sensitive(app.connect, !app.busy);
    gtk_widget_set_sensitive(app.takeover, ready);
    /* A panel's drive controls only matter while that panel shows the machine. */
    for (int i = 0; i < 2; i++) {
        Side *p = &app.side[i];
        gboolean mine = p->kind == PLACE_CPM;
        gtk_widget_set_sensitive(p->refresh, mine && ready);
        gtk_widget_set_sensitive(GTK_WIDGET(p->drives), mine && ready);
        gboolean on_card = p->kind == PLACE_CARD;
        gtk_widget_set_sensitive(GTK_WIDGET(p->cards), on_card && !app.busy);
        gtk_widget_set_sensitive(GTK_WIDGET(p->slice_pick), on_card && !app.busy && app.card);
        gtk_widget_set_sensitive(p->card_refresh, on_card && !app.busy);
        gtk_widget_set_sensitive(GTK_WIDGET(p->kind_pick), !app.busy);
        gtk_widget_set_sensitive(p->browse_b, !app.busy);
    }
    set_copy_label(app.send, &app.side[0], &app.side[1], TRUE);
    set_copy_label(app.get, &app.side[1], &app.side[0], FALSE);
    Row *one = picked_one(here()->pick);
    gtk_widget_set_sensitive(app.type_in,
                             ready && here()->kind != PLACE_CPM && one && !one->folder);
    gtk_widget_set_visible(app.bar, app.busy);
    gtk_widget_set_visible(app.cancel, app.busy);

    /* Where the machine is, and what can be started on it. */
    char *where = app.connected ? link_where_text(app.where, app.where_app)
                                : g_strdup("Not connected");
    gtk_label_set_text(GTK_LABEL(app.where_label), where);
    g_free(where);
    gtk_widget_set_sensitive(app.cmd, ready);
    gtk_widget_set_sensitive(app.cmd_go, ready);
    gboolean have_targets = app.boot_list && app.boot_list->len > 0;
    gtk_widget_set_sensitive(GTK_WIDGET(app.boots), have_targets);
    gtk_widget_set_sensitive(app.boot_go, ready && have_targets);
    if (app.boot_setup)
        gtk_widget_set_sensitive(app.boot_setup, ready);

    /* Delete, Rename and View work on the list that was used last. */
    guint n_here = picked_count(here()->pick);
    GPtrArray *files = chosen(here()->pick);
    gboolean locked = FALSE;
    for (guint i = 0; i < files->len; i++)
        locked |= ((Row *)files->pdata[i])->read_only;
    gboolean can_del, can_ren, can_view;
    if (here()->kind == PLACE_CPM) {
        gboolean writable = ready && d && !drive_is_rom(d) && !locked;
        can_del = writable && files->len;
        can_ren = writable && files->len == 1 && n_here == 1;
        can_view = ready && d && files->len == 1 && n_here == 1;
    } else if (needs_fetch(here())) {
        /* A page and a card can be read, not changed. View fetches a copy first. */
        can_del = can_ren = FALSE;
        can_view = files->len == 1 && n_here == 1 &&
                   (here()->kind == PLACE_WEB || app.card != NULL);
    } else {
        can_del = files->len > 0;
        can_ren = n_here == 1;
        can_view = files->len == 1 && n_here == 1;
    }
    char *mine = place_name(here());
    char *label = g_strdup_printf("Selected on %s", mine);
    gtk_label_set_text(GTK_LABEL(app.side_label), label);
    g_free(label);
    g_free(mine);
    g_ptr_array_unref(files);
    gtk_widget_set_sensitive(app.del, can_del);
    set_tip(app.del, here()->kind == PLACE_CPM && locked
        ? "A read only file is selected. CP/M will not erase or rename it."
        : "PC files go to the Trash. CP/M files are erased for good. Key: Delete");
    gtk_widget_set_sensitive(app.ren, can_ren);
    gtk_widget_set_sensitive(app.view, can_view);
    gboolean can_edit = n_here == 1 && one && !one->folder &&
                        (here()->kind == PLACE_PC ||
                         (here()->kind == PLACE_CPM && can_ren));
    gtk_widget_set_sensitive(app.edit, can_edit);
    set_tip(app.edit, here()->kind == PLACE_CPM
        ? "Brings a copy of the file over, opens it in your editor, and offers to send it back. "
          "Settings can name which program; otherwise the desktop decides."
        : "Opens a file on this PC in your editor. Settings can name which program; otherwise "
          "the desktop decides.");
    edits_sensitive(ready);
    gboolean can_unpack = here()->kind != PLACE_CPM && !app.busy && n_here == 1 && one &&
                          !one->folder && arc_is_archive(one->name);
    gtk_widget_set_sensitive(app.mkdir, here()->kind == PLACE_PC);
    g_clear_object(&one);
    GActionMap *m = G_ACTION_MAP(g_application_get_default());
    static const char *const names[] = { "delete", "rename", "view", "newfolder", "copy",
                                        "edit", "unpack" };
    gboolean on[] = { can_del, can_ren, can_view, here()->kind == PLACE_PC,
                      can_copy(here(), &app.side[app.active ? 0 : 1]), can_edit, can_unpack };
    for (int i = 0; i < 7; i++)
        g_simple_action_set_enabled(G_SIMPLE_ACTION(g_action_map_lookup_action(m, names[i])), on[i]);
    g_simple_action_set_enabled(G_SIMPLE_ACTION(g_action_map_lookup_action(m, "connect")),
                                !app.worker && !app.busy);
    g_simple_action_set_enabled(G_SIMPLE_ACTION(g_action_map_lookup_action(m, "disconnect")),
                                app.worker && !app.busy);
}

/* --- the PC folder ------------------------------------------------------- */

static void load_folder(Side *s)
{
    GDir *dir = g_dir_open(s->folder, 0, NULL);
    GPtrArray *rows = g_ptr_array_new_with_free_func(g_object_unref);
    for (const char *name; dir && (name = g_dir_read_name(dir));) {
        if (*name == '.')
            continue;
        char *path = g_build_filename(s->folder, name, NULL);
        struct stat st;
        if (stat(path, &st) == 0 && (S_ISDIR(st.st_mode) || S_ISREG(st.st_mode))) {
            Row *r = g_object_new(ROW_TYPE, NULL);
            r->name = g_filename_display_name(name);
            r->path = g_steal_pointer(&path);
            r->folder = S_ISDIR(st.st_mode);
            r->size = st.st_size;
            r->time = st.st_mtime;
            g_ptr_array_add(rows, r);
        }
        g_free(path);
    }
    if (dir)
        g_dir_close(dir);

    /* Keep what was chosen, when a folder is only read again. */
    GHashTable *keep = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GPtrArray *old = chosen(s->pick);
    for (guint i = 0; i < old->len; i++)
        g_hash_table_add(keep, g_strdup(((Row *)old->pdata[i])->path));
    g_ptr_array_unref(old);
    g_list_store_splice(s->files, 0, g_list_model_get_n_items(G_LIST_MODEL(s->files)),
                        rows->pdata, rows->len);
    for (guint i = 0; g_hash_table_size(keep) && i < rows->len; i++) {
        Row *r = g_list_model_get_item(G_LIST_MODEL(s->pick), i);
        if (g_hash_table_contains(keep, r->path))
            gtk_selection_model_select_item(GTK_SELECTION_MODEL(s->pick), i, FALSE);
        g_object_unref(r);
    }
    g_hash_table_unref(keep);
    g_ptr_array_unref(rows);
    update_buttons();
}

static gboolean reload_now(gpointer user)
{
    app.reload_timer = 0;
    load_folder(user);
    return G_SOURCE_REMOVE;
}

/* Read it again shortly, so a burst of changes becomes one reload. */
static void reload_soon(Side *s)
{
    if (!app.reload_timer)
        app.reload_timer = g_timeout_add(300, reload_now, s);
}

static void folder_changed(GFileMonitor *m, GFile *a, GFile *b, GFileMonitorEvent e, gpointer user)
{
    (void)m, (void)a, (void)b, (void)e;
    reload_soon(user);
}

static void set_folder(Side *s, const char *path)
{
    char *full = *path == '~' && (!path[1] || path[1] == '/')
                     ? g_build_filename(g_get_home_dir(), path + 1, NULL)
                     : g_canonicalize_filename(path, s->folder ? s->folder : "/");
    if (g_file_test(full, G_FILE_TEST_IS_DIR)) {
        g_free(s->folder);
        s->folder = g_steal_pointer(&full);
    } else if (!s->folder) {
        s->folder = g_strdup(g_get_home_dir());
    }
    g_free(full);
    g_clear_pointer(&s->url, g_free);
    s->kind = PLACE_PC;
    place_shown(s);
    gtk_editable_set_text(GTK_EDITABLE(s->path), s->folder);
    g_clear_object(&s->watch);
    GFile *f = g_file_new_for_path(s->folder);
    s->watch = g_file_monitor_directory(f, G_FILE_MONITOR_NONE, NULL, NULL);
    g_object_unref(f);
    if (s->watch)
        g_signal_connect(s->watch, "changed", G_CALLBACK(folder_changed), s);
    gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(s->pick));
    load_folder(s);
}

/* An http or https address lists a web page. Anything else is a folder here. */
static void path_entered(GtkEntry *e, gpointer user)
{
    Side *s = user;
    (void)e;
    char *text = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(s->path))));
    if (web_is_url(text))
        set_url(s, text);
    else
        set_folder(s, text);
    g_free(text);
}

static void go_up(GtkButton *b, gpointer user)
{
    Side *s = user;
    (void)b;
    if (s->kind == PLACE_WEB) {
        char *up = web_parent(s->url);
        if (up)
            set_url(s, up);
        g_free(up);
        return;
    }
    char *up = g_path_get_dirname(s->folder);
    set_folder(s, up);
    g_free(up);
}

static void browsed(GObject *dialog, GAsyncResult *result, gpointer user)
{
    GFile *f = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(dialog), result, NULL);
    char *path = f ? g_file_get_path(f) : NULL;
    if (path)
        set_folder(user, path);
    g_free(path);
    g_clear_object(&f);
}

static void browse_side(Side *s)
{
    GtkFileDialog *d = gtk_file_dialog_new();
    GFile *f = g_file_new_for_path(s->folder ? s->folder : g_get_home_dir());
    gtk_file_dialog_set_title(d, "Choose a folder");
    gtk_file_dialog_set_initial_folder(d, f);
    gtk_file_dialog_select_folder(d, app.window, NULL, browsed, s);
    g_object_unref(f);
    g_object_unref(d);
}

/* The File menu's one, which always means the panel used last. */
static void browse(void) { browse_side(here()); }

static void side_opened(GtkColumnView *view, guint position, gpointer user)
{
    Side *s = user;
    (void)view;
    Row *r = g_list_model_get_item(G_LIST_MODEL(s->pick), position);
    if (r && r->folder)
        s->kind == PLACE_WEB ? set_url(s, r->path) : set_folder(s, r->path);
    else if (r && arc_is_archive(r->name))
        unpack_row(s, r);
    else if (r && s->kind == PLACE_PC)
        open_in_editor(r->path, r->name);
    g_clear_object(&r);
}

/* --- jobs: reading drives and files -------------------------------------- */

static void start(const char *message, Job *j)
{
    app.busy = TRUE;
    say(message);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app.bar), 0);
    update_buttons();
    g_async_queue_push(app.worker->jobs, j);
}

static void clear_drives(Side *s)
{
    if (!s)
        return;
    s->filling = TRUE;
    gtk_drop_down_set_model(s->drives, NULL);
    s->filling = FALSE;
    g_clear_pointer(&s->drive_list, g_ptr_array_unref);
    g_list_store_remove_all(s->files);
}

static void show_files(Side *s, GPtrArray *files, const char *message)
{
    Drive *d = side_drive(s);
    if (!d)
        return;
    g_free(s->drive_letter);
    s->drive_letter = g_strdup_printf("%c", d->letter);
    g_list_store_remove_all(s->files);
    for (guint i = 0; i < files->len; i++) {
        CpmFile *f = files->pdata[i];
        Row *r = g_object_new(ROW_TYPE, NULL);
        r->name = g_strdup(f->name);
        r->size = (gint64)f->records * 128;
        r->read_only = f->read_only;
        r->notes = g_strdup(f->read_only && f->system ? "read only, system"
                            : f->read_only            ? "read only"
                            : f->system               ? "system"
                                                      : "");
        g_list_store_append(s->files, r);
        g_object_unref(r);
    }
    char *text = g_strdup_printf("%s%s%u file%s on %c:", message ? message : "",
                                 message ? "  " : "", files->len, files->len == 1 ? "" : "s",
                                 d->letter);
    say(text);
    g_free(text);
    update_buttons();
}

static void run_read_drives(Job *j, Link *l)
{
    j->drives = link_read_drives(l, &j->error);
    if (!j->drives)
        return;
    Drive *d = j->drives->pdata[0];
    for (guint i = 0; i < j->drives->len; i++)
        if (((Drive *)j->drives->pdata[i])->letter == j->want)
            d = j->drives->pdata[i];
    j->drive = drive_copy(d);
    j->files = link_list_files(l, d, &j->error);
}

static void done_read_drives(Job *j)
{
    if (j->error) {
        /* On connect, the machine could be off or in a program. Just say so. */
        if (j->quiet)
            say(j->error->message);
        else
            complain(j->error->message);
        return;
    }
    GtkStringList *names = gtk_string_list_new(NULL);
    guint at = 0;
    for (guint i = 0; i < j->drives->len; i++) {
        Drive *d = j->drives->pdata[i];
        gtk_string_list_take(names, drive_label(d));
        if (d->letter == j->drive->letter)
            at = i;
    }
    Side *s = j->side;
    s->filling = TRUE;
    g_clear_pointer(&s->drive_list, g_ptr_array_unref);
    s->drive_list = g_steal_pointer(&j->drives);
    gtk_drop_down_set_model(s->drives, G_LIST_MODEL(names));
    gtk_drop_down_set_selected(s->drives, at);
    s->filling = FALSE;
    g_object_unref(names);
    show_files(s, j->files, NULL);
}

static void read_drives(Side *s, gboolean quiet)
{
    if (!s)
        return;
    Job *j = job_new(run_read_drives, done_read_drives);
    j->side = s;
    Drive *d = side_drive(s);
    j->want = d ? d->letter : s->drive_letter ? *s->drive_letter : 0;
    j->quiet = quiet;
    start("Reading the drives", j);
}

static void refresh_clicked(GtkButton *b, gpointer user)
{
    (void)b;
    read_drives(user, FALSE);
}

static void run_list(Job *j, Link *l) { j->files = link_list_files(l, j->drive, &j->error); }

static void done_list(Job *j)
{
    if (j->error)
        complain(j->error->message);
    else
        show_files(j->side, j->files, NULL);
}

static void list_drive(Side *s)
{
    Drive *d = side_drive(s);
    if (!s || s->filling || !d || !app.worker || app.busy)
        return;
    g_list_store_remove_all(s->files);
    Job *j = job_new(run_list, done_list);
    j->side = s;
    j->drive = drive_copy(d);
    char *text = g_strdup_printf("Reading %c:", d->letter);
    start(text, j);
    g_free(text);
}

static void drive_chosen(GObject *o, GParamSpec *ps, gpointer user)
{
    (void)o, (void)ps;
    list_drive(user);
}

/* --- jobs: copying ------------------------------------------------------- */

/* Write beside the old file and swap, so a failure leaves the old one. */
static gboolean save(const char *path, GBytes *data, GError **error)
{
    gsize n;
    const char *p = g_bytes_get_data(data, &n);
    struct stat st;
    int mode = stat(path, &st) == 0 ? (int)(st.st_mode & 07777) : 0644;   /* keep the old one's */
    return g_file_set_contents_full(path, p ? p : "", n, G_FILE_SET_CONTENTS_CONSISTENT, mode,
                                    error);
}

/* Note an error. FALSE if the rest of the files must not be tried. */
static gboolean note_error(Job *j, Link *l, const char *name, GError *e)
{
    gboolean more = FALSE;
    if (g_error_matches(e, LINK_ERROR, LINK_CANCELLED)) {
        j->cancelled = TRUE;
    } else {
        g_string_append_printf(j->bad, "\n%s: %s", name, e->message);
        more = !link_dead(l) && link_at_prompt(l);
    }
    g_error_free(e);
    return more;
}

static void label_item(Job *j, guint i, const char *format, const char *name)
{
    char *what = g_strdup_printf("%s %s", name, format);
    g_free(j->label);
    j->label = g_strdup_printf("Copying %s  (%u of %u)", what, i + 1, j->items->len);
    g_free(what);
    on_progress(0, 1, j);
}

static void run_send(Job *j, Link *l)
{
    char where[] = "to X:";
    where[3] = j->drive->letter;
    GPtrArray *sent = g_ptr_array_new();
    for (guint i = 0; i < j->items->len; i++) {
        Item *it = j->items->pdata[i];
        GError *e = NULL;
        char *text;
        gsize n;
        label_item(j, i, where, it->name);
        GBytes *data = NULL;
        if (g_file_get_contents(it->path, &text, &n, &e)) {
            data = g_bytes_new_take(text, n);
            if (j->convert) {
                GBytes *cpm = link_to_cpm_text(data);
                g_bytes_unref(data);
                data = cpm;
            }
        }
        gboolean ok = data && (i || link_check_drive(l, j->drive, &e)) &&
                      link_send(l, j->drive, it->name, data, it->replace, on_progress, j, &e);
        if (data) {
            it->records = (g_bytes_get_size(data) + 127) / 128;
            g_bytes_unref(data);
        }
        if (ok)
            g_ptr_array_add(sent, it);
        else if (!note_error(j, l, it->name, e))
            break;
    }
    link_cancel(l, FALSE);
    GError *e = NULL;
    j->files = link_list_files(l, j->drive, &e);
    if (!j->files) {
        /* The files went, but their sizes cannot be checked. Say so, and keep the count. */
        j->good = sent->len;
        g_string_append_printf(j->bad, "\nCould not read %c: afterwards, so the sizes were not "
                                       "checked: %s", j->drive->letter, e->message);
        g_clear_error(&e);
    }
    for (guint i = 0; j->files && i < sent->len; i++) {
        Item *it = sent->pdata[i];
        int records = -1;
        for (guint k = 0; k < j->files->len; k++) {
            CpmFile *f = j->files->pdata[k];
            if (!strcmp(f->name, it->name))
                records = f->records;
        }
        if (records == it->records)
            j->good++;
        else
            g_string_append_printf(j->bad, "\n%s: the size on %c: is wrong. Copy it again.",
                                   it->name, j->drive->letter);
    }
    g_ptr_array_unref(sent);
}

static void run_receive(Job *j, Link *l)
{
    for (guint i = 0; i < j->items->len; i++) {
        Item *it = j->items->pdata[i];
        GError *e = NULL;
        label_item(j, i, "to this PC", it->name);
        GBytes *data = NULL;
        if (i || link_check_drive(l, j->drive, &e))
            data = link_receive(l, j->drive, it->name, on_progress, j, &e);
        if (data && j->convert) {
            GBytes *text = link_from_cpm_text(data);
            g_bytes_unref(data);
            data = text;
        }
        gboolean ok = data && save(it->path, data, &e);
        if (data)
            g_bytes_unref(data);
        if (ok)
            j->good++;
        else if (!note_error(j, l, it->name, e))
            break;
    }
    link_cancel(l, FALSE);
}

static void done_copy(Job *j)
{
    if (j->error) {
        complain(j->error->message);
        return;
    }
    char where[] = "to X:";
    where[3] = j->drive->letter;
    char *text = g_strdup_printf("%sCopied %d file%s %s.", j->cancelled ? "Cancelled. " : "",
                                 j->good, j->good == 1 ? "" : "s", j->files ? where : "to this PC");
    if (j->files)
        show_files(j->side, j->files, text);
    else
        say(text);
    if (j->bad->len) {
        char *all = g_strdup_printf("%s\n%s", text, j->bad->str);
        complain(all);
        g_free(all);
    }
    g_free(text);
    reload_soon(here());
}

static Row *cpm_file(const char *name)
{
    Side *s = cpm_panel();
    if (!s)
        return NULL;
    GListModel *m = G_LIST_MODEL(s->files);
    for (guint i = 0; i < g_list_model_get_n_items(m); i++) {
        Row *r = g_list_model_get_item(m, i);
        g_object_unref(r);              /* the list still holds it */
        if (!strcmp(r->name, name))
            return r;
    }
    return NULL;
}

static void drop_items(GPtrArray *items, GHashTable *which)
{
    for (guint i = items->len; i-- > 0;)
        if (g_hash_table_contains(which, items->pdata[i]))
            g_ptr_array_remove_index(items, i);
}

/* If there are names, ask about them. FALSE if the answer is cancel. */
static gboolean settle(const char *title, const char *text, GPtrArray *names, const char *yes,
                       GPtrArray *items, GHashTable *which)
{
    int answer = names->len ? ask(title, text, names, yes) : ANSWER_YES;
    if (answer == ANSWER_SKIP)
        drop_items(items, which);
    g_ptr_array_unref(names);
    g_hash_table_unref(which);
    return answer != ANSWER_CANCEL;
}

/* Start the copy, if there is something to copy and the machine is still there. */
static void start_copy(Job *j)
{
    if (j->items->len && app.worker && app.connected && !app.busy)
        start("Copying", j);
    else
        job_free(j);
}

static Job *copy_job(void (*run)(Job *, Link *))
{
    Job *j = job_new(run, done_copy);
    j->side = cpm_panel();
    j->drive = drive_copy(chosen_drive());
    j->convert = gtk_check_button_get_active(GTK_CHECK_BUTTON(app.convert));
    j->items = g_ptr_array_new_with_free_func((GDestroyNotify)item_free);
    return j;
}

/* Takes the rows. They must point at files on this PC, not at a web page. */
static void copy_rows_to_cpm(GPtrArray *rows)
{
    Job *j = copy_job(run_send);
    GHashTable *taken = g_hash_table_new(g_str_hash, g_str_equal);
    GHashTable *new_names = g_hash_table_new(NULL, NULL), *clashes = g_hash_table_new(NULL, NULL);
    GPtrArray *new_text = g_ptr_array_new_with_free_func(g_free);
    GPtrArray *clash_text = g_ptr_array_new_with_free_func(g_free);
    GString *locked = g_string_new(NULL);

    for (guint i = 0; i < rows->len; i++) {
        Row *r = rows->pdata[i];
        Item *it = g_new0(Item, 1);
        char *base = g_path_get_basename(r->path), *upper = g_ascii_strup(base, -1);
        it->path = g_strdup(r->path);
        it->name = link_cpm_name(base, taken);
        g_hash_table_add(taken, it->name);
        g_ptr_array_add(j->items, it);
        if (strcmp(upper, it->name)) {
            g_hash_table_add(new_names, it);
            g_ptr_array_add(new_text, g_strdup_printf("%s  →  %s", r->name, it->name));
        }
        Row *there = cpm_file(it->name);
        it->replace = there != NULL;
        if (there && there->read_only)
            g_string_append_printf(locked, "\n%s", it->name);
        g_free(base);
        g_free(upper);
    }
    g_ptr_array_unref(rows);
    g_hash_table_unref(taken);

    gboolean go = FALSE;
    if (locked->len) {
        char *text = g_strdup_printf("These files on %c: are read only, so they cannot be "
                                     "replaced:%s", j->drive->letter, locked->str);
        complain(text);
        g_free(text);
        g_ptr_array_unref(new_text);
        g_hash_table_unref(new_names);
    } else {
        go = settle("New names", "These names do not fit CP/M. They will be changed to:",
                    new_text, "Use these names", j->items, new_names);
    }
    g_string_free(locked, TRUE);
    if (go) {
        for (guint i = 0; i < j->items->len; i++) {
            Item *it = j->items->pdata[i];
            if (it->replace) {
                g_hash_table_add(clashes, it);
                g_ptr_array_add(clash_text, g_strdup(it->name));
            }
        }
        char *text = g_strdup_printf("These files are already on %c:. Replace them?",
                                     j->drive->letter);
        go = settle("Replace files", text, clash_text, "Replace", j->items, clashes);
        g_free(text);
    } else {
        g_ptr_array_unref(clash_text);
        g_hash_table_unref(clashes);
    }
    if (go)
        start_copy(j);
    else
        job_free(j);
}

static void then_copy(GPtrArray *local, gpointer user);
static void then_land(GPtrArray *local, gpointer user);
static void fetch_chosen_to(Side *from, const char *dir,
                            void (*then)(GPtrArray *local, gpointer user), gpointer user);
static void bring_chosen(void (*then)(GPtrArray *local, gpointer user));
static void bring_chosen_to(Side *from, const char *dir,
                            void (*then)(GPtrArray *local, gpointer user), gpointer user);
static void card_relist(Side *s);
static const char *card_fill_cards(Side *s);
static void card_fill_slices(Side *s);

/* A folder or a page into a folder on this PC. */
static void copy_into_folder(Side *from, Side *to)
{
    if (needs_fetch(from)) {
        bring_chosen_to(from, to->folder, then_land, NULL);
        return;
    }
    GPtrArray *rows = chosen(from->pick);
    guint over = 0;
    for (guint i = 0; i < rows->len; i++) {
        char *dest = g_build_filename(to->folder, ((Row *)rows->pdata[i])->name, NULL);
        over += g_file_test(dest, G_FILE_TEST_EXISTS) ? 1 : 0;
        g_free(dest);
    }
    gboolean go = TRUE;
    if (over) {
        char *text = g_strdup_printf("%u file%s already in %s would be replaced.",
                                     over, over == 1 ? "" : "s", to->folder);
        go = confirm("Replace files", text, NULL, "Replace");
        g_free(text);
    }
    int good = 0;
    GString *bad = g_string_new(NULL);
    for (guint i = 0; i < rows->len && go; i++) {
        Row *r = rows->pdata[i];
        char *dest = g_build_filename(to->folder, r->name, NULL);
        GFile *a = g_file_new_for_path(r->path), *b = g_file_new_for_path(dest);
        GError *e = NULL;
        if (g_file_copy(a, b, G_FILE_COPY_OVERWRITE, NULL, NULL, NULL, &e))
            good++;
        else
            g_string_append_printf(bad, "\n%s: %s", r->name, e->message);
        g_clear_error(&e);
        g_object_unref(a);
        g_object_unref(b);
        g_free(dest);
    }
    g_ptr_array_unref(rows);
    if (go) {
        char *text = g_strdup_printf("Copied %d file%s.", good, good == 1 ? "" : "s");
        say(text);
        g_free(text);
    }
    if (bad->len)
        complain(bad->str);
    g_string_free(bad, TRUE);
}

/* From a folder or a page onto a drive. */
static void copy_to_drive(Side *from)
{
    if (needs_fetch(from))
        bring_chosen_to(from, temp_folder(), then_copy, NULL);
    else
        copy_rows_to_cpm(chosen(from->pick));
}

/* From a drive into a folder on this PC. */
static void copy_to_folder(Side *from, Side *to)
{
    GPtrArray *rows = chosen(from->pick);
    Job *j = copy_job(run_receive);
    j->side = from;
    GHashTable *clashes = g_hash_table_new(NULL, NULL);
    GPtrArray *clash_text = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; i < rows->len; i++) {
        Item *it = g_new0(Item, 1);
        it->name = g_strdup(((Row *)rows->pdata[i])->name);
        char *pc_name = g_strdelimit(g_strdup(it->name), "/", '-');
        it->path = g_build_filename(to->folder, pc_name, NULL);
        g_free(pc_name);
        g_ptr_array_add(j->items, it);
        if (g_file_test(it->path, G_FILE_TEST_EXISTS)) {
            g_hash_table_add(clashes, it);
            g_ptr_array_add(clash_text, g_strdup(it->name));
        }
    }
    g_ptr_array_unref(rows);
    if (settle("Replace files", "These files are already in the folder on this PC. Replace them?",
               clash_text, "Replace", j->items, clashes))
        start_copy(j);
    else
        job_free(j);
}

/* --- delete, rename, view, new folder ------------------------------------ */

/* Ask a yes or no question about some files, and wait. TRUE for yes. */
static gboolean confirm(const char *title, const char *text, GPtrArray *names, const char *yes)
{
    const char *buttons[] = { "Cancel", yes, NULL };
    GString *detail = g_string_new(text);
    if (names) {
        g_string_append_c(detail, '\n');
        for (guint i = 0; i < names->len && i < 15; i++)
            g_string_append_printf(detail, "\n%s", ((Row *)names->pdata[i])->name);
        if (names->len > 15)
            g_string_append_printf(detail, "\nand %u more", names->len - 15);
    }
    GtkAlertDialog *d = gtk_alert_dialog_new("%s", title);
    gtk_alert_dialog_set_detail(d, detail->str);
    gtk_alert_dialog_set_buttons(d, buttons);
    gtk_alert_dialog_set_cancel_button(d, 0);
    gtk_alert_dialog_set_default_button(d, 0);
    Question q = { g_main_loop_new(NULL, FALSE), 0 };
    gtk_alert_dialog_choose(d, app.window, NULL, answered, &q);
    g_main_loop_run(q.loop);
    g_main_loop_unref(q.loop);
    g_object_unref(d);
    g_string_free(detail, TRUE);
    return q.answer == 1;
}

typedef struct {
    GMainLoop *loop;
    GtkWidget *entry;
    char *answer;
} NameQuestion;

static void name_ok(NameQuestion *q)
{
    const char *text = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(q->entry))));
    q->answer = *text ? (char *)text : (g_free((char *)text), NULL);
    gtk_window_close(GTK_WINDOW(gtk_widget_get_root(q->entry)));
}

static void name_closed(NameQuestion *q) { g_main_loop_quit(q->loop); }

/* Ask for a name, and wait. NULL if cancelled. Free the answer with g_free. */
static char *ask_name(const char *title, const char *text, const char *start, const char *ok)
{
    NameQuestion q = { g_main_loop_new(NULL, FALSE), gtk_entry_new(), NULL };
    GtkWidget *win = gtk_window_new(), *box = vbox(), *buttons = hbox(), *gap = hbox();
    gtk_window_set_title(GTK_WINDOW(win), title);
    gtk_window_set_transient_for(GTK_WINDOW(win), app.window);
    gtk_window_set_modal(GTK_WINDOW(win), TRUE);
    gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(win), 380, -1);
    gtk_box_set_spacing(GTK_BOX(box), 12);
    gtk_widget_set_margin_start(box, 18);
    gtk_widget_set_margin_end(box, 18);
    gtk_widget_set_margin_top(box, 18);
    gtk_widget_set_margin_bottom(box, 18);
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_editable_set_text(GTK_EDITABLE(q.entry), start);
    g_signal_connect_swapped(q.entry, "activate", G_CALLBACK(name_ok), &q);
    GtkWidget *cancel = gtk_button_new_with_label("Cancel"), *yes = gtk_button_new_with_label(ok);
    gtk_widget_add_css_class(yes, "suggested-action");
    g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(gtk_window_close), win);
    g_signal_connect_swapped(yes, "clicked", G_CALLBACK(name_ok), &q);
    gtk_widget_set_hexpand(gap, TRUE);
    add(buttons, gap);
    add(buttons, cancel);
    add(buttons, yes);
    add(box, label);
    add(box, q.entry);
    add(box, buttons);
    gtk_window_set_child(GTK_WINDOW(win), box);
    g_signal_connect_swapped(win, "destroy", G_CALLBACK(name_closed), &q);
    gtk_window_present(GTK_WINDOW(win));
    /* Select the name without the extension, the way file managers do. */
    const char *dot = strrchr(start, '.');
    gtk_widget_grab_focus(q.entry);
    gtk_editable_select_region(GTK_EDITABLE(q.entry), 0,
                               dot && dot != start ? (int)g_utf8_pointer_to_offset(start, dot) : -1);
    g_main_loop_run(q.loop);
    g_main_loop_unref(q.loop);
    return q.answer;
}

/* Text as it would show on the machine, or a hex dump for a program. */
static char *viewable(GBytes *bytes, gboolean from_cpm, gboolean *as_hex)
{
    gsize n;
    const guint8 *p = g_bytes_get_data(bytes, &n);
    if (from_cpm)
        for (gsize i = 0; i < n; i++)
            if (p[i] == 0x1a) {         /* CP/M marks the end of text with Ctrl-Z */
                n = i;
                break;
            }
    gsize odd = 0, look = MIN(n, 4096);
    for (gsize i = 0; i < look; i++)
        odd += p[i] < 0x20 && !strchr("\t\r\n\f\x1b", p[i]);
    *as_hex = look && odd * 20 > look;
    GString *out = g_string_new(NULL);
    if (*as_hex) {
        for (gsize i = 0; i < n; i += 16) {
            g_string_append_printf(out, "%06zx  ", i);
            for (gsize k = 0; k < 16; k++)
                g_string_append_printf(out, i + k < n ? "%02x " : "   ", i + k < n ? p[i + k] : 0);
            g_string_append(out, " ");
            for (gsize k = 0; k < 16 && i + k < n; k++)
                g_string_append_c(out, p[i + k] >= 0x20 && p[i + k] < 0x7f ? p[i + k] : '.');
            g_string_append_c(out, '\n');
        }
        return g_string_free(out, FALSE);
    }
    for (gsize i = 0; i < n; i++)
        if (p[i] != '\r')
            g_string_append_c(out, p[i]);
    if (g_utf8_validate(out->str, out->len, NULL))
        return g_string_free(out, FALSE);
    /* The machine uses the PC character set. */
    char *text = g_convert(out->str, out->len, "UTF-8", "CP437", NULL, NULL, NULL);
    if (!text)
        text = g_convert(out->str, out->len, "UTF-8", "ISO-8859-1", NULL, NULL, NULL);
    g_string_free(out, TRUE);
    return text;
}

static void show_text(const char *title, GBytes *bytes, gboolean from_cpm)
{
    gboolean hex;
    char *text = viewable(bytes, from_cpm, &hex);
    GtkWidget *win = gtk_window_new(), *roll = gtk_scrolled_window_new(), *tv = gtk_text_view_new();
    char *heading = g_strdup_printf("%s%s", title, hex ? "  (not text, shown in hex)" : "");
    gtk_window_set_title(GTK_WINDOW(win), heading);
    gtk_window_set_transient_for(GTK_WINDOW(win), app.window);
    gtk_window_set_default_size(GTK_WINDOW(win), hex ? 640 : 760, 700);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(tv), TRUE);
    gtk_text_view_set_editable(GTK_TEXT_VIEW(tv), FALSE);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(tv), 8);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(tv), 6);
    gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(tv)), text ? text : "", -1);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(roll), tv);
    gtk_window_set_child(GTK_WINDOW(win), roll);
    gtk_window_present(GTK_WINDOW(win));
    g_free(heading);
    g_free(text);
}

/* --- on the PC --- */

static void pc_delete(void)
{
    GPtrArray *rows = chosen(here()->pick);
    if (!rows->len || !confirm("Move to Trash", "Move these files to the Trash?", rows,
                               "Move to Trash")) {
        g_ptr_array_unref(rows);
        return;
    }
    GString *bad = g_string_new(NULL);
    GPtrArray *no_trash = g_ptr_array_new_with_free_func(g_object_unref);
    int good = 0;
    for (guint i = 0; i < rows->len; i++) {
        Row *r = rows->pdata[i];
        GFile *f = g_file_new_for_path(r->path);
        GError *e = NULL;
        if (g_file_trash(f, NULL, &e))
            good++;
        else if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED))
            g_ptr_array_add(no_trash, g_object_ref(r));
        else
            g_string_append_printf(bad, "\n%s: %s", r->name, e->message);
        g_clear_error(&e);
        g_object_unref(f);
    }
    /* Some drives, network drives most of all, have no Trash. */
    if (no_trash->len &&
        confirm("No Trash here", "This folder has no Trash. Delete these files for good? "
                                 "They cannot be got back.", no_trash, "Delete"))
        for (guint i = 0; i < no_trash->len; i++) {
            Row *r = no_trash->pdata[i];
            if (g_unlink(r->path) == 0)
                good++;
            else
                g_string_append_printf(bad, "\n%s: %s", r->name, g_strerror(errno));
        }
    char *text = g_strdup_printf("Removed %d file%s from this PC.", good, good == 1 ? "" : "s");
    say(text);
    if (bad->len) {
        char *all = g_strdup_printf("%s\n%s", text, bad->str);
        complain(all);
        g_free(all);
    }
    g_free(text);
    g_string_free(bad, TRUE);
    g_ptr_array_unref(no_trash);
    g_ptr_array_unref(rows);
    reload_soon(here());
}

static void pc_rename(void)
{
    Row *r = picked_one(here()->pick);
    if (!r)
        return;
    char *text = g_strdup_printf("New name for %s:", r->name);
    char *name = ask_name("Rename", text, r->name, "Rename");
    if (name && strcmp(name, r->name)) {
        GError *e = NULL;
        GFile *f = g_file_new_for_path(r->path);
        GFile *done = strchr(name, '/') ? NULL : g_file_set_display_name(f, name, NULL, &e);
        if (done)
            say("Renamed.");
        else
            complain(e ? e->message : "A name cannot have / in it.");
        g_clear_error(&e);
        g_clear_object(&done);
        g_object_unref(f);
        reload_soon(here());
    }
    g_free(name);
    g_free(text);
    g_object_unref(r);
}

static void pc_new_folder(void)
{
    char *name = ask_name("New folder", "Name for the new folder:", "New folder", "Make it");
    if (name) {
        char *path = g_build_filename(here()->folder, name, NULL);
        if (strchr(name, '/'))
            complain("A name cannot have / in it.");
        else if (g_mkdir(path, 0755) != 0) {
            char *text = g_strdup_printf("%s: %s", name, g_strerror(errno));
            complain(text);
            g_free(text);
        } else
            reload_soon(here());
        g_free(path);
    }
    g_free(name);
}

static void view_local(Row *r)
{
    {
        GError *e = NULL;
        GMappedFile *m = g_mapped_file_new(r->path, FALSE, &e);
        if (m) {
            GBytes *b = g_mapped_file_get_bytes(m);
            show_text(r->name, b, FALSE);
            g_bytes_unref(b);
            g_mapped_file_unref(m);
        } else {
            complain(e->message);
            g_error_free(e);
        }
    }
}

static void then_view(GPtrArray *local, gpointer user);

static void pc_view(void)
{
    if (needs_fetch(here())) {
        bring_chosen(then_view);
        return;
    }
    Row *r = picked_one(here()->pick);
    if (r)
        view_local(r);
    g_clear_object(&r);
}

/* --- on CP/M --- */

static void run_erase(Job *j, Link *l)
{
    for (guint i = 0; i < j->items->len; i++) {
        Item *it = j->items->pdata[i];
        GError *e = NULL;
        if ((i || link_check_drive(l, j->drive, &e)) && link_erase(l, j->drive, it->name, &e))
            j->good++;
        else if (!note_error(j, l, it->name, e))
            break;
    }
    link_cancel(l, FALSE);
    j->files = link_list_files(l, j->drive, &j->error);
}

static void done_erase(Job *j)
{
    char *text = g_strdup_printf("%sErased %d file%s.", j->cancelled ? "Cancelled. " : "",
                                 j->good, j->good == 1 ? "" : "s");
    if (j->files)
        show_files(j->side, j->files, text);
    if (j->bad->len || j->error) {
        char *all = g_strdup_printf("%s\n%s", text, j->bad->len ? j->bad->str : j->error->message);
        complain(all);
        g_free(all);
    }
    g_free(text);
}

static Job *cpm_job(void (*run)(Job *, Link *), void (*done)(Job *))
{
    Job *j = job_new(run, done);
    j->side = cpm_panel();
    j->drive = drive_copy(chosen_drive());
    j->items = g_ptr_array_new_with_free_func((GDestroyNotify)item_free);
    return j;
}

static void cpm_delete(void)
{
    GPtrArray *rows = chosen(here()->pick);
    Drive *d = chosen_drive();
    char *text = d ? g_strdup_printf("Erase these files from %c:? CP/M has no Trash, so they "
                                     "cannot be got back.", d->letter) : NULL;
    gboolean locked = FALSE;
    for (guint i = 0; i < rows->len; i++)
        locked |= ((Row *)rows->pdata[i])->read_only;
    if (locked)
        complain("A read only file is selected. CP/M will not erase it.");
    else if (rows->len && text && confirm("Erase files", text, rows, "Erase")) {
        Job *j = cpm_job(run_erase, done_erase);
        for (guint i = 0; i < rows->len; i++) {
            Item *it = g_new0(Item, 1);
            it->name = g_strdup(((Row *)rows->pdata[i])->name);
            g_ptr_array_add(j->items, it);
        }
        if (app.worker && app.connected && !app.busy)
            start("Erasing", j);
        else
            job_free(j);
    }
    g_free(text);
    g_ptr_array_unref(rows);
}

static void run_rename(Job *j, Link *l)
{
    if (link_check_drive(l, j->drive, &j->error))
        link_rename(l, j->drive, j->folder, j->to, &j->error);
    GError *e = NULL;
    j->files = link_list_files(l, j->drive, &e);
    if (e && !j->error)
        j->error = g_steal_pointer(&e);
    g_clear_error(&e);
}

static void done_rename(Job *j)
{
    char *text = g_strdup_printf("Renamed %s to %s.", j->folder, j->to);
    if (j->files)
        show_files(j->side, j->files, j->error ? NULL : text);
    if (j->error)
        complain(j->error->message);
    g_free(text);
}

static void cpm_rename(void)
{
    Row *r = picked_one(here()->pick);
    if (!r)
        return;
    char *text = g_strdup_printf("New name for %s. Up to 8 letters, a dot, and up to 3 more:",
                                 r->name);
    char *name = ask_name("Rename", text, r->name, "Rename");
    char *upper = name ? g_ascii_strup(name, -1) : NULL;
    GHashTable *taken = g_hash_table_new(g_str_hash, g_str_equal);
    char *fit = upper ? link_cpm_name(upper, taken) : NULL;
    g_hash_table_unref(taken);
    if (!upper || !strcmp(upper, r->name)) {
        /* nothing to do */
    } else if (strcmp(fit, upper)) {
        char *why = g_strdup_printf("%s is not a CP/M name. %s would be.", upper, fit);
        complain(why);
        g_free(why);
    } else if (cpm_file(upper)) {
        char *why = g_strdup_printf("There is already a %s on this drive.", upper);
        complain(why);
        g_free(why);
    } else {
        Job *j = cpm_job(run_rename, done_rename);
        j->folder = g_strdup(r->name);  /* the old name */
        j->to = g_strdup(upper);
        if (app.worker && app.connected && !app.busy)
            start("Renaming", j);
        else
            job_free(j);
    }
    g_free(fit);
    g_free(upper);
    g_free(name);
    g_free(text);
    g_object_unref(r);
}

static void run_view(Job *j, Link *l)
{
    if (link_check_drive(l, j->drive, &j->error))
        j->data = link_receive(l, j->drive, j->to, on_progress, j, &j->error);
    link_cancel(l, FALSE);
}

static void done_view(Job *j)
{
    if (j->error && g_error_matches(j->error, LINK_ERROR, LINK_CANCELLED)) {
        say("Cancelled.");
        return;
    }
    if (j->error) {
        complain(j->error->message);
        return;
    }
    char *title = g_strdup_printf("%c:%s", j->drive->letter, j->to);
    say("Ready.");
    show_text(title, j->data, TRUE);
    g_free(title);
}

static void cpm_view(void)
{
    GPtrArray *rows = chosen(here()->pick);
    if (rows->len == 1 && app.worker && app.connected && !app.busy) {
        Job *j = cpm_job(run_view, done_view);
        j->to = g_strdup(((Row *)rows->pdata[0])->name);
        j->label = g_strdup_printf("Reading %s to view it", j->to);
        start(j->label, j);
    }
    g_ptr_array_unref(rows);
}

/* --- which side, buttons and right-click --- */

/* These act on the panel used last, so what it is showing decides what happens. */
static gboolean on_cpm(void) { return here()->kind == PLACE_CPM; }
static void delete_clicked(void) { on_cpm() ? cpm_delete() : pc_delete(); }
static void rename_clicked(void) { on_cpm() ? cpm_rename() : pc_rename(); }
static void view_clicked(void) { on_cpm() ? cpm_view() : pc_view(); }
/*
 * Which ways a copy can go. Nothing can be put on a web page, and a drive to a
 * drive would mean bringing every file over and sending it back, which is not
 * written.
 */
static gboolean can_copy(Side *from, Side *to)
{
    if (from == to || !any_chosen(from->pick) || to->kind == PLACE_WEB ||
        to->kind == PLACE_CARD)
        return FALSE;
    if (from->kind == PLACE_CPM && to->kind == PLACE_CPM)
        return FALSE;
    if (to->kind == PLACE_CPM) {
        Drive *d = side_drive(to);
        return app.connected && !app.busy && d && !drive_is_rom(d);
    }
    if (from->kind == PLACE_CPM)
        return app.connected && !app.busy && side_drive(from) != NULL;
    return !app.busy;                   /* a folder or a page into a folder */
}

static void copy_between(Side *from, Side *to)
{
    if (!can_copy(from, to))
        return;
    if (to->kind == PLACE_CPM)
        copy_to_drive(from);
    else if (from->kind == PLACE_CPM)
        copy_to_folder(from, to);
    else
        copy_into_folder(from, to);     /* a folder or a page into a folder */
}

static void copy_right(void) { copy_between(&app.side[0], &app.side[1]); }
static void copy_left(void) { copy_between(&app.side[1], &app.side[0]); }

/* The right-click menu's Copy means away from the panel it was used on. */
static void copy_clicked(void)
{
    copy_between(here(), &app.side[app.active ? 0 : 1]);
}

static void use_side(gboolean cpm)
{
    if (app.active != (cpm ? 1 : 0)) {
        app.active = cpm ? 1 : 0;
        update_buttons();
    }
}

static void side_picked(GtkSelectionModel *m, guint at, guint n, gpointer user)
{
    Side *s = user;
    (void)m, (void)at, (void)n;
    if (picked_count(s->pick))
        use_side(s->which == 1);
}

/* Right-click: a row that is not selected becomes the only one selected.
   A row that is selected keeps the whole selection. */
static void right_click(GtkGestureClick *g, int n, double x, double y, gpointer user)
{
    (void)n;
    Side *s = user;
    GtkWidget *view = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(g));
    GtkMultiSelection *pick = s->pick;
    GtkWidget *hit = gtk_widget_pick(view, x, y, GTK_PICK_DEFAULT);
    GtkListItem *item = NULL;
    for (GtkWidget *w = hit; w && w != view && !item; w = gtk_widget_get_parent(w))
        item = g_object_get_data(G_OBJECT(w), "item");
    if (item && gtk_list_item_get_item(item)) {
        guint at = gtk_list_item_get_position(item);
        if (!gtk_selection_model_is_selected(GTK_SELECTION_MODEL(pick), at))
            gtk_selection_model_select_item(GTK_SELECTION_MODEL(pick), at, TRUE);
    }
    app.active = s->which == 1 ? 0 : 1;     /* so use_side updates even if nothing changed */
    use_side(s->which == 1);
    GtkWidget *menu = s->menu;
    gtk_popover_set_pointing_to(GTK_POPOVER(menu), &(GdkRectangle){ (int)x, (int)y, 1, 1 });
    gtk_popover_popup(GTK_POPOVER(menu));
    gtk_gesture_set_state(GTK_GESTURE(g), GTK_EVENT_SEQUENCE_CLAIMED);
}

/* The menu says what the panel can do, so it is made again when that changes. */
static void make_menu(Side *s)
{
    if (!s->view)
        return;                         /* the panel is still being built */
    gboolean cpm = s->kind == PLACE_CPM, pc = s->kind == PLACE_PC;
    GMenu *m = g_menu_new(), *top = g_menu_new(), *rest = g_menu_new();
    g_menu_append(top, "Copy", "app.copy");
    g_menu_append(top, "View", "app.view");
    if (pc || cpm)
        g_menu_append(top, "Edit...", "app.edit");
    if (!cpm)
        g_menu_append(top, "Unpack...", "app.unpack");
    if (pc || cpm) {
        g_menu_append(rest, "Rename...", "app.rename");
        g_menu_append(rest, cpm ? "Erase..." : "Move to Trash...", "app.delete");
    }
    if (pc)
        g_menu_append(rest, "New folder...", "app.newfolder");
    g_menu_append_section(m, NULL, G_MENU_MODEL(top));
    if (g_menu_model_get_n_items(G_MENU_MODEL(rest)))
        g_menu_append_section(m, NULL, G_MENU_MODEL(rest));
    if (s->menu)
        gtk_widget_unparent(s->menu);
    s->menu = gtk_popover_menu_new_from_model(G_MENU_MODEL(m));
    gtk_widget_set_parent(s->menu, GTK_WIDGET(s->view));
    gtk_popover_set_has_arrow(GTK_POPOVER(s->menu), FALSE);
    gtk_widget_set_halign(s->menu, GTK_ALIGN_START);
    g_object_unref(top), g_object_unref(rest), g_object_unref(m);
}

static void add_right_click(Side *s)
{
    GtkColumnView *view = s->view;
    make_menu(s);

    GtkGesture *g = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(g), GDK_BUTTON_SECONDARY);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(g), GTK_PHASE_CAPTURE);
    g_signal_connect(g, "pressed", G_CALLBACK(right_click), s);
    gtk_widget_add_controller(GTK_WIDGET(view), GTK_EVENT_CONTROLLER(g));

    /* The Delete key and F2, while the list has the keyboard. */
    GtkEventController *keys = gtk_shortcut_controller_new();
    gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(keys),
        gtk_shortcut_new(gtk_keyval_trigger_new(GDK_KEY_Delete, 0), gtk_named_action_new("app.delete")));
    gtk_shortcut_controller_add_shortcut(GTK_SHORTCUT_CONTROLLER(keys),
        gtk_shortcut_new(gtk_keyval_trigger_new(GDK_KEY_F2, 0), gtk_named_action_new("app.rename")));
    gtk_widget_add_controller(GTK_WIDGET(view), keys);
}

static void cancel_clicked(void)
{
    web_cancel();
    arc_cancel();
    if (app.worker) {
        say("Cancelling");
        worker_cancel(app.worker);
    }
}

/* --- the serial port ----------------------------------------------------- */

static void find_ports(void)
{
    char **found = link_find_ports();
    GStrvBuilder *all = g_strv_builder_new();
    if (app.port_option)
        g_strv_builder_add(all, app.port_option);
    g_strv_builder_addv(all, (const char **)found);
    g_strfreev(found);
    g_strfreev(app.port_names);
    app.port_names = g_strv_builder_unref_to_strv(all);

    char *last = g_key_file_get_string(app.settings, "window", "port", NULL);
    GtkStringList *names = gtk_string_list_new(NULL);
    guint at = 0;
    for (guint i = 0; app.port_names[i]; i++) {
        gtk_string_list_take(names, g_path_get_basename(app.port_names[i]));
        if (!app.port_option && !g_strcmp0(app.port_names[i], last))
            at = i;
    }
    if (!app.port_names[0])
        gtk_string_list_append(names, "No serial port found");
    gtk_drop_down_set_model(app.ports, G_LIST_MODEL(names));
    gtk_drop_down_set_selected(app.ports, at);
    g_object_unref(names);
    g_free(last);
}

static void disconnect_port(const char *message)
{
    Worker *w = g_steal_pointer(&app.worker);
    app.connected = app.busy = FALSE;
    if (w)
        worker_stop(w);
    clear_drives(cpm_panel());
    say(message);
    update_buttons();
}

static void connect_clicked(void)
{
    if (app.worker) {
        disconnect_port("Not connected");
        return;
    }
    if (!app.port_names[0])
        find_ports();
    if (!app.port_names[0]) {
        complain("No serial port found. Plug in the adapter and try again.");
        return;
    }
    const char *port = app.port_names[gtk_drop_down_get_selected(app.ports)];
    g_key_file_set_string(app.settings, "window", "port", port);
    say("Connecting");
    app.worker = worker_start(port);
    update_buttons();
}

static void type_bytes(const char *data, gsize len)
{
    if (!app.connected) {
        say("Not connected. Press Connect first.");
    } else if (app.busy && !app.take_keys) {
        say("PIPLine is using the machine. Wait for it, or press Cancel.");
    } else if (len && *data == '\x1b') {
        /* An arrow key must go out in one piece. */
        g_async_queue_push(app.worker->keys, g_bytes_new(data, len));
    } else {
        for (gsize i = 0; i < len; i++)
            g_async_queue_push(app.worker->keys, g_bytes_new(data + i, 1));
    }
}

static void takeover_clicked(void) { type_bytes("  ", 2); }

/* --- the loader ---------------------------------------------------------- */

/*
 * A saved boot target, written as command|name|answer:
 *   2.0|ZPM3|          a disk slice
 *   M|Monitor|         a key at the Boot prompt
 *   2.8|Fuzix|hda3     a slice that asks a question once it starts
 */
static BootItem *boot_from_string(const char *text)
{
    /*
     * Settings written before leave and monitor existed have three fields, so
     * the count is measured, not assumed. g_strsplit gives back only the parts
     * it found, and reading one past them is reading off the end.
     */
    char **part = g_strsplit(text, "|", 5);
    guint n = g_strv_length(part);
    BootItem *b = NULL;
    if (n && *part[0]) {
        b = boot_item_new();
        if (strchr(part[0], '.'))
            sscanf(part[0], "%d.%d", &b->unit, &b->slice);
        else
            b->key = g_ascii_toupper(part[0][0]);
        if (n > 1 && *part[1])
            b->name = g_strdup(part[1]);
        if (n > 2 && *part[2])
            b->answer = g_strdup(part[2]);
        if (n > 3 && *part[3])
            b->leave = g_strdup(part[3]);
        b->monitor = n > 4 && *part[4] == 'm';
    }
    g_strfreev(part);
    return b;
}

static char *boot_to_string(const BootItem *b)
{
    char *cmd = boot_item_command(b);
    char *out = g_strdup_printf("%s|%s|%s|%s|%s", cmd, b->name ? b->name : "",
                                b->answer ? b->answer : "", b->leave ? b->leave : "",
                                b->monitor ? "m" : "");
    g_free(cmd);
    return out;
}

static gboolean same_target(const BootItem *a, const BootItem *b)
{
    return a->key == b->key && a->unit == b->unit && a->slice == b->slice;
}

static void load_boot_list(void)
{
    app.boot_list = g_ptr_array_new_with_free_func((GDestroyNotify)boot_item_free);
    char **saved = g_key_file_get_string_list(app.settings, "boot", "targets", NULL, NULL);
    for (char **p = saved; p && *p; p++) {
        BootItem *b = boot_from_string(*p);
        if (b)
            g_ptr_array_add(app.boot_list, b);
    }
    g_strfreev(saved);
}

static void save_boot_list(void)
{
    GStrvBuilder *out = g_strv_builder_new();
    for (guint i = 0; i < app.boot_list->len; i++) {
        char *text = boot_to_string(app.boot_list->pdata[i]);
        g_strv_builder_add(out, text);
        g_free(text);
    }
    char **list = g_strv_builder_unref_to_strv(out);
    g_key_file_set_string_list(app.settings, "boot", "targets",
                               (const char *const *)list, g_strv_length(list));
    g_strfreev(list);
}

static void fill_boot_rows(void);

/* The drop-down, keeping the choice that was made if it is still in the list. */
static void show_boot_list(void)
{
    guint was = gtk_drop_down_get_selected(app.boots);
    GtkStringList *labels = gtk_string_list_new(NULL);
    for (guint i = 0; i < app.boot_list->len; i++)
        gtk_string_list_take(labels, boot_item_label(app.boot_list->pdata[i]));
    if (!app.boot_list->len)
        gtk_string_list_append(labels, "Nothing set up yet");
    gtk_drop_down_set_model(app.boots, G_LIST_MODEL(labels));
    gtk_drop_down_set_selected(app.boots, was < app.boot_list->len ? was : 0);
    g_object_unref(labels);
    fill_boot_rows();
    update_buttons();
}

/* Ask the loader what it can start, and add anything new to the saved list. */
static void run_boot_look(Job *j, Link *l)
{
    if (!link_to_boot(l, &j->error))
        return;
    j->found = link_boot_help(l, &j->error);
    if (!j->found)
        return;
    /* The slice list is a bonus. Without it the menu is still worth keeping. */
    GPtrArray *slices = link_boot_slices(l, NULL);
    for (guint i = 0; slices && i < slices->len; i++)
        g_ptr_array_add(j->found, boot_item_copy(slices->pdata[i]));
    g_clear_pointer(&slices, g_ptr_array_unref);
}

static void done_boot_look(Job *j)
{
    if (j->error) {
        complain(j->error->message);
        return;
    }
    int added = 0;
    for (guint i = 0; i < j->found->len; i++) {
        BootItem *f = j->found->pdata[i];
        if (!f->offer)
            continue;
        gboolean have = FALSE;
        for (guint k = 0; k < app.boot_list->len; k++)
            have |= same_target(app.boot_list->pdata[k], f);
        if (!have) {
            g_ptr_array_add(app.boot_list, boot_item_copy(f));
            added++;
        }
    }
    save_boot_list();
    show_boot_list();
    send_rules();
    if (added) {
        char *text = g_strdup_printf(added == 1 ? "Added %d thing the machine can start."
                                                : "Added %d things the machine can start.", added);
        say(text);
        g_free(text);
    } else {
        say("The machine offered nothing that is not in the list already.");
    }
}

static void boot_look(void)
{
    if (!app.connected || app.busy)
        return;
    if (!confirm("Ask the machine what it can start?",
                 "The machine goes to its Boot prompt, so everything running on it stops.\n\n"
                 "Reading the list of slices takes a while, because the loader looks at every "
                 "slice on every disk.", NULL, "Ask the machine"))
        return;
    start("Asking the machine...", job_new(run_boot_look, done_boot_look));
}

static void run_boot_go(Job *j, Link *l) { link_boot_go(l, j->boot, &j->error); }

static void done_boot_go(Job *j)
{
    clear_drives(cpm_panel());
    if (j->error) {
        complain(j->error->message);
        return;
    }
    /* Where it ended up is already on the Machine line, so this says what was
     * started instead of repeating it. */
    char *label = boot_item_label(j->boot);
    char *text = g_strdup_printf("Started %s.", label);
    say(text);
    g_free(text);
    g_free(label);
    /* The drive letters move with the slice, so they are read again. Fuzix and
     * the ROM programs have no CP/M prompt to read them from. */
    if (app.where == WHERE_CPM)
        read_drives(cpm_panel(), TRUE);
}

static void boot_clicked(void)
{
    guint at = gtk_drop_down_get_selected(app.boots);
    if (!app.connected || app.busy || at >= app.boot_list->len)
        return;
    char *label = boot_item_label(app.boot_list->pdata[at]);
    char *text = g_strdup_printf("Everything running on the machine stops, and the CP/M drive "
                                 "letters change.\n\nStart: %s", label);
    if (confirm("Boot the machine?", text, NULL, "Boot")) {
        Job *j = job_new(run_boot_go, done_boot_go);
        j->boot = boot_item_copy(app.boot_list->pdata[at]);
        char *message = g_strdup_printf("Starting %s...", label);
        start(message, j);
        g_free(message);
    }
    g_free(text);
    g_free(label);
}

/* --- setting up the list ------------------------------------------------- */

typedef struct {
    GMainLoop *loop;
    GtkWidget *cmd, *name, *answer, *leave, *monitor;
    BootItem *made;
} BootQuestion;

static void boot_edit_ok(BootQuestion *q)
{
    char *cmd = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(q->cmd))));
    int unit, slice;
    BootItem *b = boot_item_new();
    if (g_ascii_isalpha(cmd[0]) && !cmd[1]) {
        b->key = g_ascii_toupper(cmd[0]);
    } else if (sscanf(cmd, "%d.%d", &unit, &slice) == 2 && unit >= 0 && slice >= 0) {
        b->unit = unit;
        b->slice = slice;
    } else {
        complain("Type either one letter from the Boot prompt, such as M for the Monitor, "
                 "or a disk unit and slice, such as 2.0.");
        boot_item_free(b);
        g_free(cmd);
        return;
    }
    char *name = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(q->name))));
    char *answer = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(q->answer))));
    char *leave = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(q->leave))));
    b->name = *name ? g_strdup(name) : NULL;
    b->answer = *answer ? g_strdup(answer) : NULL;
    b->leave = *leave ? g_strdup(leave) : NULL;
    b->monitor = gtk_check_button_get_active(GTK_CHECK_BUTTON(q->monitor));
    g_free(name);
    g_free(answer);
    g_free(leave);
    q->made = b;
    g_free(cmd);
    gtk_window_close(GTK_WINDOW(gtk_widget_get_root(q->cmd)));
}

static void boot_edit_closed(BootQuestion *q) { g_main_loop_quit(q->loop); }

static GtkWidget *labelled(GtkWidget *box, const char *title, const char *tip, const char *start)
{
    GtkWidget *line = hbox(), *label = gtk_label_new(title), *entry = gtk_entry_new();
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_widget_set_size_request(label, 150, -1);
    gtk_widget_set_hexpand(entry, TRUE);
    gtk_editable_set_text(GTK_EDITABLE(entry), start ? start : "");
    set_tip(entry, tip);
    add(line, label);
    add(line, entry);
    add(box, line);
    return entry;
}

/* Ask for one boot target, and wait. NULL if cancelled. */
static BootItem *ask_boot(const BootItem *start)
{
    BootQuestion q = { g_main_loop_new(NULL, FALSE), NULL, NULL, NULL, NULL, NULL, NULL };
    GtkWidget *win = gtk_window_new(), *box = vbox(), *buttons = hbox(), *gap = hbox();
    gtk_window_set_title(GTK_WINDOW(win), start ? "Change a boot choice" : "Add a boot choice");
    gtk_window_set_transient_for(GTK_WINDOW(win), GTK_WINDOW(app.boot_window));
    gtk_window_set_modal(GTK_WINDOW(win), TRUE);
    gtk_window_set_default_size(GTK_WINDOW(win), 520, -1);
    gtk_box_set_spacing(GTK_BOX(box), 12);
    gtk_widget_set_margin_start(box, 18);
    gtk_widget_set_margin_end(box, 18);
    gtk_widget_set_margin_top(box, 18);
    gtk_widget_set_margin_bottom(box, 18);
    char *cmd = start ? boot_item_command(start) : NULL;
    q.cmd = labelled(box, "Type this at the Boot prompt", "One letter, such as M for the Monitor, "
                     "or a disk unit and slice, such as 2.0", cmd);
    q.name = labelled(box, "Call it", "The name shown in the list", start ? start->name : NULL);
    q.answer = labelled(box, "Then answer with", "Typed once it starts, for something that asks a "
                        "question. Fuzix asks bootdev:, where the answer is hda3. Leave it empty "
                        "for anything that does not ask.", start ? start->answer : NULL);
    q.leave = labelled(box, "Leave it by typing", "What gets typed to come back to the Boot "
                       "prompt. PIPLine already knows the ones in a stock RomWBW: bye for Forth, "
                       "BYE for a BASIC, B in the Monitor. Fill this in for anything else.",
                       start ? start->leave : NULL);
    q.monitor = gtk_check_button_new_with_label("Its prompt looks like a CP/M prompt");
    set_tip(q.monitor, "A monitor often shows something ending in >, which reads as a CP/M "
                       "prompt. Tick this and PIPLine will not type CP/M commands into it.");
    if (start)
        gtk_check_button_set_active(GTK_CHECK_BUTTON(q.monitor), start->monitor);
    add(box, q.monitor);
    g_free(cmd);
    g_signal_connect_swapped(q.cmd, "activate", G_CALLBACK(boot_edit_ok), &q);
    g_signal_connect_swapped(q.name, "activate", G_CALLBACK(boot_edit_ok), &q);
    g_signal_connect_swapped(q.answer, "activate", G_CALLBACK(boot_edit_ok), &q);
    g_signal_connect_swapped(q.leave, "activate", G_CALLBACK(boot_edit_ok), &q);
    GtkWidget *cancel = gtk_button_new_with_label("Cancel");
    GtkWidget *ok = gtk_button_new_with_label(start ? "Change it" : "Add it");
    gtk_widget_add_css_class(ok, "suggested-action");
    g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(gtk_window_close), win);
    g_signal_connect_swapped(ok, "clicked", G_CALLBACK(boot_edit_ok), &q);
    gtk_widget_set_hexpand(gap, TRUE);
    add(buttons, gap);
    add(buttons, cancel);
    add(buttons, ok);
    add(box, buttons);
    gtk_window_set_child(GTK_WINDOW(win), box);
    g_signal_connect_swapped(win, "destroy", G_CALLBACK(boot_edit_closed), &q);
    gtk_window_present(GTK_WINDOW(win));
    gtk_widget_grab_focus(q.cmd);
    g_main_loop_run(q.loop);
    g_main_loop_unref(q.loop);
    return q.made;
}

/* Which line of the set-up window is picked, or -1. */
static int boot_row_picked(void)
{
    if (!app.boot_rows)
        return -1;
    GtkListBoxRow *row = gtk_list_box_get_selected_row(GTK_LIST_BOX(app.boot_rows));
    return row ? gtk_list_box_row_get_index(row) : -1;
}

static void fill_boot_rows(void)
{
    if (!app.boot_rows)
        return;
    int was = boot_row_picked();
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(app.boot_rows)))
        gtk_list_box_remove(GTK_LIST_BOX(app.boot_rows), child);
    for (guint i = 0; i < app.boot_list->len; i++) {
        const BootItem *b = app.boot_list->pdata[i];
        char *label = boot_item_label(b);
        char *text = b->answer ? g_strdup_printf("%s   (then %s)", label, b->answer)
                               : g_strdup(label);
        GtkWidget *row = gtk_label_new(text);
        gtk_label_set_xalign(GTK_LABEL(row), 0);
        gtk_widget_set_margin_start(row, 8);
        gtk_widget_set_margin_end(row, 8);
        gtk_widget_set_margin_top(row, 4);
        gtk_widget_set_margin_bottom(row, 4);
        gtk_list_box_append(GTK_LIST_BOX(app.boot_rows), row);
        g_free(text);
        g_free(label);
    }
    if (app.boot_list->len)
        gtk_list_box_select_row(GTK_LIST_BOX(app.boot_rows),
                                gtk_list_box_get_row_at_index(GTK_LIST_BOX(app.boot_rows),
                                    was >= 0 && was < (int)app.boot_list->len ? was : 0));
}

static void boot_changed(void)
{
    save_boot_list();
    show_boot_list();
    send_rules();
}

static void boot_add(void)
{
    BootItem *b = ask_boot(NULL);
    if (b) {
        g_ptr_array_add(app.boot_list, b);
        boot_changed();
    }
}

static void boot_change(void)
{
    int at = boot_row_picked();
    if (at < 0)
        return;
    BootItem *b = ask_boot(app.boot_list->pdata[at]);
    if (b) {
        boot_item_free(app.boot_list->pdata[at]);
        app.boot_list->pdata[at] = b;
        boot_changed();
    }
}

static void boot_remove(void)
{
    int at = boot_row_picked();
    if (at < 0)
        return;
    char *label = boot_item_label(app.boot_list->pdata[at]);
    char *text = g_strdup_printf("Take %s out of the list? The machine is not changed.", label);
    if (confirm("Take it out?", text, NULL, "Take it out")) {
        g_ptr_array_remove_index(app.boot_list, at);
        boot_changed();
    }
    g_free(text);
    g_free(label);
}

/* These widgets go with the window, so update_buttons must stop touching them. */
static void boot_closed(void)
{
    app.boot_window = NULL;
    app.boot_rows = NULL;
    app.boot_setup = NULL;
}

static void show_boot_setup(void)
{
    if (app.boot_window) {
        gtk_window_present(GTK_WINDOW(app.boot_window));
        return;
    }
    GtkWidget *win = gtk_window_new(), *box = vbox(), *buttons = hbox(), *gap = hbox();
    app.boot_window = win;
    gtk_window_set_title(GTK_WINDOW(win), "Boot choices");
    gtk_window_set_transient_for(GTK_WINDOW(win), app.window);
    gtk_window_set_default_size(GTK_WINDOW(win), 520, 420);
    gtk_box_set_spacing(GTK_BOX(box), 12);
    gtk_widget_set_margin_start(box, 18);
    gtk_widget_set_margin_end(box, 18);
    gtk_widget_set_margin_top(box, 18);
    gtk_widget_set_margin_bottom(box, 18);

    GtkWidget *note = gtk_label_new(
        "What the Boot button can start. Ask the machine fills in the loader's own menu and any "
        "slice that carries a RomWBW boot record. A Fuzix slice carries none, so add that one by "
        "hand.");
    gtk_label_set_xalign(GTK_LABEL(note), 0);
    gtk_label_set_wrap(GTK_LABEL(note), TRUE);
    gtk_widget_add_css_class(note, "dim-label");
    add(box, note);

    app.boot_rows = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(app.boot_rows), GTK_SELECTION_SINGLE);
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), app.boot_rows);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC,
                                   GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroll, TRUE);
    gtk_widget_add_css_class(scroll, "frame");
    add(box, scroll);

    add(buttons, button("Add...", NULL, G_CALLBACK(boot_add)));
    add(buttons, button("Change...", NULL, G_CALLBACK(boot_change)));
    add(buttons, button("Take out...", NULL, G_CALLBACK(boot_remove)));
    gtk_widget_set_hexpand(gap, TRUE);
    add(buttons, gap);
    app.boot_setup = button("Ask the machine", "Goes to the Boot prompt and reads the loader's "
                            "menu and the list of slices", G_CALLBACK(boot_look));
    add(buttons, app.boot_setup);
    add(box, buttons);
    gtk_window_set_child(GTK_WINDOW(win), box);
    g_signal_connect(win, "destroy", G_CALLBACK(boot_closed), NULL);
    fill_boot_rows();
    update_buttons();
    gtk_window_present(GTK_WINDOW(win));
}

/* --- colours and text size, kept in the [look] part of the settings ------ */

#define TERM_FG "#c8c8c8"
#define TERM_BG "#000000"

/* The three areas the Config window sets. Lists left empty follow the desktop theme. */
static const struct { const char *key, *title, *fg, *bg; int size; } areas[] = {
    /* The names pc and cpm are kept so colours saved before the panels became
     * the same thing are not lost. They mean the left and right lists. */
    { "pc", "Left list", NULL, NULL, 10 },
    { "cpm", "Right list", NULL, NULL, 10 },
    { "cmd", "Type to the machine", NULL, NULL, 10 },
    { "term", "Terminal", TERM_FG, TERM_BG, 14 },
};

static char *look_string(const char *area, const char *what)
{
    char *key = g_strdup_printf("%s-%s", area, what);
    char *v = g_key_file_get_string(app.settings, "look", key, NULL);
    g_free(key);
    return v;
}

static int look_size(int area)
{
    char *v = look_string(areas[area].key, "size");
    int n = v ? atoi(v) : 0;
    g_free(v);
    return n >= 6 && n <= 72 ? n : areas[area].size;
}

static gboolean term_fits(void)
{
    char *v = look_string("term", "fit");
    gboolean fit = !v || strcmp(v, "false");
    g_free(v);
    return fit;
}

/* --- unpacking an archive ------------------------------------------------ */

/*
 * A zip on a page or on this PC, opened into a folder you pick, with the result
 * shown in the other panel. CP/M's own .LBR is not here on purpose: RomWBW's
 * ROM disk carries NULU, which opens one on the machine, squeezed members and
 * all, which nothing on this side does.
 */
static void unpack_progress(const char *name, int done, gpointer user)
{
    (void)user;
    char *text = g_strdup_printf("Unpacking %s  (%d so far)", name, done + 1);
    say(text);
    g_free(text);
}

static void unpack_done(const char *folder, GError *e, gpointer user)
{
    Side *show_in = user;
    set_busy(FALSE, NULL);
    if (e) {
        if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            say("Stopped unpacking. What came out is still there.");
        else
            complain(e->message);
        return;
    }
    say("Unpacked.");
    /* Show it where the files now are, which is the point of asking. */
    if (show_in && show_in->kind != PLACE_CPM)
        set_folder(show_in, folder);
    else if (show_in)
        show_place(show_in, PLACE_PC), set_folder(show_in, folder);
}

static void start_unpack(const char *path, const char *folder, Side *show_in)
{
    set_busy(TRUE, NULL);
    arc_unpack(path, folder, unpack_progress, unpack_done, show_in);
}

/* The archive came off a page, so it is here in the temporary folder now. */
static void then_unpack(GPtrArray *local, gpointer user)
{
    char *folder = user;
    if (local->len == 1)
        start_unpack(((Row *)local->pdata[0])->path, folder, &app.side[app.active ? 0 : 1]);
    g_ptr_array_unref(local);
    g_free(folder);
}

typedef struct {
    Side *from;
    char *path;                         /* NULL when it still has to be fetched */
} Unpack;

static void unpack_where(GObject *dialog, GAsyncResult *result, gpointer user)
{
    Unpack *u = user;
    GFile *f = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(dialog), result, NULL);
    char *folder = f ? g_file_get_path(f) : NULL;
    if (folder && u->path)
        start_unpack(u->path, folder, &app.side[app.active ? 0 : 1]);
    else if (folder)
        bring_chosen_to(u->from, temp_folder(), then_unpack, g_steal_pointer(&folder));
    g_free(folder);
    g_clear_object(&f);
    g_free(u->path);
    g_free(u);
}

static void unpack_row(Side *from, Row *r)
{
    if (app.busy || !r || r->folder || from->kind == PLACE_CPM)
        return;
    Unpack *u = g_new0(Unpack, 1);
    u->from = from;
    if (from->kind == PLACE_PC)
        u->path = g_strdup(r->path);    /* already here; a page or card needs fetching */

    /* Offer the other panel's folder, since that is where it will be shown. */
    Side *other = &app.side[app.active ? 0 : 1];
    const char *start = other->kind == PLACE_PC && other->folder ? other->folder
                      : from->kind == PLACE_PC && from->folder   ? from->folder
                                                                 : g_get_home_dir();
    GtkFileDialog *d = gtk_file_dialog_new();
    char *title = g_strdup_printf("Where should %s be unpacked?", r->name);
    gtk_file_dialog_set_title(d, title);
    GFile *at = g_file_new_for_path(start);
    gtk_file_dialog_set_initial_folder(d, at);
    gtk_file_dialog_select_folder(d, app.window, NULL, unpack_where, u);
    g_object_unref(at);
    g_object_unref(d);
    g_free(title);
}

static void unpack_clicked(void)
{
    Row *r = picked_one(here()->pick);
    if (r && arc_is_archive(r->name))
        unpack_row(here(), r);
}

/* --- typing a file into Forth or a BASIC --------------------------------- */

static void run_type(Job *j, Link *l)
{
    link_type_file(l, j->data, on_progress, j, &j->error);
    link_cancel(l, FALSE);
}

static void done_type(Job *j)
{
    if (j->error && g_error_matches(j->error, LINK_ERROR, LINK_CANCELLED))
        say("Stopped typing. What went in is still there.");
    else if (j->error)
        complain(j->error->message);
    else
        say("Typed it all in.");
}

/*
 * No file is copied: the lines go in as if they were typed, which is how Forth
 * and the BASICs in the ROM take a program when there is no disk to load from.
 */
static void type_local(Row *r)
{
    char *body = NULL;
    gsize n = 0;
    GError *e = NULL;
    if (!g_file_get_contents(r->path, &body, &n, &e)) {
        complain(e->message);
        g_clear_error(&e);
        return;
    }
    guint lines = 0;
    for (gsize i = 0; i < n; i++)
        lines += body[i] == '\n';
    char *where = link_where_text(app.where, app.where_app);
    char *text = g_strdup_printf(
        "%u lines go in one at a time, as if you typed them. No file is copied.\n\n"
        "The machine: %s\n\nIt stops at the first line the machine does not like.",
        lines, where);
    char *title = g_strdup_printf("Type %s into the machine?", r->name);
    if (confirm(title, text, NULL, "Type it in")) {
        Job *j = job_new(run_type, done_type);
        j->data = g_bytes_new_take(g_steal_pointer(&body), n);
        j->label = g_strdup_printf("Typing %s", r->name);
        start(j->label, j);
    }
    g_free(title);
    g_free(text);
    g_free(where);
    g_free(body);
}

static void then_type(GPtrArray *local, gpointer user);

static void type_file(void)
{
    if (!app.connected || app.busy)
        return;
    if (needs_fetch(here())) {
        bring_chosen(then_type);
        return;
    }
    Row *r = picked_one(here()->pick);
    if (r && !r->folder)
        type_local(r);
    g_clear_object(&r);
}

/* --- the session's temporary folder --------------------------------------- */

/*
 * One folder for the whole session, removed when the window closes. Copies
 * fetched from a web page land in it, and so does the copy of a CP/M file being
 * edited, which gets a folder of its own inside it so that two files with the
 * same name cannot tread on each other.
 */
static const char *temp_folder(void)
{
    if (!app.temp) {
        GError *e = NULL;
        app.temp = g_dir_make_tmp("pipline-XXXXXX", &e);
        if (!app.temp) {
            complain(e->message);
            g_clear_error(&e);
        }
    }
    return app.temp;
}

/* Empties a folder and removes it. */
static void remove_tree(const char *path)
{
    GDir *d = g_dir_open(path, 0, NULL);
    for (const char *name; d && (name = g_dir_read_name(d));) {
        char *sub = g_build_filename(path, name, NULL);
        /* A link is removed, never followed, so nothing outside here can go. */
        if (!g_file_test(sub, G_FILE_TEST_IS_SYMLINK) && g_file_test(sub, G_FILE_TEST_IS_DIR))
            remove_tree(sub);
        else
            g_unlink(sub);
        g_free(sub);
    }
    if (d)
        g_dir_close(d);
    g_rmdir(path);
}

static void temp_clear(void)
{
    if (app.temp)
        remove_tree(app.temp);
    g_clear_pointer(&app.temp, g_free);
}

/* --- opening a file in an editor ----------------------------------------- */

/*
 * Whatever the desktop uses for that kind of file, unless a program is named in
 * Settings. The desktop's own choice means this needs no setting at all, and it
 * is the part that would still work on a Mac.
 */
static gboolean open_in_editor(const char *path, const char *name)
{
    char *cmd = g_key_file_get_string(app.settings, "window", "editor", NULL);
    GError *e = NULL;
    gboolean ok;
    if (cmd && *g_strstrip(cmd)) {
        char *quoted = g_shell_quote(path);
        char *line = g_strdup_printf("%s %s", cmd, quoted);
        ok = g_spawn_command_line_async(line, &e);
        g_free(line);
        g_free(quoted);
    } else {
        char *uri = g_filename_to_uri(path, NULL, &e);
        ok = uri && g_app_info_launch_default_for_uri(uri, NULL, &e);
        g_free(uri);
    }
    if (!ok) {
        char *text = g_strdup_printf("Cannot open %s: %s", name,
                                     e ? e->message : "no program would take it");
        complain(text);
        g_free(text);
    }
    g_clear_error(&e);
    g_free(cmd);
    return ok;
}

static void pc_edit(void)
{
    Row *r = picked_one(here()->pick);
    if (r && !r->folder)
        open_in_editor(r->path, r->name);
    g_clear_object(&r);
}

/* --- editing a file that is on the machine -------------------------------- */

/*
 * A copy comes over into a folder of its own, the editor opens it, and a small
 * window stays up while the person works. They say when it goes back, rather
 * than it being offered each time the file is saved: an editor that saves on a
 * timer would ask over and over, and several of them save by writing a new file
 * and renaming it over the old, which is not something to read as "they pressed
 * save".
 *
 * An Edit keeps its own copy of the drive and of the text conversion, because
 * the drive chooser and the tick may well have moved on by the time they
 * finish. If the drive letter has since become a different disk,
 * link_check_drive refuses the send and says so.
 */
struct Edit {
    GtkWidget *window, *send, *cancel;
    char *folder;               /* holds the copy, removed with this window */
    char *path;                 /* the copy on this PC */
    char *name;                 /* what it is called on CP/M */
    Drive *drive;
    gboolean convert;
    gboolean sending;           /* a send is with the worker: do not close yet */
    gint64 size, time;          /* the copy as it was fetched, or last sent */
};

static void edit_closed(GtkWidget *w, gpointer user);

static void edit_free(Edit *e)
{
    if (e->window) {
        /* The main window is closing with this one still up. */
        g_signal_handlers_disconnect_by_func(e->window, G_CALLBACK(edit_closed), e);
        gtk_window_destroy(GTK_WINDOW(e->window));
    }
    remove_tree(e->folder);
    g_free(e->folder);
    g_free(e->path);
    g_free(e->name);
    g_clear_pointer(&e->drive, drive_free);
    g_free(e);
}

static void edit_closed(GtkWidget *w, gpointer user)
{
    Edit *e = user;
    (void)w;
    e->window = NULL;                   /* it is already going */
    if (app.edits)
        g_ptr_array_remove(app.edits, e);       /* which frees it, and the copy with it */
}

/* An Edit whose window is still on screen. A job can come back after it closed. */
static Edit *edit_live(Edit *e)
{
    guint at;
    return e && app.edits && g_ptr_array_find(app.edits, e, &at) ? e : NULL;
}

/* Send it back waits on the machine. Cancel waits only on this window's send. */
static void edits_sensitive(gboolean on)
{
    for (guint i = 0; app.edits && i < app.edits->len; i++) {
        Edit *e = app.edits->pdata[i];
        gtk_widget_set_sensitive(e->send, on);
        gtk_widget_set_sensitive(e->cancel, !e->sending);
    }
}

/* The copy as it stands, so a later change can be noticed. */
static void edit_remember(Edit *e)
{
    struct stat st;
    gboolean there = stat(e->path, &st) == 0;
    e->size = there ? st.st_size : -1;
    e->time = there ? st.st_mtime : -1;
}

/*
 * Only used to decide whether closing needs a warning. A save in the same
 * second as the fetch, leaving the same size, is missed, which costs a warning
 * and nothing else. Send it back never leans on this.
 */
static gboolean edit_changed(Edit *e)
{
    struct stat st;
    if (stat(e->path, &st) != 0)
        return FALSE;                   /* gone, so there is nothing to send */
    return st.st_size != e->size || st.st_mtime != e->time;
}

static void done_edit_send(Job *j)
{
    Edit *e = edit_live(j->edit);
    if (e)
        e->sending = FALSE;             /* first, so no outcome leaves it stuck open */
    if (j->error) {
        complain(j->error->message);
        return;
    }
    const Item *it = j->items->len ? j->items->pdata[0] : NULL;
    char *text = g_strdup_printf("%s%s %s %c:.", j->cancelled ? "Cancelled. " : "",
                                 it ? it->name : "The file",
                                 j->good ? "went back to" : "did not go back to",
                                 j->drive->letter);
    Side *s = cpm_panel();
    if (j->files && s)
        show_files(s, j->files, text);
    else
        say(text);
    if (j->bad->len) {
        char *all = g_strdup_printf("%s\n%s", text, j->bad->str);
        complain(all);
        g_free(all);
    }
    g_free(text);
    /*
     * The file is back, so there is nothing left for the window to do. A send
     * that failed leaves it up instead, with the copy and its changes still
     * there, so trying again costs nothing. Nothing may touch the Edit after
     * this: closing it frees it, and the copy with it.
     */
    if (e && j->good)
        gtk_window_destroy(GTK_WINDOW(e->window));
}

static void edit_send(Edit *e)
{
    if (!app.worker || !app.connected || app.busy)
        return;
    Job *j = job_new(run_send, done_edit_send);
    j->side = cpm_panel();
    j->drive = drive_copy(e->drive);
    j->convert = e->convert;
    j->items = g_ptr_array_new_with_free_func((GDestroyNotify)item_free);
    Item *it = g_new0(Item, 1);
    it->path = g_strdup(e->path);
    it->name = g_strdup(e->name);
    it->replace = TRUE;
    g_ptr_array_add(j->items, it);
    j->edit = e;
    e->sending = TRUE;
    j->label = g_strdup_printf("Sending %s back to %c:", e->name, e->drive->letter);
    start(j->label, j);
}

static gboolean edit_closing(GtkWindow *w, gpointer user)
{
    Edit *e = user;
    (void)w;
    if (e->sending) {
        complain("Wait for the file to finish going back. It can be stopped from the main "
                 "window.");
        return TRUE;                    /* it stays open */
    }
    if (edit_changed(e)) {
        char *text = g_strdup_printf("%s has been saved, but not sent back to %c:. Closing this "
                                     "removes the copy, and those changes with it.",
                                     e->name, e->drive->letter);
        gboolean go = confirm("Changes not sent back", text, NULL, "Remove it");
        g_free(text);
        if (!go)
            return TRUE;
    }
    return FALSE;
}

static void edit_cancelled(Edit *e) { gtk_window_close(GTK_WINDOW(e->window)); }

static void edit_window(Edit *e)
{
    e->window = gtk_window_new();
    char *title = g_strdup_printf("Editing %c:%s", e->drive->letter, e->name);
    gtk_window_set_title(GTK_WINDOW(e->window), title);
    gtk_window_set_transient_for(GTK_WINDOW(e->window), app.window);
    gtk_window_set_resizable(GTK_WINDOW(e->window), FALSE);

    GtkWidget *box = vbox();
    gtk_widget_set_margin_top(box, 12);
    gtk_widget_set_margin_bottom(box, 12);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    char *said = g_strdup_printf("A copy of %c:%s is open in your editor.\n\n"
                                 "Save it there, then press Send it back. The file on %c: is "
                                 "replaced and this window closes.\nCancel closes it without "
                                 "sending. Either way the copy is removed from this PC.",
                                 e->drive->letter, e->name, e->drive->letter);
    GtkWidget *what = gtk_label_new(said);
    gtk_label_set_xalign(GTK_LABEL(what), 0);
    add(box, what);
    GtkWidget *where = gtk_label_new(e->path);
    gtk_label_set_xalign(GTK_LABEL(where), 0);
    gtk_label_set_selectable(GTK_LABEL(where), TRUE);
    gtk_widget_add_css_class(where, "dim-label");
    set_tip(where, "Where the copy is, in case you want to open it by hand");
    add(box, where);

    GtkWidget *row = hbox();
    gtk_widget_set_halign(row, GTK_ALIGN_END);
    gtk_widget_set_margin_top(row, 6);
    e->cancel = gtk_button_new_with_label("Cancel");
    set_tip(e->cancel, "Closes this without sending, and removes the copy from this PC");
    g_signal_connect_swapped(e->cancel, "clicked", G_CALLBACK(edit_cancelled), e);
    e->send = gtk_button_new_with_label("Send it back");
    set_tip(e->send, "Replaces the file on the machine with this copy, and closes this");
    g_signal_connect_swapped(e->send, "clicked", G_CALLBACK(edit_send), e);
    gtk_widget_set_sensitive(e->send, app.connected && !app.busy);
    add(row, e->cancel);
    add(row, e->send);
    add(box, row);

    gtk_window_set_child(GTK_WINDOW(e->window), box);
    g_signal_connect(e->window, "close-request", G_CALLBACK(edit_closing), e);
    g_signal_connect(e->window, "destroy", G_CALLBACK(edit_closed), e);
    gtk_window_present(GTK_WINDOW(e->window));
    g_free(said);
    g_free(title);
}

/* The copy is here. Open the editor, and only then put the window up. */
static void done_edit(Job *j)
{
    Item *it = j->items->pdata[0];
    char *folder = g_path_get_dirname(it->path);
    if (j->cancelled || j->error || j->bad->len || !j->good) {
        if (j->cancelled)
            say("Cancelled.");
        else
            complain(j->error ? j->error->message : j->bad->str);
        remove_tree(folder);
        g_free(folder);
        return;
    }
    Edit *e = g_new0(Edit, 1);
    e->folder = folder;                 /* takes it */
    e->path = g_strdup(it->path);
    e->name = g_strdup(it->name);
    e->drive = drive_copy(j->drive);
    e->convert = j->convert;
    edit_remember(e);
    if (!open_in_editor(e->path, e->name)) {
        edit_free(e);
        return;
    }
    say("Ready.");
    if (!app.edits)
        app.edits = g_ptr_array_new_with_free_func((GDestroyNotify)edit_free);
    g_ptr_array_add(app.edits, e);
    edit_window(e);
}

static void cpm_edit(void)
{
    Row *r = picked_one(here()->pick);
    Drive *d = chosen_drive();
    if (!r || !d || !app.worker || !app.connected || app.busy) {
        g_clear_object(&r);
        return;
    }
    const char *temp = temp_folder();
    char *folder = temp ? g_build_filename(temp, "edit-XXXXXX", NULL) : NULL;
    if (!folder || !g_mkdtemp_full(folder, 0700)) {
        if (folder)
            complain("Cannot make a folder to hold the copy.");
        g_free(folder);
        g_object_unref(r);
        return;
    }
    Job *j = job_new(run_receive, done_edit);
    j->drive = drive_copy(d);
    j->convert = gtk_check_button_get_active(GTK_CHECK_BUTTON(app.convert));
    j->items = g_ptr_array_new_with_free_func((GDestroyNotify)item_free);
    Item *it = g_new0(Item, 1);
    it->name = g_strdup(r->name);
    char *pc_name = g_strdelimit(g_strdup(it->name), "/", '-');
    it->path = g_build_filename(folder, pc_name, NULL);
    g_ptr_array_add(j->items, it);
    j->label = g_strdup_printf("Reading %s to edit it", it->name);
    start(j->label, j);
    g_free(pc_name);
    g_free(folder);
    g_object_unref(r);
}

/* A fetched copy of a web file is thrown away, so Edit stays off for a page. */
static void edit_clicked(void)
{
    if (here()->kind == PLACE_CPM)
        cpm_edit();
    else if (here()->kind == PLACE_PC)
        pc_edit();
}

/* --- a web page in the left panel ---------------------------------------- */

/*
 * Typing an http or https address in the left path box lists that page instead
 * of a folder. It is meant for the plain index pages software mirrors put up.
 *
 * Nothing on a page can be changed, so Delete, Rename and New folder switch
 * off, and so does Copy to PC, because no folder on this PC is showing to copy
 * into. Copy to CP/M, View and Type the file in all work: each one first
 * fetches what is needed into a temporary folder and then does the usual thing
 * with it.
 */

static void set_busy(gboolean on, const char *message)
{
    app.busy = on;
    if (message)
        say(message);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app.bar), 0);
    update_buttons();
}

/* --- showing a page ------------------------------------------------------ */

static void web_listed(GPtrArray *items, GBytes *data, GError *e, gpointer user)
{
    Side *s = user;
    (void)data;
    if (e) {
        set_busy(FALSE, "Could not read the page.");
        if (!g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            complain(e->message);
        return;
    }
    g_list_store_remove_all(s->files);
    for (guint i = 0; i < items->len; i++) {
        WebItem *w = items->pdata[i];
        Row *r = g_object_new(ROW_TYPE, NULL);
        r->name = g_strdup(w->name);
        r->path = g_strdup(w->url);     /* the address, where a local row holds a path */
        r->folder = w->folder;
        r->read_only = TRUE;
        /* A page does not say how big a file is, and asking would be a visit each. */
        r->size = -1;
        g_list_store_append(s->files, r);
        g_object_unref(r);
    }
    char *text = g_strdup_printf("%u thing%s on the page", items->len,
                                 items->len == 1 ? "" : "s");
    set_busy(FALSE, text);
    g_free(text);
}

static void set_url(Side *s, const char *url)
{
    g_free(s->url);
    s->url = g_strdup(url);
    s->kind = PLACE_WEB;
    place_shown(s);
    g_clear_object(&s->watch);          /* nothing local to watch while a page is showing */
    gtk_editable_set_text(GTK_EDITABLE(s->path), s->url);
    gtk_selection_model_unselect_all(GTK_SELECTION_MODEL(s->pick));
    g_list_store_remove_all(s->files);
    char *text = g_strdup_printf("Reading %s", s->url);
    set_busy(TRUE, text);
    g_free(text);
    web_list(s->url, web_listed, s);
}

/* --- fetching before doing something with it ----------------------------- */

typedef struct {
    GPtrArray *rows;                    /* what to fetch, addresses in path */
    GPtrArray *local;                   /* the copies that came down */
    guint at;
    char *dir;                          /* where they land */
    void (*then)(GPtrArray *local, gpointer user);   /* takes the copies */
    gpointer user;
} Fetch;

static void fetch_free(Fetch *f)
{
    g_clear_pointer(&f->rows, g_ptr_array_unref);
    g_clear_pointer(&f->local, g_ptr_array_unref);
    g_free(f->dir);
    g_free(f);
}

static void fetch_progress(gsize done, gsize total, gpointer user)
{
    Fetch *f = user;
    Row *src = f->rows->pdata[f->at];
    char *size = g_format_size(done);
    char *text = total ? g_strdup_printf("Getting %s  (%u of %u)", src->name, f->at + 1,
                                         f->rows->len)
                       : g_strdup_printf("Getting %s  %s", src->name, size);
    say(text);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app.bar),
                                  total ? MIN(1.0, (double)done / total) : 0);
    g_free(text);
    g_free(size);
}

static void fetch_next(Fetch *f);

static void fetched_one(GPtrArray *items, GBytes *data, GError *e, gpointer user)
{
    (void)items, (void)data;
    Fetch *f = user;
    if (e) {
        set_busy(FALSE, "Stopped.");
        if (!g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED))
            complain(e->message);
        fetch_free(f);
        return;
    }
    Row *src = f->rows->pdata[f->at];
    Row *r = g_object_new(ROW_TYPE, NULL);
    r->name = g_strdup(src->name);
    r->path = g_build_filename(f->dir, src->name, NULL);
    g_ptr_array_add(f->local, r);
    f->at++;
    fetch_next(f);
}

static void fetch_next(Fetch *f)
{
    if (f->at >= f->rows->len) {
        void (*then)(GPtrArray *, gpointer) = f->then;
        gpointer user = f->user;
        GPtrArray *local = g_steal_pointer(&f->local);
        fetch_free(f);
        set_busy(FALSE, NULL);
        then(local, user);
        return;
    }
    Row *src = f->rows->pdata[f->at];
    char *path = g_build_filename(f->dir, src->name, NULL);
    GFile *file = g_file_new_for_path(path);
    GError *e = NULL;
    GFileOutputStream *out = g_file_replace(file, NULL, FALSE, G_FILE_CREATE_NONE, NULL, &e);
    g_object_unref(file);
    g_free(path);
    if (!out) {
        set_busy(FALSE, "Could not save it.");
        complain(e->message);
        g_clear_error(&e);
        fetch_free(f);
        return;
    }
    fetch_progress(0, 0, f);
    web_fetch_to(src->path, G_OUTPUT_STREAM(out), 0, fetch_progress, fetched_one, f);
    g_object_unref(out);
}

/* Fetch what is chosen on the page into dir, then hand the copies to then.
 * Reached through bring_chosen_to, which picks between this and the card. */
static void fetch_chosen_to(Side *from, const char *dir,
                            void (*then)(GPtrArray *local, gpointer user), gpointer user)
{
    GPtrArray *rows = chosen(from->pick);
    for (guint i = rows->len; i-- > 0;)
        if (((Row *)rows->pdata[i])->folder)
            g_ptr_array_remove_index(rows, i);
    if (!rows->len || !dir) {
        g_ptr_array_unref(rows);
        return;
    }
    Fetch *f = g_new0(Fetch, 1);
    f->dir = g_strdup(dir);
    f->user = user;
    f->rows = rows;
    f->local = g_ptr_array_new_with_free_func(g_object_unref);
    f->then = then;
    set_busy(TRUE, NULL);
    fetch_next(f);
}

/* Into the temporary folder, for something that then wants the bytes. */

/* --- a CompactFlash card in a panel -------------------------------------- */

/*
 * The same slices the machine boots, read in a PC card reader. A listing that
 * crawls over the serial console comes back at disk speed here.
 *
 * Read only, so like a web page this panel cannot be written to, and the
 * actions that need the bytes fetch into the session's temporary folder first
 * and then do the ordinary thing with the copies. That is why they share the
 * then_copy, then_view, then_type and then_unpack endings with the page.
 *
 * There is one card for the whole program rather than one per panel, because
 * there is one reader and because opening it twice would mean being asked for
 * the password twice. A panel holds only which slice it is showing.
 */

static void card_relist(Side *s);

/*
 * The user area goes in Notes because a card is the only place it can be seen.
 * A job over the serial port runs in whatever user area the machine is in, and
 * STAT never says which that is.
 */
static char *card_notes(const CardFile *f)
{
    GString *out = g_string_new(NULL);
    if (f->user)
        g_string_append_printf(out, "user %d", f->user);
    if (f->read_only)
        g_string_append_printf(out, "%sread only", out->len ? ", " : "");
    if (f->system)
        g_string_append_printf(out, "%ssystem", out->len ? ", " : "");
    return g_string_free(out, FALSE);
}

/* The directory entry a row came from, which is where its blocks are. */
static const CardFile *card_file_of(Side *s, Row *r)
{
    for (guint i = 0; s->card_files && i < s->card_files->len; i++) {
        const CardFile *f = s->card_files->pdata[i];
        if (f->user == r->user && !strcmp(f->name, r->name))
            return f;
    }
    return NULL;
}

static void card_listed(GPtrArray *files, guint junk, GError *e, gpointer user)
{
    Side *s = user;
    if (e) {
        set_busy(FALSE, "The card could not be read.");
        complain(e->message);
        return;
    }
    g_clear_pointer(&s->card_files, g_ptr_array_unref);
    s->card_files = g_ptr_array_ref(files);
    g_list_store_remove_all(s->files);
    for (guint i = 0; i < files->len; i++) {
        const CardFile *f = files->pdata[i];
        Row *r = g_object_new(ROW_TYPE, NULL);
        r->name = g_strdup(f->name);
        r->size = (gint64)f->records * 128;
        r->user = f->user;
        r->read_only = TRUE;            /* nothing here writes to a card */
        r->notes = card_notes(f);
        g_list_store_append(s->files, r);
        g_object_unref(r);
    }
    /*
     * A slice that was never used is not an empty directory, it is whatever was
     * on the card before. Saying so is better than showing nothing and leaving
     * the person to wonder which of the two it is.
     */
    char *text;
    if (!card_dir_is_cpm(card_dir_size(card_get_layout(app.card)), junk))
        text = g_strdup_printf("Slice %u has no CP/M directory. It has probably never been "
                               "used: CLRDIR on the machine would make it ready.", s->slice);
    else
        text = g_strdup_printf("%u file%s in slice %u", files->len, files->len == 1 ? "" : "s",
                               s->slice);
    set_busy(FALSE, text);
    g_free(text);
}

/* Read the slice this panel is showing. */
static void card_relist(Side *s)
{
    if (!app.card || s->kind != PLACE_CARD)
        return;
    char *text = g_strdup_printf("Reading slice %u", s->slice);
    set_busy(TRUE, text);
    g_free(text);
    card_list_async(app.card, s->slice, card_listed, s);
}

/*
 * The chooser holds the slices that have a CP/M directory, not every slice the
 * card has room for. This card has room for 64 and six are in use, and offering
 * all 64 said nothing about which was which.
 *
 * The row number is therefore not the slice number, so both ways round go
 * through card_used_slices.
 */
static void card_fill_slices(Side *s)
{
    const GArray *used = app.card ? card_used_slices(app.card) : NULL;
    GtkStringList *list = gtk_string_list_new(NULL);
    int at = -1;
    for (guint i = 0; used && i < used->len; i++) {
        guint32 which = g_array_index(used, guint32, i);
        char *label = g_strdup_printf("Slice %u", which);
        gtk_string_list_append(list, label);
        if (which == s->slice)
            at = (int)i;
        g_free(label);
    }
    /* The slice last looked at may not be one of them, so fall back to the first. */
    if (at < 0 && used && used->len) {
        at = 0;
        s->slice = g_array_index(used, guint32, 0);
    }
    s->filling = TRUE;
    gtk_drop_down_set_model(s->slice_pick, G_LIST_MODEL(list));
    gtk_drop_down_set_selected(s->slice_pick, at >= 0 ? (guint)at : GTK_INVALID_LIST_POSITION);
    s->filling = FALSE;
    g_object_unref(list);
}

static void card_opened(Card *c, GError *e, gpointer user)
{
    Side *s = user;
    if (!c) {
        set_busy(FALSE, "No card is open.");
        complain(e->message);
        return;
    }
    g_clear_pointer(&app.card, card_close);
    app.card = c;
    g_free(app.card_path);
    app.card_path = g_strdup(card_path(c));
    const CardLayout *l = card_get_layout(c);
    const GArray *used = card_used_slices(c);
    char *size = g_format_size(card_size(c));
    char *text = g_strdup_printf("%s, %s. %u slice%s in use, of %u the card has room for.",
                                 card_path(c), size, used->len, used->len == 1 ? "" : "s",
                                 l->slices);
    set_busy(FALSE, text);
    g_free(text);
    g_free(size);
    for (int i = 0; i < 2; i++) {
        Side *p = &app.side[i];
        if (p->kind != PLACE_CARD)
            continue;
        /* Name the card that is now open, so the chooser does not sit on the
         * image row after an image has been opened from it. */
        card_fill_cards(p);
        card_fill_slices(p);
        if (p != s) {
            /* Its listing came off whatever card was open before. Rather than
             * read two slices at once, empty it and let Refresh fill it. */
            g_clear_pointer(&p->card_files, g_ptr_array_unref);
            g_list_store_remove_all(p->files);
        }
    }
    card_relist(s);
}

/* Open a card, or reuse the one already open when it is the same one. */
static void card_use(Side *s, const char *path)
{
    if (!path || !*path)
        return;
    if (app.card && !g_strcmp0(app.card_path, path)) {
        card_fill_slices(s);
        card_relist(s);
        return;
    }
    char *text = g_strdup_printf("Opening %s", path);
    set_busy(TRUE, text);
    g_free(text);
    card_open_async(path, card_opened, s);
}

/*
 * What the chooser offers: whatever is in a reader now, the card already open,
 * and a way to reach an image file. An image needs no permission at all, which
 * is how this was built and tested, so it is worth having in the list.
 */
#define CARD_PICK_IMAGE "An image file..."

static const char *card_fill_cards(Side *s)
{
    GtkStringList *list = gtk_string_list_new(NULL);
    /* Each row shows the size beside the card, so anything odd in the list is
     * plain to see. card_paths is what each row actually means. */
    g_clear_pointer(&s->card_paths, g_ptr_array_unref);
    s->card_paths = g_ptr_array_new_with_free_func(g_free);
    GPtrArray *found = card_devices();
    int at = -1;
    for (guint i = 0; i < found->len; i++) {
        const CardDevice *dev = found->pdata[i];
        char *size = g_format_size(dev->size);
        char *label = g_strdup_printf("%s   %s", dev->path, size);
        gtk_string_list_append(list, label);
        g_ptr_array_add(s->card_paths, g_strdup(dev->path));
        if (!g_strcmp0(dev->path, app.card_path))
            at = (int)i;
        g_free(label);
        g_free(size);
    }
    /*
     * The card last used stays in the list whether or not it is in the reader,
     * so an image opened yesterday can be picked again without browsing for it.
     * Being in the list does not mean it is open: app.card says that.
     */
    if (app.card_path && at < 0) {
        gtk_string_list_append(list, app.card_path);
        g_ptr_array_add(s->card_paths, g_strdup(app.card_path));
        at = (int)s->card_paths->len - 1;
    }
    /* Nothing remembered, but there is a card in the reader: that is the one. */
    if (at < 0 && s->card_paths->len)
        at = 0;
    gtk_string_list_append(list, CARD_PICK_IMAGE);
    g_ptr_array_add(s->card_paths, NULL);       /* the image row names no card */
    s->filling = TRUE;
    gtk_drop_down_set_model(s->cards, G_LIST_MODEL(list));
    gtk_drop_down_set_selected(s->cards, at >= 0 ? (guint)at : GTK_INVALID_LIST_POSITION);
    s->filling = FALSE;
    gboolean none = found->len == 0;
    g_ptr_array_unref(found);
    g_object_unref(list);
    if (at < 0 && none)
        say("No card is in the reader. Put one in and press Refresh, or choose an image file.");
    return at >= 0 ? s->card_paths->pdata[at] : NULL;
}

static void card_image_picked(GObject *dialog, GAsyncResult *result, gpointer user)
{
    GFile *f = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(dialog), result, NULL);
    char *path = f ? g_file_get_path(f) : NULL;
    if (path)
        card_use(user, path);
    else
        card_fill_cards(user);          /* put the chooser back as it was */
    g_clear_object(&f);
    g_free(path);
}

static void card_chosen(GObject *o, GParamSpec *ps, gpointer user)
{
    Side *s = user;
    (void)o, (void)ps;
    guint at = gtk_drop_down_get_selected(s->cards);
    if (s->filling || app.busy || !s->card_paths || at >= s->card_paths->len)
        return;
    const char *pick = s->card_paths->pdata[at];
    if (!pick) {                        /* the image row */
        GtkFileDialog *d = gtk_file_dialog_new();
        gtk_file_dialog_set_title(d, "Open a card image");
        gtk_file_dialog_open(d, app.window, NULL, card_image_picked, s);
        g_object_unref(d);
        return;
    }
    card_use(s, pick);
}

static void card_slice_chosen(GObject *o, GParamSpec *ps, gpointer user)
{
    Side *s = user;
    (void)o, (void)ps;
    if (s->filling || app.busy)
        return;
    guint at = gtk_drop_down_get_selected(s->slice_pick);
    const GArray *used = app.card ? card_used_slices(app.card) : NULL;
    if (!used || at >= used->len)
        return;
    s->slice = g_array_index(used, guint32, at);
    card_relist(s);
}

/* Refresh looks for a card again, since one may have just been put in. */
static void card_refresh_clicked(GtkButton *b, gpointer user)
{
    Side *s = user;
    (void)b;
    if (app.busy)
        return;
    const char *pick = card_fill_cards(s);
    if (app.card)
        card_relist(s);
    else if (pick)
        card_use(s, pick);
}

/* --- fetching off the card ----------------------------------------------- */

/*
 * The same shape as the page's fetch, and it ends in the same four functions,
 * so copying, viewing, typing in and unpacking all work without knowing which
 * of the two the files came from.
 */
typedef struct {
    Side *from;
    GPtrArray *rows;                    /* card rows */
    GPtrArray *local;                   /* the copies that landed */
    guint at;
    char *dir;
    void (*then)(GPtrArray *local, gpointer user);
    gpointer user;
} CardFetch;

static void card_fetch_free(CardFetch *f)
{
    g_clear_pointer(&f->rows, g_ptr_array_unref);
    g_clear_pointer(&f->local, g_ptr_array_unref);
    g_free(f->dir);
    g_free(f);
}

static void card_fetch_next(CardFetch *f);

static void card_fetch_progress(gsize done, gsize total, gpointer user)
{
    CardFetch *f = user;
    Row *src = f->rows->pdata[f->at];
    char *text = g_strdup_printf("Getting %s  (%u of %u)", src->name, f->at + 1, f->rows->len);
    say(text);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app.bar),
                                  total ? MIN(1.0, (double)done / total) : 0);
    g_free(text);
}

/*
 * Files in different user areas can share a name, which no folder on this PC
 * can, so a copy of one out of user 3 is named u3-NAME to keep them apart. User
 * 0 is left alone, since that is nearly always what a person is looking at.
 */
static char *card_local_name(Row *r)
{
    char *safe = g_strdelimit(g_strdup(r->name), "/", '-');
    char *out = r->user ? g_strdup_printf("u%d-%s", r->user, safe) : g_strdup(safe);
    g_free(safe);
    return out;
}

static void card_fetched_one(GBytes *data, GError *e, gpointer user)
{
    CardFetch *f = user;
    Row *src = f->rows->pdata[f->at];
    if (e) {
        set_busy(FALSE, "Stopped.");
        if (!g_error_matches(e, CARD_ERROR, CARD_CANCELLED))
            complain(e->message);
        card_fetch_free(f);
        return;
    }
    char *name = card_local_name(src);
    char *path = g_build_filename(f->dir, name, NULL);
    gsize n = 0;
    const char *p = g_bytes_get_data(data, &n);
    GError *bad = NULL;
    if (!g_file_set_contents_full(path, p ? p : "", (gssize)n,
                                  G_FILE_SET_CONTENTS_CONSISTENT, 0644, &bad)) {
        set_busy(FALSE, "Could not save it.");
        complain(bad->message);
        g_clear_error(&bad);
        g_free(path);
        g_free(name);
        card_fetch_free(f);
        return;
    }
    Row *r = g_object_new(ROW_TYPE, NULL);
    r->name = name;                     /* takes it */
    r->path = path;                     /* takes it */
    g_ptr_array_add(f->local, r);
    f->at++;
    card_fetch_next(f);
}

static void card_fetch_next(CardFetch *f)
{
    if (f->at >= f->rows->len) {
        void (*then)(GPtrArray *, gpointer) = f->then;
        gpointer user = f->user;
        GPtrArray *local = g_steal_pointer(&f->local);
        card_fetch_free(f);
        set_busy(FALSE, NULL);
        then(local, user);
        return;
    }
    Row *src = f->rows->pdata[f->at];
    const CardFile *cf = card_file_of(f->from, src);
    if (!cf) {
        set_busy(FALSE, "That file is no longer in the listing. Press Refresh.");
        card_fetch_free(f);
        return;
    }
    card_fetch_progress(0, 0, f);
    card_fetch_async(app.card, f->from->slice, cf, card_fetch_progress, card_fetched_one, f);
}

static void card_fetch_chosen_to(Side *from, const char *dir,
                                 void (*then)(GPtrArray *local, gpointer user), gpointer user)
{
    GPtrArray *rows = chosen(from->pick);
    if (!rows->len || !dir || !app.card) {
        g_ptr_array_unref(rows);
        return;
    }
    CardFetch *f = g_new0(CardFetch, 1);
    f->from = from;
    f->dir = g_strdup(dir);
    f->rows = rows;
    f->local = g_ptr_array_new_with_free_func(g_object_unref);
    f->then = then;
    f->user = user;
    set_busy(TRUE, NULL);
    card_fetch_next(f);
}

/* Either kind of panel whose files have to be brought over before anything. */
static gboolean needs_fetch(Side *s) { return s->kind == PLACE_WEB || s->kind == PLACE_CARD; }

static void bring_chosen_to(Side *from, const char *dir,
                            void (*then)(GPtrArray *local, gpointer user), gpointer user)
{
    if (from->kind == PLACE_CARD)
        card_fetch_chosen_to(from, dir, then, user);
    else
        fetch_chosen_to(from, dir, then, user);
}

static void bring_chosen(void (*then)(GPtrArray *local, gpointer user))
{
    bring_chosen_to(here(), temp_folder(), then, NULL);
}


static void then_copy(GPtrArray *local, gpointer user)
{
    (void)user;
    copy_rows_to_cpm(local);            /* takes them */
}

/* Straight into a folder the person picked, so the copies are theirs to keep. */
static void then_land(GPtrArray *local, gpointer user)
{
    (void)user;
    char *text = g_strdup_printf("Got %u file%s.", local->len, local->len == 1 ? "" : "s");
    say(text);
    g_free(text);
    g_ptr_array_unref(local);
}

static void then_view(GPtrArray *local, gpointer user)
{
    (void)user;
    if (local->len == 1)
        view_local(local->pdata[0]);
    g_ptr_array_unref(local);
}

static void then_type(GPtrArray *local, gpointer user)
{
    (void)user;
    if (local->len == 1)
        type_local(local->pdata[0]);
    g_ptr_array_unref(local);
}

/* --- keeping the terminal text ------------------------------------------ */

#define LOG_MAX (4 << 20)       /* one old log is kept when it passes this */

static char *log_path(void)
{
    return g_build_filename(g_get_user_state_dir(), "rcbus", "pipline.log", NULL);
}

static gboolean log_wanted(void)
{
    return g_key_file_get_boolean(app.settings, "window", "log", NULL);
}

static void log_close(void)
{
    if (app.log) {
        fclose(app.log);
        app.log = NULL;
    }
}

/* Everything the machine sends, as it is shown in the terminal. */
static void log_open(void)
{
    log_close();
    if (!log_wanted())
        return;
    char *path = log_path(), *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);
    /* Keep one old log rather than letting it grow without end. */
    struct stat st;
    if (stat(path, &st) == 0 && st.st_size > LOG_MAX) {
        char *old = g_strconcat(path, ".old", NULL);
        g_rename(path, old);
        g_free(old);
    }
    app.log = fopen(path, "a");
    if (!app.log) {
        char *text = g_strdup_printf("Cannot write the log at %s: %s", path, g_strerror(errno));
        say(text);
        g_free(text);
    }
    g_free(path);
}

static void log_text(const char *text, gsize len)
{
    if (app.log && len) {
        fwrite(text, 1, len, app.log);
        fflush(app.log);        /* so the log is still useful after a crash */
    }
}

/* A line in the log saying a new session started. */
static void log_session(const char *port)
{
    if (!app.log)
        return;
    char *when = g_date_time_format_iso8601(g_date_time_new_now_local());
    fprintf(app.log, "\n--- PIPLine %s %s ---\n", when ? when : "", port ? port : "");
    fflush(app.log);
    g_free(when);
}

static void log_toggled(GtkCheckButton *b)
{
    g_key_file_set_boolean(app.settings, "window", "log",
                           gtk_check_button_get_active(GTK_CHECK_BUTTON(b)));
    log_open();
    if (log_wanted() && app.log) {
        log_session(app.worker ? app.worker->port : NULL);
        char *path = log_path(), *text = g_strdup_printf("Writing the terminal text to %s", path);
        say(text);
        g_free(text);
        g_free(path);
    }
}

/* --- saving what is on the terminal now ---------------------------------- */

static void saved_text(GObject *dialog, GAsyncResult *result, gpointer user)
{
    (void)user;
    GError *e = NULL;
    GFile *f = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(dialog), result, NULL);
    if (!f)
        return;
    GFileOutputStream *out = g_file_replace(f, NULL, FALSE, G_FILE_CREATE_NONE, NULL, &e);
    if (out) {
        vte_terminal_write_contents_sync(VTE_TERMINAL(app.term), G_OUTPUT_STREAM(out),
                                         VTE_WRITE_DEFAULT, NULL, &e);
        g_output_stream_close(G_OUTPUT_STREAM(out), NULL, e ? NULL : &e);
        g_object_unref(out);
    }
    char *path = g_file_get_path(f);
    if (e) {
        char *text = g_strdup_printf("Cannot write %s: %s", path, e->message);
        complain(text);
        g_free(text);
    } else {
        char *text = g_strdup_printf("Saved the terminal text to %s", path);
        say(text);
        g_free(text);
    }
    g_clear_error(&e);
    g_free(path);
    g_object_unref(f);
}

/* Everything the terminal still holds, scrollback included. */
static void save_text(void)
{
    GDateTime *t = g_date_time_new_now_local();
    char *stamp = g_date_time_format(t, "%Y-%m-%d-%H%M");
    char *name = g_strdup_printf("pipline-%s.txt", stamp);
    GtkFileDialog *d = gtk_file_dialog_new();
    gtk_file_dialog_set_title(d, "Save the terminal text");
    gtk_file_dialog_set_initial_name(d, name);
    GFile *where = g_file_new_for_path(here()->folder ? here()->folder : g_get_home_dir());
    gtk_file_dialog_set_initial_folder(d, where);
    gtk_file_dialog_save(d, app.window, NULL, saved_text, NULL);
    g_object_unref(where);
    g_object_unref(d);
    g_free(name);
    g_free(stamp);
    g_date_time_unref(t);
}

/* --- the terminal -------------------------------------------------------- */

/* The machine uses the PC character set. VTE wants UTF-8. */
static void terminal_show(GBytes *bytes)
{
    static const gunichar high[128] = {
        0x00c7, 0x00fc, 0x00e9, 0x00e2, 0x00e4, 0x00e0, 0x00e5, 0x00e7, 0x00ea, 0x00eb, 0x00e8,
        0x00ef, 0x00ee, 0x00ec, 0x00c4, 0x00c5, 0x00c9, 0x00e6, 0x00c6, 0x00f4, 0x00f6, 0x00f2,
        0x00fb, 0x00f9, 0x00ff, 0x00d6, 0x00dc, 0x00a2, 0x00a3, 0x00a5, 0x20a7, 0x0192, 0x00e1,
        0x00ed, 0x00f3, 0x00fa, 0x00f1, 0x00d1, 0x00aa, 0x00ba, 0x00bf, 0x2310, 0x00ac, 0x00bd,
        0x00bc, 0x00a1, 0x00ab, 0x00bb, 0x2591, 0x2592, 0x2593, 0x2502, 0x2524, 0x2561, 0x2562,
        0x2556, 0x2555, 0x2563, 0x2551, 0x2557, 0x255d, 0x255c, 0x255b, 0x2510, 0x2514, 0x2534,
        0x252c, 0x251c, 0x2500, 0x253c, 0x255e, 0x255f, 0x255a, 0x2554, 0x2569, 0x2566, 0x2560,
        0x2550, 0x256c, 0x2567, 0x2568, 0x2564, 0x2565, 0x2559, 0x2558, 0x2552, 0x2553, 0x256b,
        0x256a, 0x2518, 0x250c, 0x2588, 0x2584, 0x258c, 0x2590, 0x2580, 0x03b1, 0x00df, 0x0393,
        0x03c0, 0x03a3, 0x03c3, 0x00b5, 0x03c4, 0x03a6, 0x0398, 0x03a9, 0x03b4, 0x221e, 0x03c6,
        0x03b5, 0x2229, 0x2261, 0x00b1, 0x2265, 0x2264, 0x2320, 0x2321, 0x00f7, 0x2248, 0x00b0,
        0x2219, 0x00b7, 0x221a, 0x207f, 0x00b2, 0x25a0, 0x00a0,
    };
    gsize n;
    const guint8 *p = g_bytes_get_data(bytes, &n);
    GString *out = g_string_sized_new(n);
    for (gsize i = 0; i < n; i++) {
        if (p[i] >= 0x80)
            g_string_append_unichar(out, high[p[i] - 0x80]);
        else if (p[i] != 0x0e && p[i] != 0x0f && p[i] != 0x7f)   /* these would change the letters */
            g_string_append_c(out, p[i]);
    }
    vte_terminal_feed(VTE_TERMINAL(app.term), out->str, out->len);
    log_text(out->str, out->len);
    g_string_free(out, TRUE);
}

static int rows_wanted(void) { return gtk_drop_down_get_selected(app.rows) == 0 ? 24 : 30; }

/* Use the largest letters that show the whole screen: 80 columns, 24 or 30 lines. */
static gboolean terminal_fit(gpointer user)
{
    (void)user;
    app.fit_timer = 0;
    VteTerminal *t = VTE_TERMINAL(app.term);
    int w = gtk_widget_get_width(app.term_area) - 4, h = gtk_widget_get_height(app.term_area) - 4;
    PangoFontDescription *font = pango_font_description_from_string("monospace");
    gtk_widget_set_sensitive(GTK_WIDGET(app.rows), term_fits());
    if (!term_fits()) {
        /* The size chosen in Config. Like any terminal, it fills the pane and the
           columns and lines are what fit. */
        pango_font_description_set_size(font, look_size(3) * PANGO_SCALE);
        vte_terminal_set_font(t, font);
        gtk_widget_set_halign(app.term, GTK_ALIGN_FILL);
        gtk_widget_set_valign(app.term, GTK_ALIGN_FILL);
        pango_font_description_free(font);
        return G_SOURCE_REMOVE;
    }
    gtk_widget_set_halign(app.term, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(app.term, GTK_ALIGN_CENTER);
    int low = 6, high = 48;
    while (low < high) {
        int px = (low + high + 1) / 2;
        pango_font_description_set_absolute_size(font, px * PANGO_SCALE);
        vte_terminal_set_font(t, font);
        if (vte_terminal_get_char_width(t) * 80 <= w &&
            vte_terminal_get_char_height(t) * rows_wanted() <= h)
            low = px;
        else
            high = px - 1;
    }
    pango_font_description_set_absolute_size(font, low * PANGO_SCALE);
    vte_terminal_set_font(t, font);
    vte_terminal_set_size(t, 80, rows_wanted());
    pango_font_description_free(font);
    return G_SOURCE_REMOVE;
}

/* Keeps the columns x lines readout up to date, every frame, while the window is dragged. */
static gboolean show_size(GtkWidget *w, GdkFrameClock *clock, gpointer user)
{
    (void)clock, (void)user;
    static long cols, rows;
    long c = vte_terminal_get_column_count(VTE_TERMINAL(w)), r = vte_terminal_get_row_count(VTE_TERMINAL(w));
    if (c != cols || r != rows) {
        cols = c, rows = r;
        char *text = g_strdup_printf("%ld x %ld", c, r);
        gtk_label_set_text(GTK_LABEL(app.term_size), text);
        g_free(text);
    }
    return G_SOURCE_CONTINUE;
}

static void terminal_resized(void)
{
    if (!app.fit_timer)
        app.fit_timer = g_idle_add(terminal_fit, NULL);
}

static void terminal_commit(VteTerminal *t, const char *text, guint len, gpointer user)
{
    (void)t, (void)user;
    /* Plain ASCII only. CP/M programs such as WordStar use the top bit for their own
       purposes, so other characters are left out rather than sent. */
    GString *out = g_string_new(NULL);
    for (guint i = 0; i < len; i++)
        if (!(text[i] & 0x80))
            g_string_append_c(out, text[i]);
    type_bytes(out->str, out->len);
    g_string_free(out, TRUE);
}

/* The same codes that the machine's own keyboard gives. */
static gboolean terminal_key(GtkEventControllerKey *c, guint key, guint code,
                             GdkModifierType mods, gpointer user)
{
    (void)c, (void)code, (void)user;
    static const struct { guint key; const char *text; } keys[] = {
        { GDK_KEY_Up, "\x1b[A" },       { GDK_KEY_Down, "\x1b[B" },
        { GDK_KEY_Right, "\x1b[C" },    { GDK_KEY_Left, "\x1b[D" },
        { GDK_KEY_Home, "\x1b[1~" },    { GDK_KEY_Insert, "\x1b[2~" },
        { GDK_KEY_Delete, "\x1b[3~" },  { GDK_KEY_End, "\x1b[4~" },
        { GDK_KEY_Page_Up, "\x1b[5~" }, { GDK_KEY_Page_Down, "\x1b[6~" },
        { GDK_KEY_F1, "\x1bOP" },       { GDK_KEY_F2, "\x1bOQ" },
        { GDK_KEY_F3, "\x1bOR" },       { GDK_KEY_F4, "\x1bOS" },
        { GDK_KEY_Return, "\r" },       { GDK_KEY_KP_Enter, "\r" },
        { GDK_KEY_BackSpace, "\b" },    { GDK_KEY_Tab, "\t" },
        { GDK_KEY_Escape, "\x1b" },
    };
    VteTerminal *t = VTE_TERMINAL(app.term);
    gboolean ctrl = mods & GDK_CONTROL_MASK, shift = mods & GDK_SHIFT_MASK;
    if (ctrl && shift && gdk_keyval_to_lower(key) == GDK_KEY_c) {
        vte_terminal_copy_clipboard_format(t, VTE_FORMAT_TEXT);
        return TRUE;
    }
    if (ctrl && shift && gdk_keyval_to_lower(key) == GDK_KEY_v) {
        vte_terminal_paste_clipboard(t);
        return TRUE;
    }
    if (shift && (key == GDK_KEY_Page_Up || key == GDK_KEY_Page_Down)) {
        GtkAdjustment *a = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(t));
        double step = gtk_adjustment_get_page_size(a) / 2;
        gtk_adjustment_set_value(a, gtk_adjustment_get_value(a) +
                                        (key == GDK_KEY_Page_Up ? -step : step));
        return TRUE;
    }
    for (gsize i = 0; i < G_N_ELEMENTS(keys); i++)
        if (keys[i].key == key) {
            GtkAdjustment *a = gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(t));
            gtk_adjustment_set_value(a, gtk_adjustment_get_upper(a));
            type_bytes(keys[i].text, strlen(keys[i].text));
            return TRUE;
        }
    return FALSE;
}

/* --- news from the worker ------------------------------------------------ */

static gboolean deliver(gpointer data)
{
    Message *m = data;
    if (!app.worker || m->worker != app.worker->number)
        return G_SOURCE_REMOVE;
    switch (m->kind) {
    case MSG_TEXT:
        terminal_show(m->bytes);
        break;
    case MSG_CONNECTED:
        app.connected = TRUE;
        log_session(app.worker->port);
        send_rules();
        gtk_widget_grab_focus(app.term);
        read_drives(cpm_panel(), TRUE);
        break;
    case MSG_LOST: {
        char *text = g_steal_pointer(&m->text);
        disconnect_port(text);
        find_ports();
        complain(text);
        g_free(text);
        break;
    }
    case MSG_PROGRESS:
        if (app.busy) {
            say(m->text);
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app.bar),
                                          m->total ? MIN(1.0, (double)m->done / m->total) : 0);
        }
        break;
    case MSG_JOB:
        app.busy = FALSE;
        update_buttons();
        m->job->done(m->job);
        break;
    case MSG_WHERE:
        app.where = m->where;
        g_free(app.where_app);
        app.where_app = g_steal_pointer(&m->text);
        update_buttons();
        break;
    }
    return G_SOURCE_REMOVE;
}

/* --- the window ---------------------------------------------------------- */

static void cell_setup(GtkSignalListItemFactory *f, GtkListItem *item, gpointer user)
{
    (void)f;
    Column col = GPOINTER_TO_INT(user);
    GtkWidget *label = gtk_label_new(NULL);
    gboolean right = col == COL_SIZE || col == COL_BYTES;
    gtk_label_set_xalign(GTK_LABEL(label), right ? 1 : 0);
    if (right)
        gtk_widget_set_margin_end(label, 10);   /* or it sits against the next column */
    g_object_set_data(G_OBJECT(label), "item", item);     /* for the right-click menu */
    if (col != COL_NAME) {
        gtk_list_item_set_child(item, label);
        return;
    }
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_box_append(GTK_BOX(box), gtk_image_new());
    gtk_box_append(GTK_BOX(box), label);
    g_object_set_data(G_OBJECT(box), "item", item);
    gtk_list_item_set_child(item, box);
}

static void cell_bind(GtkSignalListItemFactory *f, GtkListItem *item, gpointer user)
{
    (void)f;
    Column col = GPOINTER_TO_INT(user);
    Row *r = gtk_list_item_get_item(item);
    GtkWidget *child = gtk_list_item_get_child(item);
    char *text = NULL;
    switch (col) {
    case COL_NAME:
        gtk_image_set_from_icon_name(GTK_IMAGE(gtk_widget_get_first_child(child)),
                                     r->folder ? "folder-symbolic" : "text-x-generic-symbolic");
        child = gtk_widget_get_last_child(child);
        text = g_strdup(r->name);
        break;
    case COL_SIZE:
        text = r->folder ? g_strdup("") : g_format_size(r->size);
        break;
    case COL_BYTES:
        text = g_strdup_printf("%'" G_GINT64_FORMAT, r->size);
        break;
    case COL_DATE: {
        GDateTime *t = g_date_time_new_from_unix_local(r->time);
        text = t ? g_date_time_format(t, "%x %H:%M") : g_strdup("");
        g_clear_pointer(&t, g_date_time_unref);
        break;
    }
    case COL_NOTES:
        text = g_strdup(r->notes);
        break;
    }
    gtk_label_set_text(GTK_LABEL(child), text);
    g_free(text);
}

static int compare(gconstpointer a, gconstpointer b, gpointer user)
{
    const Row *x = a, *y = b;
    if (x->folder != y->folder)
        return y->folder - x->folder;
    switch (GPOINTER_TO_INT(user)) {
    case COL_SIZE:
    case COL_BYTES:
        return (x->size > y->size) - (x->size < y->size);
    case COL_DATE:
        return (x->time > y->time) - (x->time < y->time);
    case COL_NOTES:
        return g_strcmp0(x->notes, y->notes);
    default:
        return g_utf8_collate(x->name, y->name);
    }
}

static GtkColumnViewColumn *add_column(GtkColumnView *v, const char *title, Column col, int width)
{
    GtkListItemFactory *f = gtk_signal_list_item_factory_new();
    g_signal_connect(f, "setup", G_CALLBACK(cell_setup), GINT_TO_POINTER(col));
    g_signal_connect(f, "bind", G_CALLBACK(cell_bind), GINT_TO_POINTER(col));
    GtkColumnViewColumn *c = gtk_column_view_column_new(title, f);
    GtkSorter *s = GTK_SORTER(gtk_custom_sorter_new(compare, GINT_TO_POINTER(col), NULL));
    gtk_column_view_column_set_sorter(c, s);
    g_object_unref(s);
    gtk_column_view_column_set_resizable(c, TRUE);
    if (width)
        gtk_column_view_column_set_fixed_width(c, width);
    else
        gtk_column_view_column_set_expand(c, TRUE);
    gtk_column_view_append_column(v, c);
    g_object_unref(c);          /* the view still holds it */
    return c;
}

static GtkColumnView *file_view(GListStore **files, GtkMultiSelection **pick)
{
    GtkColumnView *v = GTK_COLUMN_VIEW(gtk_column_view_new(NULL));
    *files = g_list_store_new(ROW_TYPE);
    GtkSorter *sorter = g_object_ref(gtk_column_view_get_sorter(v));
    GtkSortListModel *sorted = gtk_sort_list_model_new(G_LIST_MODEL(g_object_ref(*files)), sorter);
    *pick = gtk_multi_selection_new(G_LIST_MODEL(sorted));
    gtk_column_view_set_model(v, GTK_SELECTION_MODEL(*pick));
    gtk_column_view_set_enable_rubberband(v, TRUE);
    gtk_widget_add_css_class(GTK_WIDGET(v), "data-table");
    g_signal_connect(*pick, "selection-changed", G_CALLBACK(update_buttons), NULL);
    return v;
}

static GtkWidget *button(const char *label, const char *tip, GCallback clicked)
{
    GtkWidget *b = gtk_button_new_with_label(label);
    set_tip(b, tip);
    g_signal_connect(b, "clicked", clicked, NULL);
    return b;
}


static GtkWidget *scrolled(GtkColumnView *view)
{
    GtkWidget *s = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(s), GTK_WIDGET(view));
    gtk_scrolled_window_set_has_frame(GTK_SCROLLED_WINDOW(s), TRUE);
    gtk_widget_set_vexpand(s, TRUE);
    return s;
}

static void about(void)
{
    GdkTexture *picture = gdk_texture_new_from_resource(PICTURE);
    static const char *const authors[] = { "John Scherer", NULL };
    gtk_show_about_dialog(app.window, "program-name", "PIPLine", "logo", picture, "comments",
                          "Copies files between this PC and a RomWBW CP/M machine over the "
                          "serial port.", "authors", authors, "copyright", "Copyright 2026 John Scherer", "license-type", GTK_LICENSE_MIT_X11,
                          "website", "https://github.com/jrsphoto/PIPline",
                          "website-label", "github.com/jrsphoto/PIPline", NULL);
    g_object_unref(picture);
}

static GtkWidget *build_top(void)
{
    GtkWidget *top = hbox(), *b = gtk_button_new(), *gap = hbox();
    GtkWidget *picture = gtk_image_new_from_resource(PICTURE);
    gtk_image_set_pixel_size(GTK_IMAGE(picture), 48);
    gtk_button_set_child(GTK_BUTTON(b), picture);
    gtk_button_set_has_frame(GTK_BUTTON(b), FALSE);
    set_tip(b, "About PIPLine");
    gtk_widget_set_focusable(b, FALSE);
    g_signal_connect(b, "clicked", G_CALLBACK(about), NULL);

    app.ports = GTK_DROP_DOWN(gtk_drop_down_new(NULL, NULL));
    app.connect = button("Connect", NULL, G_CALLBACK(connect_clicked));
    app.takeover = button("Move console here",
                          "Sends two spaces. Use it at the Boot prompt, when the console is on "
                          "the VGA screen.", G_CALLBACK(takeover_clicked));
    app.convert = gtk_check_button_new_with_label("Convert text files");
    set_tip(app.convert,
                                "Changes Linux line ends to CP/M line ends, and back, in plain "
                                "text files. Programs and other files are never changed.");
    app.rows = GTK_DROP_DOWN(gtk_drop_down_new_from_strings(
        (const char *[]){ "24 lines", "30 lines", NULL }));
    gtk_widget_set_hexpand(gap, TRUE);

    add(top, b);
    add(top, gtk_label_new("Serial Port:"));
    add(top, GTK_WIDGET(app.ports));
    add(top, app.connect);
    add(top, app.takeover);
    add(top, gap);
    add(top, app.convert);
    add(top, gtk_label_new("Terminal:"));
    add(top, GTK_WIDGET(app.rows));
    app.term_size = gtk_label_new("");
    set_tip(app.term_size, "Columns x lines that the terminal shows now");
    gtk_label_set_width_chars(GTK_LABEL(app.term_size), 8);
    gtk_label_set_xalign(GTK_LABEL(app.term_size), 1);
    gtk_widget_add_css_class(app.term_size, "dim-label");
    add(top, app.term_size);
    for (GtkWidget *w = gtk_widget_get_first_child(top); w; w = gtk_widget_get_next_sibling(w))
        gtk_widget_set_valign(w, GTK_ALIGN_CENTER);
    return top;
}

/* Where the machine is, and what to start on it. */
static GtkWidget *build_loader(void)
{
    GtkWidget *row = hbox(), *gap = hbox();
    app.where_label = gtk_label_new("Not connected");
    gtk_label_set_xalign(GTK_LABEL(app.where_label), 0);
    set_tip(app.where_label, "What the machine is doing now, worked out from its console");
    app.boots = GTK_DROP_DOWN(gtk_drop_down_new(NULL, NULL));
    set_tip(GTK_WIDGET(app.boots), "What the Boot button starts");
    app.boot_go = button("Boot", "Takes the machine to its Boot prompt and starts the choice on "
                                 "the left. Everything running on it stops.",
                         G_CALLBACK(boot_clicked));
    GtkWidget *setup = button("Set up...", "Add, change or take out boot choices",
                              G_CALLBACK(show_boot_setup));
    gtk_widget_set_hexpand(gap, TRUE);
    add(row, gtk_label_new("Machine:"));
    add(row, app.where_label);
    add(row, gap);
    add(row, gtk_label_new("Boot to:"));
    add(row, GTK_WIDGET(app.boots));
    add(row, app.boot_go);
    add(row, setup);
    for (GtkWidget *w = gtk_widget_get_first_child(row); w; w = gtk_widget_get_next_sibling(w))
        gtk_widget_set_valign(w, GTK_ALIGN_CENTER);
    return row;
}

static void kind_chosen(GObject *o, GParamSpec *ps, gpointer user);

/* Both panels are the same thing, so both are made here. */
static void build_side(Side *s)
{
    s->kind_pick = GTK_DROP_DOWN(gtk_drop_down_new_from_strings(
        (const char *[]){ "This PC", "A web page", "The machine", "A card in a reader",
                          NULL }));
    set_tip(GTK_WIDGET(s->kind_pick), "What this panel shows");
    g_signal_connect(s->kind_pick, "notify::selected", G_CALLBACK(kind_chosen), s);

    /* A folder or a page: an address box, up one, and Browse. */
    GtkWidget *files_row = hbox();
    s->path = gtk_entry_new();
    gtk_widget_set_hexpand(s->path, TRUE);
    set_tip(s->path, "A folder on this PC, or a web address starting http:// or https://");
    g_signal_connect(s->path, "activate", G_CALLBACK(path_entered), s);
    s->up = gtk_button_new_from_icon_name("go-up-symbolic");
    set_tip(s->up, "Go up one folder");
    g_signal_connect(s->up, "clicked", G_CALLBACK(go_up), s);
    s->browse_b = gtk_button_new_with_label("Browse");
    set_tip(s->browse_b, "Pick a folder on this PC");
    g_signal_connect_swapped(s->browse_b, "clicked", G_CALLBACK(browse_side), s);
    add(files_row, s->path);
    add(files_row, s->up);
    add(files_row, s->browse_b);

    /* The machine: which drive, and read it again. */
    GtkWidget *drive_row = hbox();
    s->drives = GTK_DROP_DOWN(gtk_drop_down_new(NULL, NULL));
    gtk_widget_set_hexpand(GTK_WIDGET(s->drives), TRUE);
    g_signal_connect(s->drives, "notify::selected", G_CALLBACK(drive_chosen), s);
    s->refresh = gtk_button_new_with_label("Refresh");
    set_tip(s->refresh, "Read the drive letters and this drive again");
    g_signal_connect(s->refresh, "clicked", G_CALLBACK(refresh_clicked), s);
    add(drive_row, GTK_WIDGET(s->drives));
    add(drive_row, s->refresh);

    /* A card: which card, which slice, and look again. */
    GtkWidget *card_row = hbox();
    s->cards = GTK_DROP_DOWN(gtk_drop_down_new(NULL, NULL));
    gtk_widget_set_hexpand(GTK_WIDGET(s->cards), TRUE);
    set_tip(GTK_WIDGET(s->cards), "Which card to read. An image file of one can be opened too, "
                                  "and needs no password.");
    g_signal_connect(s->cards, "notify::selected", G_CALLBACK(card_chosen), s);
    s->slice_pick = GTK_DROP_DOWN(gtk_drop_down_new(NULL, NULL));
    set_tip(GTK_WIDGET(s->slice_pick),
            "Which slice. These are the same slices the machine boots and lettered drives.");
    g_signal_connect(s->slice_pick, "notify::selected", G_CALLBACK(card_slice_chosen), s);
    s->card_refresh = gtk_button_new_with_label("Refresh");
    set_tip(s->card_refresh, "Look for a card again, and read this slice again");
    g_signal_connect(s->card_refresh, "clicked", G_CALLBACK(card_refresh_clicked), s);
    add(card_row, GTK_WIDGET(s->cards));
    add(card_row, GTK_WIDGET(s->slice_pick));
    add(card_row, s->card_refresh);

    s->bars = gtk_stack_new();
    gtk_stack_add_named(GTK_STACK(s->bars), files_row, "files");
    gtk_stack_add_named(GTK_STACK(s->bars), drive_row, "drive");
    gtk_stack_add_named(GTK_STACK(s->bars), card_row, "card");
    gtk_widget_set_hexpand(s->bars, TRUE);
    GtkWidget *bar = hbox();
    add(bar, GTK_WIDGET(s->kind_pick));
    add(bar, s->bars);

    s->view = file_view(&s->files, &s->pick);
    /* The colour settings still call these pc and cpm, so that colours saved
     * before the panels became the same thing are not lost. They mean left and
     * right now, and the Settings window says so. */
    gtk_widget_set_name(GTK_WIDGET(s->view), s->which ? "cpm-list" : "pc-list");
    GtkColumnViewColumn *name = add_column(s->view, "Name", COL_NAME, 0);
    s->c_size = add_column(s->view, "Size", COL_SIZE, 90);
    s->c_bytes = add_column(s->view, "Bytes", COL_BYTES, 90);
    s->c_date = add_column(s->view, "Date", COL_DATE, 150);
    s->c_notes = add_column(s->view, "Notes", COL_NOTES, 130);
    gtk_column_view_sort_by_column(s->view, name, GTK_SORT_ASCENDING);
    g_signal_connect(s->view, "activate", G_CALLBACK(side_opened), s);
    g_signal_connect(s->pick, "selection-changed", G_CALLBACK(side_picked), s);
    add_right_click(s);

    s->box = vbox();
    add(s->box, bar);
    add(s->box, scrolled(s->view));
}

/* Point a panel at a different sort of place. */
static void show_place(Side *s, PlaceKind want)
{
    s->kind = want;
    switch (want) {
    case PLACE_PC:
        set_folder(s, s->folder ? s->folder : g_get_home_dir());
        break;
    case PLACE_WEB:
        place_shown(s);
        g_list_store_remove_all(s->files);
        if (s->url) {
            set_url(s, s->url);
        } else {
            gtk_editable_set_text(GTK_EDITABLE(s->path), "");
            gtk_widget_grab_focus(s->path);
            say("Type a web address, such as https://example.com/files/");
        }
        break;
    case PLACE_CPM:
        place_shown(s);
        g_list_store_remove_all(s->files);
        if (app.connected && !app.busy)
            read_drives(s, FALSE);
        else
            say("Connect to the machine first.");
        break;
    case PLACE_CARD: {
        place_shown(s);
        g_list_store_remove_all(s->files);
        g_clear_pointer(&s->card_files, g_ptr_array_unref);
        const char *pick = card_fill_cards(s);
        card_fill_slices(s);
        if (app.card)
            card_relist(s);
        else if (pick)
            card_use(s, pick);          /* asking for this panel is asking for the card */
        break;
    }
    }
    update_buttons();
}

static void kind_chosen(GObject *o, GParamSpec *ps, gpointer user)
{
    Side *s = user;
    (void)o, (void)ps;
    PlaceKind want = (PlaceKind)gtk_drop_down_get_selected(s->kind_pick);
    if (!s->filling && want != s->kind)
        show_place(s, want);
}

static GtkWidget *build_panes(void)
{
    for (int i = 0; i < 2; i++) {
        app.side[i].which = i;
        app.side[i].kind = i ? PLACE_CPM : PLACE_PC;
        build_side(&app.side[i]);
    }

    GtkWidget *middle = vbox();
    app.send = button("Copy  →", NULL, G_CALLBACK(copy_right));
    app.get = button("←  Copy", NULL, G_CALLBACK(copy_left));
    app.type_in = button("Type the file in  →",
                         "Types a text file into Forth or a BASIC on the machine, one line at a "
                         "time, as if you typed it. Nothing is copied and no drive is used.",
                         G_CALLBACK(type_file));
    gtk_widget_set_valign(middle, GTK_ALIGN_CENTER);
    add(middle, app.send);
    add(middle, app.get);
    add(middle, app.type_in);
    GtkWidget *line = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_widget_set_margin_top(line, 12);
    gtk_widget_set_margin_bottom(line, 6);
    add(middle, line);
    app.side_label = gtk_label_new("");
    gtk_widget_add_css_class(app.side_label, "dim-label");
    set_tip(app.side_label, "These buttons work on the list you used last");
    add(middle, app.side_label);
    app.view = button("View", "Shows a file as text, or in hex if it is a program",
                      G_CALLBACK(view_clicked));
    app.edit = button("Edit...", "Opens a file in your editor. A file on the machine comes over "
                                 "first, and can be sent back.",
                      G_CALLBACK(edit_clicked));
    app.ren = button("Rename...", "Gives one file a new name. Key: F2", G_CALLBACK(rename_clicked));
    app.del = button("Delete...", "PC files go to the Trash. CP/M files are erased for good. "
                                  "Key: Delete", G_CALLBACK(delete_clicked));
    app.mkdir = button("New folder...", "Makes a folder on this PC", G_CALLBACK(pc_new_folder));
    add(middle, app.view);
    add(middle, app.edit);
    add(middle, app.ren);
    add(middle, app.del);
    add(middle, app.mkdir);

    GtkWidget *rest = hbox();
    gtk_widget_set_hexpand(app.side[1].box, TRUE);
    gtk_widget_set_margin_start(middle, 6);
    add(rest, middle);
    add(rest, app.side[1].box);
    gtk_widget_set_margin_end(app.side[0].box, 6);
    app.panes = gtk_paned_new(GTK_ORIENTATION_HORIZONTAL);
    gtk_paned_set_start_child(GTK_PANED(app.panes), app.side[0].box);
    gtk_paned_set_end_child(GTK_PANED(app.panes), rest);
    gtk_paned_set_shrink_start_child(GTK_PANED(app.panes), FALSE);
    gtk_paned_set_shrink_end_child(GTK_PANED(app.panes), FALSE);
    gtk_widget_set_vexpand(app.panes, TRUE);
    return app.panes;
}

static GtkWidget *build_status(void)
{
    GtkWidget *line = hbox();
    app.status = gtk_label_new("Not connected");
    gtk_label_set_xalign(GTK_LABEL(app.status), 0);
    gtk_label_set_wrap(GTK_LABEL(app.status), TRUE);
    gtk_widget_set_hexpand(app.status, TRUE);
    app.bar = gtk_progress_bar_new();
    gtk_widget_set_size_request(app.bar, 250, -1);
    gtk_widget_set_valign(app.bar, GTK_ALIGN_CENTER);
    app.cancel = button("Cancel", NULL, G_CALLBACK(cancel_clicked));
    gtk_widget_set_margin_bottom(line, 6);
    add(line, app.status);
    add(line, app.bar);
    add(line, app.cancel);
    return line;
}

/* --- the command box ----------------------------------------------------- */

#define PAST_MAX 50             /* lines kept, newest first */

static void load_past(void)
{
    app.past = g_ptr_array_new_with_free_func(g_free);
    char **saved = g_key_file_get_string_list(app.settings, "command", "past", NULL, NULL);
    for (char **p = saved; p && *p && app.past->len < PAST_MAX; p++)
        g_ptr_array_add(app.past, g_strdup(*p));
    g_strfreev(saved);
}

static void save_past(void)
{
    if (!app.past)
        return;
    g_key_file_set_string_list(app.settings, "command", "past",
                               (const char *const *)app.past->pdata, app.past->len);
}

static void fill_past(void);

/* Newest first, and only once in the list. */
static void remember(const char *text)
{
    for (guint i = 0; i < app.past->len; i++)
        if (!strcmp(app.past->pdata[i], text)) {
            g_ptr_array_remove_index(app.past, i);
            break;
        }
    g_ptr_array_insert(app.past, 0, g_strdup(text));
    if (app.past->len > PAST_MAX)
        g_ptr_array_remove_index(app.past, app.past->len - 1);
    save_past();
    fill_past();
}

/*
 * Tell the link what this machine is like: how to leave each ROM program, which
 * of them has a prompt that reads as CP/M, and any wording its Forth or BASIC
 * refuses a line with. It runs as a job so the worker thread does the writing.
 */
static void run_rules(Job *j, Link *l)
{
    link_forget_programs(l);
    for (guint i = 0; j->found && i < j->found->len; i++) {
        BootItem *b = j->found->pdata[i];
        if (b->name && (b->leave || b->monitor))
            link_set_program(l, b->name, b->leave, b->monitor);
    }
    link_set_refusals(l, (const char *const *)j->items->pdata);
    link_set_pace(l, j->want);
}

static void done_rules(Job *j) { (void)j; }

/* Whenever they change, and once on connecting. */
static void send_rules(void)
{
    if (!app.worker)
        return;
    Job *j = job_new(run_rules, done_rules);
    j->found = g_ptr_array_new_with_free_func((GDestroyNotify)boot_item_free);
    for (guint i = 0; app.boot_list && i < app.boot_list->len; i++)
        g_ptr_array_add(j->found, boot_item_copy(app.boot_list->pdata[i]));
    /* A NULL-ended list, which is what link_set_refusals wants. */
    j->items = g_ptr_array_new_with_free_func(g_free);
    j->want = g_key_file_get_integer(app.settings, "machine", "line-pause", NULL);
    char *words = g_key_file_get_string(app.settings, "machine", "refusals", NULL);
    char **split = words ? g_strsplit(words, ",", -1) : NULL;
    for (char **p = split; p && *p; p++) {
        char *one = g_strstrip(g_strdup(*p));
        if (*one)
            g_ptr_array_add(j->items, one);
        else
            g_free(one);
    }
    g_strfreev(split);
    g_free(words);
    g_ptr_array_add(j->items, NULL);
    g_async_queue_push(app.worker->jobs, j);
}

static void run_cmd(Job *j, Link *l)
{
    char *out = link_run(l, j->line, &j->came_back, &j->error);
    g_free(out);
}

static void done_cmd(Job *j)
{
    app.take_keys = FALSE;
    g_clear_handle_id(&app.hand_over, g_source_remove);
    if (j->error && g_error_matches(j->error, LINK_ERROR, LINK_CANCELLED)) {
        say("Stopped waiting. Anything still running is in the terminal.");
        return;
    }
    if (j->error) {
        complain(j->error->message);
        return;
    }
    if (!j->came_back) {
        char *text = g_strdup_printf("%s is still going. It is yours in the terminal.", j->line);
        say(text);
        g_free(text);
        gtk_widget_grab_focus(app.term);
        return;
    }
    say("Done.");
    /* The line may have made or erased files, so the CP/M list is read again. */
    if (app.where == WHERE_CPM && chosen_drive())
        list_drive(cpm_panel());
}

/*
 * A line that has not come back after a moment has started a program that wants
 * an answer. The keyboard goes to the terminal, which is the only place it can
 * be given, and the message says so.
 */
static gboolean hand_over_keyboard(gpointer user)
{
    (void)user;
    app.hand_over = 0;
    if (app.busy && app.take_keys) {
        gtk_widget_grab_focus(app.term);
        say("Still going. Type in the terminal to answer it, or press Cancel to stop waiting.");
    }
    return G_SOURCE_REMOVE;
}

static void cmd_entered(void)
{
    char *text = g_strstrip(g_strdup(gtk_editable_get_text(GTK_EDITABLE(app.cmd))));
    if (!*text || !app.connected || app.busy) {
        g_free(text);
        return;
    }
    remember(text);
    app.past_at = -1;
    gtk_editable_set_text(GTK_EDITABLE(app.cmd), "");
    Job *j = job_new(run_cmd, done_cmd);
    j->line = g_steal_pointer(&text);
    app.take_keys = TRUE;
    g_clear_handle_id(&app.hand_over, g_source_remove);
    app.hand_over = g_timeout_add_seconds(2, hand_over_keyboard, NULL);
    char *message = g_strdup_printf("Running %s", j->line);
    start(message, j);
    g_free(message);
}

/* Up and down walk back through the lines already typed, like a shell. */
static gboolean cmd_key(GtkEventControllerKey *c, guint key, guint code, GdkModifierType state,
                        gpointer user)
{
    (void)c, (void)code, (void)state, (void)user;
    if (key != GDK_KEY_Up && key != GDK_KEY_Down)
        return FALSE;
    if (!app.past->len)
        return TRUE;
    int at = app.past_at + (key == GDK_KEY_Up ? 1 : -1);
    app.past_at = CLAMP(at, -1, (int)app.past->len - 1);
    gtk_editable_set_text(GTK_EDITABLE(app.cmd),
                          app.past_at < 0 ? "" : app.past->pdata[app.past_at]);
    gtk_editable_set_position(GTK_EDITABLE(app.cmd), -1);
    return TRUE;
}

static void past_chosen(GtkListBox *list, GtkListBoxRow *row)
{
    (void)list;
    if (!row)
        return;
    int at = gtk_list_box_row_get_index(row);
    if (at >= 0 && at < (int)app.past->len) {
        gtk_editable_set_text(GTK_EDITABLE(app.cmd), app.past->pdata[at]);
        gtk_editable_set_position(GTK_EDITABLE(app.cmd), -1);
        app.past_at = at;
    }
    gtk_menu_button_popdown(GTK_MENU_BUTTON(app.past_button));
    gtk_widget_grab_focus(app.cmd);
}

static void fill_past(void)
{
    if (!app.past_rows)
        return;
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(app.past_rows)))
        gtk_list_box_remove(GTK_LIST_BOX(app.past_rows), child);
    for (guint i = 0; i < app.past->len; i++) {
        GtkWidget *row = gtk_label_new(app.past->pdata[i]);
        gtk_label_set_xalign(GTK_LABEL(row), 0);
        gtk_widget_set_margin_start(row, 8);
        gtk_widget_set_margin_end(row, 8);
        gtk_widget_set_margin_top(row, 3);
        gtk_widget_set_margin_bottom(row, 3);
        gtk_list_box_append(GTK_LIST_BOX(app.past_rows), row);
    }
    gtk_widget_set_sensitive(app.past_button, app.past->len > 0);
}

/* A line typed here goes wherever the machine is, not only to CP/M. */
static GtkWidget *build_command(void)
{
    GtkWidget *row = hbox();
    gtk_widget_set_name(row, "cmd-row");
    app.cmd = gtk_entry_new();
    gtk_widget_set_hexpand(app.cmd, TRUE);
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.cmd), "A line for the machine");
    set_tip(app.cmd, "Typed one key at a time, the way PIPLine types its own commands, then it "
                     "waits for the machine to come back. Up and down go through the lines you "
                     "typed before.");
    g_signal_connect(app.cmd, "activate", G_CALLBACK(cmd_entered), NULL);
    GtkEventController *keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(cmd_key), NULL);
    gtk_widget_add_controller(app.cmd, keys);

    app.past_rows = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(app.past_rows), GTK_SELECTION_NONE);
    g_signal_connect(app.past_rows, "row-activated", G_CALLBACK(past_chosen), NULL);
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), app.past_rows);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    gtk_widget_set_size_request(scroll, 300, 240);
    GtkWidget *pop = gtk_popover_new();
    gtk_popover_set_child(GTK_POPOVER(pop), scroll);
    app.past_button = gtk_menu_button_new();
    gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(app.past_button), "document-open-recent-symbolic");
    gtk_menu_button_set_popover(GTK_MENU_BUTTON(app.past_button), pop);
    set_tip(app.past_button, "Lines you typed before");

    app.cmd_go = button("Send", "Sends the line to the machine. Key: Return", G_CALLBACK(cmd_entered));
    add(row, gtk_label_new("Type to the machine:"));
    add(row, app.cmd);
    add(row, app.past_button);
    add(row, app.cmd_go);
    for (GtkWidget *w = gtk_widget_get_first_child(row); w; w = gtk_widget_get_next_sibling(w))
        gtk_widget_set_valign(w, GTK_ALIGN_CENTER);
    return row;
}

static GtkWidget *build_terminal(void)
{
    static const char *const colours[16] = {
        "#000000", "#c03030", "#30a030", "#b08020", "#4060d0", "#a040a0", "#30a0a0", "#c8c8c8",
        "#707070", "#ff6060", "#60e060", "#ffe060", "#80a0ff", "#ff80ff", "#60f0f0", "#ffffff",
    };
    GdkRGBA c[16];
    for (int i = 0; i < 16; i++)
        gdk_rgba_parse(&c[i], colours[i]);
    app.term = vte_terminal_new();
    VteTerminal *t = VTE_TERMINAL(app.term);
    vte_terminal_set_colors(t, &c[7], &c[0], c, 16);
    vte_terminal_set_bold_is_bright(t, TRUE);
    vte_terminal_set_scrollback_lines(t, 3000);
    vte_terminal_set_audible_bell(t, FALSE);
    vte_terminal_set_scroll_on_keystroke(t, TRUE);
    vte_terminal_set_cursor_blink_mode(t, VTE_CURSOR_BLINK_OFF);
    vte_terminal_set_size(t, 80, 30);
    g_signal_connect(t, "commit", G_CALLBACK(terminal_commit), NULL);
    gtk_widget_add_tick_callback(app.term, show_size, NULL, NULL);
    GtkEventController *keys = gtk_event_controller_key_new();
    gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(terminal_key), NULL);
    gtk_widget_add_controller(app.term, keys);
    gtk_widget_set_halign(app.term, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(app.term, GTK_ALIGN_CENTER);

    /* The black area takes the space. The terminal sits on it at exactly its own size. */
    app.term_area = gtk_drawing_area_new();
    gtk_widget_set_size_request(app.term_area, 480, 180);
    g_signal_connect(app.term_area, "resize", G_CALLBACK(terminal_resized), NULL);
    GtkWidget *over = gtk_overlay_new(), *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(over, "screen");
    gtk_overlay_set_child(GTK_OVERLAY(over), app.term_area);
    gtk_overlay_add_overlay(GTK_OVERLAY(over), app.term);
    gtk_widget_set_hexpand(over, TRUE);
    add(box, over);
    add(box, gtk_scrollbar_new(GTK_ORIENTATION_VERTICAL,
                               gtk_scrollable_get_vadjustment(GTK_SCROLLABLE(t))));
    gtk_widget_set_vexpand(box, TRUE);
    GtkWidget *pane = vbox();
    add(pane, build_command());
    add(pane, box);
    return pane;
}

/* Puts the [look] settings on the screen. */
static void apply_look(void)
{
    GString *css = g_string_new(NULL);
    /*
     * Breeze gives a scrollbar slider 6px of content, a 5px transparent border
     * each side and a -9px margin each side, which asks GTK for -2 and earns a
     * warning for every scrollbar on screen. Two more pixels of minimum brings
     * it to nought. It is their arithmetic, not ours, and GTK draws it the same
     * either way; this only quiets the complaint.
     */
    g_string_append(css, "scrollbar slider { min-width: 8px; min-height: 32px; }\n");
    static const char *const names[] = { "pc-list", "cpm-list" };
    for (int i = 0; i < 2; i++) {
        char *fg = look_string(areas[i].key, "fg"), *bg = look_string(areas[i].key, "bg");
        char *size = look_string(areas[i].key, "size");
        g_string_append_printf(css, "#%s listview {", names[i]);
        if (fg)
            g_string_append_printf(css, " color: %s;", fg);
        if (bg)
            g_string_append_printf(css, " background-color: %s;", bg);
        g_string_append(css, " }\n");
        if (size)
            g_string_append_printf(css, "#%s { font-size: %dpt; }\n", names[i], look_size(i));
        g_free(fg), g_free(bg), g_free(size);
    }
    /*
     * The row the command box sits on. Without this it takes the window's own
     * background, which on a light theme is a pale strip above the black screen.
     * The entry inside it paints itself, so it is named too.
     */
    char *cfg = look_string("cmd", "fg"), *cbg = look_string("cmd", "bg");
    char *csize = look_string("cmd", "size");
    if (cfg || cbg || csize) {
        static const char *const parts[] = { "#cmd-row", "#cmd-row entry, #cmd-row text" };
        for (int i = 0; i < 2; i++) {
            g_string_append_printf(css, "%s {", parts[i]);
            if (cfg)
                g_string_append_printf(css, " color: %s;", cfg);
            if (cbg)
                g_string_append_printf(css, " background-color: %s; background-image: none;", cbg);
            if (csize && !i)
                g_string_append_printf(css, " font-size: %dpt;", look_size(2));
            g_string_append(css, " }\n");
        }
    }
    g_free(cfg), g_free(cbg), g_free(csize);

    char *fg = look_string("term", "fg"), *bg = look_string("term", "bg");
    GdkRGBA f, b;
    if (!fg || !gdk_rgba_parse(&f, fg))
        gdk_rgba_parse(&f, TERM_FG);
    if (!bg || !gdk_rgba_parse(&b, bg))
        gdk_rgba_parse(&b, TERM_BG);
    vte_terminal_set_color_foreground(VTE_TERMINAL(app.term), &f);
    vte_terminal_set_color_background(VTE_TERMINAL(app.term), &b);
    char *back = gdk_rgba_to_string(&b);
    g_string_append_printf(css, ".screen { background: %s; }\n", back);
    g_free(back), g_free(fg), g_free(bg);

    gtk_css_provider_load_from_string(app.look_css, css->str);
    g_string_free(css, TRUE);
    terminal_resized();
}

static void look_changed(GtkWidget *w)
{
    if (app.filling_look)
        return;
    const char *key = g_object_get_data(G_OBJECT(w), "key");
    if (GTK_IS_COLOR_DIALOG_BUTTON(w)) {
        char *v = gdk_rgba_to_string(gtk_color_dialog_button_get_rgba(GTK_COLOR_DIALOG_BUTTON(w)));
        g_key_file_set_string(app.settings, "look", key, v);
        g_free(v);
    } else if (GTK_IS_SPIN_BUTTON(w)) {
        g_key_file_set_integer(app.settings, "look", key,
                               gtk_spin_button_get_value_as_int(GTK_SPIN_BUTTON(w)));
    } else {
        gboolean fit = gtk_check_button_get_active(GTK_CHECK_BUTTON(w));
        g_key_file_set_boolean(app.settings, "look", key, fit);
    }
    GtkWidget *spin = g_object_get_data(G_OBJECT(app.look_window), "term-size");
    gtk_widget_set_sensitive(spin, !term_fits());
    apply_look();
}

/* Shows the saved values, or what is on the screen now when nothing is saved. */
static void fill_look(void)
{
    GtkWidget *win = app.look_window;
    app.filling_look = TRUE;
    for (int i = 0; i < 4; i++) {
        GtkWidget *view = i == 0 ? GTK_WIDGET(app.side[0].view)
                        : i == 1 ? GTK_WIDGET(app.side[1].view)
                        : i == 2 ? app.cmd : NULL;
        for (int j = 0; j < 2; j++) {
            const char *what = j ? "bg" : "fg";
            char *key = g_strdup_printf("%s-%s", areas[i].key, what);
            char *v = look_string(areas[i].key, what);
            GdkRGBA c;
            if (v && gdk_rgba_parse(&c, v)) {
            } else if (i == 3) {
                gdk_rgba_parse(&c, j ? TERM_BG : TERM_FG);
            } else {
                /* The theme's colours. The background is a guess from the text colour. */
                GdkRGBA text;
                gtk_widget_get_color(view, &text);
                if (!j)
                    c = text;
                else
                    gdk_rgba_parse(&c, text.red + text.green + text.blue > 1.5 ? "#222226" : "#ffffff");
            }
            gtk_color_dialog_button_set_rgba(g_object_get_data(G_OBJECT(win), key), &c);
            g_free(key), g_free(v);
        }
        char *key = g_strdup_printf("%s-size", areas[i].key);
        gtk_spin_button_set_value(g_object_get_data(G_OBJECT(win), key), look_size(i));
        g_free(key);
    }
    gtk_check_button_set_active(g_object_get_data(G_OBJECT(win), "term-fit"), term_fits());
    gtk_widget_set_sensitive(g_object_get_data(G_OBJECT(win), "term-size"), !term_fits());
    app.filling_look = FALSE;
}

static void look_defaults(void)
{
    g_key_file_remove_group(app.settings, "look", NULL);
    apply_look();
    fill_look();
}

/* Empty means the desktop decides. A name here wins, with the file after it. */
static void editor_changed(GtkEditable *e)
{
    char *text = g_strstrip(g_strdup(gtk_editable_get_text(e)));
    g_key_file_set_string(app.settings, "window", "editor", text);
    g_free(text);
}

/* Words this machine's own Forth or BASIC answers with when a line is wrong. */
static void refusals_changed(GtkEditable *e)
{
    char *text = g_strstrip(g_strdup(gtk_editable_get_text(e)));
    g_key_file_set_string(app.settings, "machine", "refusals", text);
    g_free(text);
    send_rules();
}

static void pace_changed(GtkSpinButton *b)
{
    g_key_file_set_integer(app.settings, "machine", "line-pause",
                           gtk_spin_button_get_value_as_int(b));
    send_rules();
}

static void tips_toggled(GtkCheckButton *b)
{
    show_tips(gtk_check_button_get_active(b));
    g_key_file_set_boolean(app.settings, "window", "tooltips", tips_on);
}

static GtkWidget *look_widget(GtkWidget *w, const char *key, const char *signal)
{
    g_object_set_data_full(G_OBJECT(w), "key", g_strdup(key), g_free);
    g_object_set_data(G_OBJECT(app.look_window), key, w);
    g_signal_connect(w, signal, G_CALLBACK(look_changed), NULL);
    gtk_widget_set_valign(w, GTK_ALIGN_CENTER);
    return w;
}

static void show_look(void)
{
    if (app.look_window) {
        gtk_window_present(GTK_WINDOW(app.look_window));
        return;
    }
    GtkWidget *win = gtk_window_new();
    app.look_window = win;
    gtk_window_set_title(GTK_WINDOW(win), "Settings");
    gtk_window_set_transient_for(GTK_WINDOW(win), app.window);
    gtk_window_set_resizable(GTK_WINDOW(win), FALSE);
    gtk_window_set_hide_on_close(GTK_WINDOW(win), TRUE);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 16);
    static const char *const heads[] = { "Text colour", "Background", "Text size" };
    for (int c = 0; c < 3; c++) {
        GtkWidget *l = gtk_label_new(heads[c]);
        gtk_widget_add_css_class(l, "heading");
        gtk_grid_attach(GTK_GRID(grid), l, c + 1, 0, 1, 1);
    }
    for (int i = 0; i < 4; i++) {
        GtkWidget *l = gtk_label_new(areas[i].title);
        gtk_label_set_xalign(GTK_LABEL(l), 0);
        gtk_grid_attach(GTK_GRID(grid), l, 0, i + 1, 1, 1);
        for (int j = 0; j < 2; j++) {
            GtkColorDialog *d = gtk_color_dialog_new();
            gtk_color_dialog_set_with_alpha(d, FALSE);
            char *key = g_strdup_printf("%s-%s", areas[i].key, j ? "bg" : "fg");
            gtk_grid_attach(GTK_GRID(grid),
                            look_widget(gtk_color_dialog_button_new(d), key, "notify::rgba"),
                            j + 1, i + 1, 1, 1);
            g_free(key);
        }
        char *key = g_strdup_printf("%s-size", areas[i].key);
        GtkWidget *spin = gtk_spin_button_new_with_range(6, 72, 1);
        gtk_grid_attach(GTK_GRID(grid), look_widget(spin, key, "value-changed"), 3, i + 1, 1, 1);
        g_free(key);
    }
    GtkWidget *fit = gtk_check_button_new_with_label("Fit the terminal text to the pane");
    set_tip(fit, "Uses the largest text that shows all 80 columns. Untick "
                                     "it to use the terminal text size above.");
    gtk_grid_attach(GTK_GRID(grid), look_widget(fit, "term-fit", "toggled"), 1, 5, 3, 1);
    GtkWidget *tips = gtk_check_button_new_with_label("Show tooltips");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(tips), tips_on);
    set_tip(tips, "The notes that come up when the mouse rests on a button");
    g_signal_connect(tips, "toggled", G_CALLBACK(tips_toggled), NULL);
    gtk_grid_attach(GTK_GRID(grid), tips, 1, 6, 3, 1);
    GtkWidget *keep = gtk_check_button_new_with_label("Keep a log of the terminal");
    gtk_check_button_set_active(GTK_CHECK_BUTTON(keep), log_wanted());
    char *where = log_path(), *tip = g_strdup_printf(
        "Writes everything the machine sends to %s, as it arrives. One old log is kept.", where);
    set_tip(keep, tip);
    g_free(tip);
    g_free(where);
    g_signal_connect(keep, "toggled", G_CALLBACK(log_toggled), NULL);
    gtk_grid_attach(GTK_GRID(grid), keep, 1, 7, 3, 1);

    GtkWidget *who = gtk_label_new("Editor");
    gtk_label_set_xalign(GTK_LABEL(who), 0);
    gtk_grid_attach(GTK_GRID(grid), who, 0, 8, 1, 1);
    GtkWidget *editor = gtk_entry_new();
    char *named = g_key_file_get_string(app.settings, "window", "editor", NULL);
    gtk_editable_set_text(GTK_EDITABLE(editor), named ? named : "");
    g_free(named);
    gtk_entry_set_placeholder_text(GTK_ENTRY(editor), "whatever the desktop uses");
    set_tip(editor, "The program Edit opens a file with, such as gedit or kate. The file name "
                    "goes after it. Leave it empty to let the desktop choose.");
    g_signal_connect(editor, "changed", G_CALLBACK(editor_changed), NULL);
    gtk_grid_attach(GTK_GRID(grid), editor, 1, 8, 3, 1);

    GtkWidget *rw = gtk_label_new("Refused lines");
    gtk_label_set_xalign(GTK_LABEL(rw), 0);
    gtk_grid_attach(GTK_GRID(grid), rw, 0, 9, 1, 1);
    GtkWidget *refusals = gtk_entry_new();
    char *saved = g_key_file_get_string(app.settings, "machine", "refusals", NULL);
    gtk_editable_set_text(GTK_EDITABLE(refusals), saved ? saved : "");
    g_free(saved);
    gtk_entry_set_placeholder_text(GTK_ENTRY(refusals), "only for an unusual Forth or BASIC");
    set_tip(refusals, "What your Forth or BASIC says when it will not take a line, separated by "
                      "commas. Type the file in stops when it sees one. PIPLine already knows "
                      "what the ROM's own Forth and BASICs say; this is for anything else.");
    g_signal_connect(refusals, "changed", G_CALLBACK(refusals_changed), NULL);
    gtk_grid_attach(GTK_GRID(grid), refusals, 1, 9, 3, 1);

    GtkWidget *pl = gtk_label_new("Wait after each line");
    gtk_label_set_xalign(GTK_LABEL(pl), 0);
    gtk_grid_attach(GTK_GRID(grid), pl, 0, 10, 1, 1);
    /* Not from zero: zero reads as unset and would quietly become the default. */
    GtkWidget *pace = gtk_spin_button_new_with_range(10, 5000, 10);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(pace),
                              g_key_file_get_integer(app.settings, "machine", "line-pause", NULL)
                                  ?: 250);
    set_tip(pace, "Milliseconds that Type the file in waits after a line the machine says "
                  "nothing back to, which is most lines of a Forth definition. Lower is "
                  "quicker. Too low and a line arrives while the machine is still busy with "
                  "the last one, and it has almost no room to hold it.");
    g_signal_connect(pace, "value-changed", G_CALLBACK(pace_changed), NULL);
    gtk_grid_attach(GTK_GRID(grid), pace, 1, 10, 1, 1);

    GtkWidget *buttons = hbox(), *gap = hbox();
    gtk_widget_set_hexpand(gap, TRUE);
    add(buttons, button("Defaults", "Puts all colours and sizes back as they were at first",
                        G_CALLBACK(look_defaults)));
    add(buttons, gap);
    GtkWidget *close = gtk_button_new_with_label("Close");
    g_signal_connect_swapped(close, "clicked", G_CALLBACK(gtk_window_close), win);
    add(buttons, close);

    GtkWidget *box = vbox();
    gtk_box_set_spacing(GTK_BOX(box), 18);
    gtk_widget_set_margin_start(box, 18);
    gtk_widget_set_margin_end(box, 18);
    gtk_widget_set_margin_top(box, 18);
    gtk_widget_set_margin_bottom(box, 18);
    add(box, grid);
    add(box, buttons);
    gtk_window_set_child(GTK_WINDOW(win), box);
    fill_look();
    gtk_window_present(GTK_WINDOW(win));
}

static char *settings_path(void)
{
    return g_build_filename(g_get_user_config_dir(), "rcbus", "pipline.conf", NULL);
}

static int setting(const char *key, int otherwise)
{
    GError *e = NULL;
    int n = g_key_file_get_integer(app.settings, "window", key, &e);
    if (!e)
        return n;
    g_error_free(e);
    return otherwise;
}

static void save_settings(void)
{
    int w, h;
    gtk_window_get_default_size(app.window, &w, &h);
    g_key_file_set_integer(app.settings, "window", "width", w);
    g_key_file_set_integer(app.settings, "window", "height", h);
    g_key_file_set_boolean(app.settings, "window", "maximized", gtk_window_is_maximized(app.window));
    g_key_file_set_integer(app.settings, "window", "panes",
                           gtk_paned_get_position(GTK_PANED(app.panes)));
    g_key_file_set_integer(app.settings, "window", "split",
                           gtk_paned_get_position(GTK_PANED(app.split)));
    g_key_file_set_integer(app.settings, "window", "rows", rows_wanted());
    g_key_file_set_integer(app.settings, "window", "text",
                           gtk_check_button_get_active(GTK_CHECK_BUTTON(app.convert)));
    save_sides();
    save_boot_list();
    save_past();
    char *path = settings_path(), *dir = g_path_get_dirname(path);
    g_mkdir_with_parents(dir, 0755);
    g_key_file_save_to_file(app.settings, path, NULL);
    g_free(dir);
    g_free(path);
}

/*
 * What each panel was showing. The old settings held one folder and one drive
 * letter, so a config written before the panels became the same thing still
 * opens as a folder on the left and the machine on the right.
 */
static void save_sides(void)
{
    static const char *const kinds[] = { "pc", "web", "cpm", "card" };
    if (app.card_path)
        g_key_file_set_string(app.settings, "window", "card", app.card_path);
    for (int i = 0; i < 2; i++) {
        Side *s = &app.side[i];
        char *key = g_strdup_printf("side%d", i);
        g_key_file_set_string(app.settings, "window", key, kinds[s->kind]);
        g_free(key);
        if (s->folder) {
            key = g_strdup_printf("side%d-folder", i);
            g_key_file_set_string(app.settings, "window", key, s->folder);
            g_free(key);
        }
        key = g_strdup_printf("side%d-slice", i);
        g_key_file_set_integer(app.settings, "window", key, (int)s->slice);
        g_free(key);
        if (s->url) {
            key = g_strdup_printf("side%d-url", i);
            g_key_file_set_string(app.settings, "window", key, s->url);
            g_free(key);
        }
        if (s->drive_letter) {
            key = g_strdup_printf("side%d-drive", i);
            g_key_file_set_string(app.settings, "window", key, s->drive_letter);
            g_free(key);
        }
    }
    /* Kept so that going back to an older PIPLine still finds its folder. */
    if (app.side[0].folder)
        g_key_file_set_string(app.settings, "window", "folder", app.side[0].folder);
}

static char *side_setting(int i, const char *what)
{
    char *key = what ? g_strdup_printf("side%d-%s", i, what) : g_strdup_printf("side%d", i);
    char *v = g_key_file_get_string(app.settings, "window", key, NULL);
    g_free(key);
    return v;
}

static void load_sides(void)
{
    app.card_path = g_key_file_get_string(app.settings, "window", "card", NULL);
    char *old_folder = g_key_file_get_string(app.settings, "window", "folder", NULL);
    char *old_drive = g_key_file_get_string(app.settings, "window", "drive", NULL);
    for (int i = 0; i < 2; i++) {
        Side *s = &app.side[i];
        s->folder = side_setting(i, "folder");
        s->url = side_setting(i, "url");
        s->drive_letter = side_setting(i, "drive");
        char *slice_key = g_strdup_printf("side%d-slice", i);
        int slice = g_key_file_get_integer(app.settings, "window", slice_key, NULL);
        s->slice = slice > 0 ? (guint32)slice : 0;
        g_free(slice_key);
        if (!s->folder && i == 0 && old_folder)
            s->folder = g_strdup(old_folder);
        if (!s->drive_letter && i == 1 && old_drive)
            s->drive_letter = g_strdup(old_drive);
        char *kind = side_setting(i, NULL);
        PlaceKind want = i ? PLACE_CPM : PLACE_PC;
        if (!g_strcmp0(kind, "pc"))
            want = PLACE_PC;
        else if (!g_strcmp0(kind, "web"))
            want = PLACE_WEB;
        else if (!g_strcmp0(kind, "cpm"))
            want = PLACE_CPM;
        else if (!g_strcmp0(kind, "card"))
            want = PLACE_CARD;
        g_free(kind);
        /*
         * A panel saved on a web page or a card opens on its folder instead.
         * Fetching a page before the window is even up would be a surprise, and
         * a card would ask for the password before anything was on screen.
         */
        if (want == PLACE_WEB || want == PLACE_CARD)
            want = PLACE_PC;
        s->kind = want;
        if (want == PLACE_PC)
            set_folder(s, s->folder ? s->folder : g_get_home_dir());
        else
            place_shown(s);
    }
    g_free(old_folder);
    g_free(old_drive);
}

static gboolean close_window(void)
{
    if (app.busy) {
        complain("Wait for the copy to end, or press Cancel.");
        return TRUE;
    }
    save_settings();
    web_stop();
    g_clear_pointer(&app.edits, g_ptr_array_unref);     /* each copy goes with its window */
    card_cancel();
    g_clear_pointer(&app.card, card_close);             /* which stops the reader */
    g_clear_pointer(&app.card_path, g_free);
    temp_clear();
    disconnect_port("Not connected");
    g_clear_handle_id(&app.reload_timer, g_source_remove);
    g_clear_handle_id(&app.fit_timer, g_source_remove);
    g_clear_handle_id(&app.hand_over, g_source_remove);
    g_clear_object(&app.side[0].watch);
    /* A popover is parented to its list, and GTK wants it taken off before the
     * list goes, or it complains about children left behind. */
    for (int i = 0; i < 2; i++)
        if (app.side[i].menu) {
            gtk_widget_unparent(app.side[i].menu);
            app.side[i].menu = NULL;
        }
    g_clear_pointer(&app.boot_list, g_ptr_array_unref);
    g_clear_pointer(&app.past, g_ptr_array_unref);
    g_clear_pointer(&app.side[0].url, g_free);
    log_close();
    g_clear_pointer(&app.where_app, g_free);
    return FALSE;
}

static void build_window(GtkApplication *gtk)
{
    app.settings = g_key_file_new();
    char *path = settings_path();
    g_key_file_load_from_file(app.settings, path, G_KEY_FILE_NONE, NULL);
    g_free(path);
    GError *no = NULL;
    tips_on = g_key_file_get_boolean(app.settings, "window", "tooltips", &no) || no;
    g_clear_error(&no);

    load_boot_list();
    load_past();
    log_open();

    app.look_css = gtk_css_provider_new();
    gtk_style_context_add_provider_for_display(gdk_display_get_default(),
                                               GTK_STYLE_PROVIDER(app.look_css),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);

    app.window = GTK_WINDOW(gtk_application_window_new(gtk));
    gtk_application_window_set_show_menubar(GTK_APPLICATION_WINDOW(app.window), TRUE);
    gtk_window_set_title(app.window, "PIPLine");
    gtk_window_set_icon_name(app.window, APP_ID);
    GtkWidget *main = vbox(), *upper = vbox();
    /* The sides need more than the top and bottom: the file lists and the
     * terminal have frames that would otherwise sit on the window edge. */
    gtk_widget_set_margin_start(main, 16);
    gtk_widget_set_margin_end(main, 16);
    gtk_widget_set_margin_top(main, 8);
    gtk_widget_set_margin_bottom(main, 8);
    add(main, build_top());
    add(main, build_loader());
    add(upper, build_panes());
    add(upper, build_status());
    app.split = gtk_paned_new(GTK_ORIENTATION_VERTICAL);
    gtk_paned_set_start_child(GTK_PANED(app.split), upper);
    gtk_paned_set_end_child(GTK_PANED(app.split), build_terminal());
    gtk_paned_set_shrink_start_child(GTK_PANED(app.split), FALSE);
    gtk_paned_set_shrink_end_child(GTK_PANED(app.split), FALSE);
    gtk_widget_set_vexpand(app.split, TRUE);
    add(main, app.split);
    gtk_window_set_child(app.window, main);

    gtk_window_set_default_size(app.window, setting("width", 1150), setting("height", 950));
    gtk_paned_set_position(GTK_PANED(app.panes), setting("panes", 500));
    gtk_paned_set_position(GTK_PANED(app.split), setting("split", 380));
    if (g_key_file_get_boolean(app.settings, "window", "maximized", NULL))
        gtk_window_maximize(app.window);
    gtk_drop_down_set_selected(app.rows, setting("rows", 30) == 24 ? 0 : 1);
    g_signal_connect(app.rows, "notify::selected", G_CALLBACK(terminal_resized), NULL);
    gtk_check_button_set_active(GTK_CHECK_BUTTON(app.convert), setting("text", 1));
    apply_look();
    g_signal_connect(app.window, "close-request", G_CALLBACK(close_window), NULL);
    load_sides();
    find_ports();
    show_boot_list();
    fill_past();
    update_buttons();
}

/* --- the menus ----------------------------------------------------------- */

static void menu_connect(void)
{
    if (!app.worker)
        connect_clicked();
}

static void menu_disconnect(void)
{
    if (app.worker && !app.busy)
        disconnect_port("Not connected");
}

static void menu_quit(void) { gtk_window_close(app.window); }

static void startup(GtkApplication *gtk)
{
    static const struct { const char *name; GCallback run; } actions[] = {
        { "connect", G_CALLBACK(menu_connect) }, { "disconnect", G_CALLBACK(menu_disconnect) },
        { "browse", G_CALLBACK(browse) },     { "savetext", G_CALLBACK(save_text) },        { "quit", G_CALLBACK(menu_quit) },
        { "look", G_CALLBACK(show_look) },       { "about", G_CALLBACK(about) },
        { "copy", G_CALLBACK(copy_clicked) },    { "delete", G_CALLBACK(delete_clicked) },
        { "rename", G_CALLBACK(rename_clicked) }, { "view", G_CALLBACK(view_clicked) },
        { "newfolder", G_CALLBACK(pc_new_folder) },
        { "bootsetup", G_CALLBACK(show_boot_setup) },
        { "edit", G_CALLBACK(edit_clicked) },
        { "unpack", G_CALLBACK(unpack_clicked) },
    };
    for (gsize i = 0; i < G_N_ELEMENTS(actions); i++) {
        GSimpleAction *a = g_simple_action_new(actions[i].name, NULL);
        g_signal_connect_swapped(a, "activate", actions[i].run, NULL);
        g_action_map_add_action(G_ACTION_MAP(gtk), G_ACTION(a));
        g_object_unref(a);
    }
    /* No keyboard shortcuts: every key belongs to the terminal (WordStar uses Ctrl-Q). */
    GMenu *bar = g_menu_new(), *file = g_menu_new(), *config = g_menu_new(), *help = g_menu_new();
    GMenu *port = g_menu_new(), *end = g_menu_new();
    g_menu_append(port, "Connect", "app.connect");
    g_menu_append(port, "Disconnect", "app.disconnect");
    g_menu_append(port, "Choose PC folder...", "app.browse");
    g_menu_append(port, "Save terminal text...", "app.savetext");
    g_menu_append(end, "Quit", "app.quit");
    g_menu_append_section(file, NULL, G_MENU_MODEL(port));
    g_menu_append_section(file, NULL, G_MENU_MODEL(end));
    g_menu_append(config, "Boot choices...", "app.bootsetup");
    g_menu_append(config, "Settings...", "app.look");
    g_menu_append(help, "About PIPLine", "app.about");
    g_menu_append_submenu(bar, "File", G_MENU_MODEL(file));
    g_menu_append_submenu(bar, "Config", G_MENU_MODEL(config));
    g_menu_append_submenu(bar, "About", G_MENU_MODEL(help));
    gtk_application_set_menubar(gtk, G_MENU_MODEL(bar));
    g_object_unref(port), g_object_unref(end), g_object_unref(file);
    g_object_unref(config), g_object_unref(help), g_object_unref(bar);
}

static void activate(GtkApplication *gtk)
{
    /* Starting it a second time shows the window that is already there. */
    if (!app.window) {
        build_window(gtk);
        gtk_window_present(app.window);
        if (app.port_names[0] && !app.no_connect)
            connect_clicked();
    }
    gtk_window_present(app.window);
}

int main(int argc, char **argv)
{
    static const GOptionEntry options[] = {
        { "port", 'p', 0, G_OPTION_ARG_FILENAME, &app.port_option, "Use this serial port",
          "/dev/ttyS0" },
        { "no-connect", 'n', 0, G_OPTION_ARG_NONE, &app.no_connect,
          "Do not open the serial port at the start", NULL },
        { 0 },
    };
    GtkApplication *gtk = gtk_application_new(APP_ID, G_APPLICATION_DEFAULT_FLAGS);
    g_application_add_main_option_entries(G_APPLICATION(gtk), options);
    g_signal_connect(gtk, "startup", G_CALLBACK(startup), NULL);
    g_signal_connect(gtk, "activate", G_CALLBACK(activate), NULL);
    int status = g_application_run(G_APPLICATION(gtk), argc, argv);
    g_object_unref(gtk);
    return status;
}
