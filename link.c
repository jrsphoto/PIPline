/* link.c - see link.h */
#include "link.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

enum { SOH = 0x01, STX = 0x02, EOT = 0x04, ACK = 0x06, NAK = 0x15, CAN = 0x18, CRC_REQ = 'C' };

/*
 * The Z180 serial port has almost no input buffer. Blocks go out in short
 * bursts with a pause between them. 16 bytes every 2 ms works (3.6K a second);
 * 32 bytes every 2 ms loses characters. A bad block makes the pause longer.
 * Measured on an 18.432 MHz Z180 (SC722).
 */
#define BURST 16
static const int gaps_us[] = { 2000, 4000, 8000 };

#define TEMP_NAME "CPMXFER"         /* a free extension is added: CPMXFER.T00 and on */
#define MAX_FILE (8u << 20)         /* CP/M 2.2 and 3 hold at most 8 MB in one file */
#define TAIL 400
#define WATCH 600                   /* enough to hold a whole loader message */

#define LINE_QUIET_MS 250

struct Link {
    int fd;
    LinkText on_text;
    gpointer user;
    gint cancel;                /* atomic */
    char *dead;                 /* why the port stopped working */
    LinkKeys keys;              /* what the user typed, while link_run waits */
    gpointer keys_user;
    GString *tail;              /* the last characters the machine sent */
    GString *watch;             /* the same, for noticing what the loader started */
    char *app;                  /* ROM application the loader last said it started */
    GHashTable *programs;       /* name -> Program, what the window was told about this machine */
    char **refusals;            /* extra wording its Forth or BASIC uses to refuse a line */
    int pace;                   /* ms to wait after a typed line that says nothing back */
    GPtrArray *drives;
    char rom;                   /* letter of the ROM disk */
    gboolean stale;             /* the drive letters must be read again */
};

typedef struct {
    char *leave;                /* typed to get out of it */
    gboolean monitor;           /* its prompt looks like a CP/M one but is not */
} Program;

static void program_free(Program *p)
{
    if (p)
        g_free(p->leave);
    g_free(p);
}

G_DEFINE_QUARK(link-error-quark, link_error)

#define FAIL(error, ...) g_set_error(error, LINK_ERROR, LINK_FAILED, __VA_ARGS__)

/* Each pattern is compiled the first time it is used, and then kept. */
static GRegex *regex(const char *pattern, GRegexCompileFlags flags)
{
    static GMutex lock;
    static GHashTable *made;
    g_mutex_lock(&lock);
    if (!made)
        made = g_hash_table_new(g_str_hash, g_str_equal);
    GRegex *re = g_hash_table_lookup(made, pattern);
    if (!re) {
        GError *e = NULL;
        re = g_regex_new(pattern, flags | G_REGEX_RAW | G_REGEX_NEWLINE_LF, 0, &e);
        if (!re)
            g_error("pattern %s: %s", pattern, e->message);
        g_hash_table_insert(made, (gpointer)pattern, re);
    }
    g_mutex_unlock(&lock);
    return re;
}

static gboolean matches(const char *pattern, const char *text)
{
    return g_regex_match(regex(pattern, 0), text, 0, NULL);
}

static char *strip_ansi(const char *text)
{
    return g_regex_replace_literal(
        regex("\\x1b\\[[0-9;?]*[ -/]*[@-~]|\\x1b[()][A-Z0-9]|\\x1b[=>78DMEHc]", 0),
        text, -1, 0, "", 0, NULL);
}

static gboolean blank(const char *s)
{
    return s[strspn(s, " \t\r\n\v\f")] == 0;
}

static double now(void)
{
    return g_get_monotonic_time() / 1e6;
}

/* --- ports --------------------------------------------------------------- */

/* Serial ports, best names first. */
char **link_find_ports(void)
{
    static const char *const patterns[] = { "/dev/serial/by-id/*", "/dev/ttyUSB*", "/dev/ttyACM*" };
    GStrvBuilder *out = g_strv_builder_new();
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (gsize i = 0; i < G_N_ELEMENTS(patterns); i++) {
        glob_t g = { 0 };
        if (glob(patterns[i], 0, NULL, &g) == 0)
            for (gsize j = 0; j < g.gl_pathc; j++) {
                char *real = realpath(g.gl_pathv[j], NULL);
                if (real && g_hash_table_add(seen, g_strdup(real)))
                    g_strv_builder_add(out, g.gl_pathv[j]);
                free(real);
            }
        globfree(&g);
    }
    g_hash_table_unref(seen);
    return g_strv_builder_unref_to_strv(out);
}

/* Names of other programs that have the port open, or NULL. */
static char *port_users(const char *port)
{
    char *real = realpath(port, NULL);
    if (!real)
        return NULL;
    GString *names = g_string_new(NULL);
    DIR *proc = opendir("/proc");
    for (struct dirent *p; proc && (p = readdir(proc));) {
        if (!g_ascii_isdigit(p->d_name[0]) || atoi(p->d_name) == getpid())
            continue;
        char *dir = g_strdup_printf("/proc/%s/fd", p->d_name);
        DIR *fds = opendir(dir);
        for (struct dirent *f; fds && (f = readdir(fds));) {
            char *path = g_build_filename(dir, f->d_name, NULL), target[512];
            ssize_t n = readlink(path, target, sizeof target - 1);
            g_free(path);
            if (n < 0)
                continue;
            target[n] = 0;
            if (strcmp(target, real))
                continue;
            char *comm = g_strdup_printf("/proc/%s/comm", p->d_name), *name = NULL;
            if (g_file_get_contents(comm, &name, NULL, NULL))
                g_string_append_printf(names, "%s%s", names->len ? ", " : "", g_strstrip(name));
            g_free(name);
            g_free(comm);
            break;
        }
        if (fds)
            closedir(fds);
        g_free(dir);
    }
    if (proc)
        closedir(proc);
    free(real);
    return g_string_free(names, names->len == 0);
}

Link *link_open(const char *port, LinkText on_text, gpointer user, GError **error)
{
    char *users = port_users(port);
    if (users) {
        FAIL(error, "The serial port is in use by %s. Close it and connect again.", users);
        g_free(users);
        return NULL;
    }
    int fd = open(port, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    struct termios t;
    if (fd < 0 || flock(fd, LOCK_EX | LOCK_NB) < 0 || tcgetattr(fd, &t) < 0) {
        FAIL(error, "Cannot open the serial port: %s", g_strerror(errno));
        if (fd >= 0)
            close(fd);
        return NULL;
    }
    /* flock only stops programs that also use flock. This stops the rest from opening it. */
    ioctl(fd, TIOCEXCL);
    cfmakeraw(&t);                      /* 8 bits, no parity, nothing changed on the way */
    t.c_cflag &= ~(CSTOPB | CRTSCTS);
    t.c_cflag |= CLOCAL | CREAD;
    t.c_cc[VMIN] = t.c_cc[VTIME] = 0;
    cfsetspeed(&t, B115200);
    if (tcsetattr(fd, TCSANOW, &t) < 0) {
        FAIL(error, "Cannot set up the serial port: %s", g_strerror(errno));
        close(fd);
        return NULL;
    }
    tcflush(fd, TCIFLUSH);
    Link *l = g_new0(Link, 1);
    l->fd = fd;
    l->on_text = on_text;
    l->user = user;
    l->tail = g_string_new(NULL);
    l->watch = g_string_new(NULL);
    l->pace = LINE_QUIET_MS;
    l->programs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                        (GDestroyNotify)program_free);
    l->stale = TRUE;
    return l;
}

void link_close(Link *l)
{
    if (!l)
        return;
    close(l->fd);
    g_string_free(l->tail, TRUE);
    g_string_free(l->watch, TRUE);
    g_free(l->app);
    g_clear_pointer(&l->programs, g_hash_table_unref);
    g_strfreev(l->refusals);
    g_clear_pointer(&l->drives, g_ptr_array_unref);
    g_free(l->dead);
    g_free(l);
}

void link_cancel(Link *l, gboolean on) { g_atomic_int_set(&l->cancel, on); }
const char *link_dead(Link *l) { return l->dead; }
void link_touched(Link *l) { l->stale = TRUE; }

void link_set_keys(Link *l, LinkKeys keys, gpointer user)
{
    l->keys = keys;
    l->keys_user = user;
}

void link_set_program(Link *l, const char *app, const char *leave, gboolean monitor)
{
    if (!app || !*app)
        return;
    Program *p = g_new0(Program, 1);
    p->leave = leave && *leave ? g_strdup(leave) : NULL;
    p->monitor = monitor;
    g_hash_table_insert(l->programs, g_strdup(app), p);
}

void link_forget_programs(Link *l) { g_hash_table_remove_all(l->programs); }

void link_set_refusals(Link *l, const char *const *words)
{
    g_strfreev(l->refusals);
    l->refusals = words ? g_strdupv((char **)words) : NULL;
}

/* Nothing set, or nonsense, means the default. Otherwise what was asked for. */
void link_set_pace(Link *l, int ms) { l->pace = ms > 0 ? CLAMP(ms, 10, 5000) : LINE_QUIET_MS; }

static Program *program_for(Link *l, const char *app)
{
    return app ? g_hash_table_lookup(l->programs, app) : NULL;
}

static void die(Link *l, const char *why)
{
    if (!l->dead)
        l->dead = g_strdup_printf("The serial port stopped working: %s", why);
}

/* FALSE, with the error set, if the job must stop. Every loop asks this. */
static gboolean carry_on(Link *l, GError **error)
{
    if (l->dead)
        FAIL(error, "%s", l->dead);
    else if (g_atomic_int_get(&l->cancel))
        g_set_error(error, LINK_ERROR, LINK_CANCELLED, "Cancelled.");
    else
        return TRUE;
    return FALSE;
}

static gsize port_read(Link *l, void *buf, gsize n, int ms)
{
    struct pollfd p = { .fd = l->fd, .events = POLLIN };
    if (l->dead || poll(&p, 1, ms) <= 0)
        return 0;
    if (p.revents & (POLLERR | POLLHUP | POLLNVAL) && !(p.revents & POLLIN)) {
        die(l, "it was unplugged");
        return 0;
    }
    ssize_t got = read(l->fd, buf, n);
    if (got > 0)
        return got;
    if (got == 0)
        die(l, "it was unplugged");
    else if (errno != EAGAIN && errno != EINTR)
        die(l, g_strerror(errno));
    return 0;
}

void link_write(Link *l, const void *data, gsize len)
{
    const guint8 *p = data;
    while (len && !l->dead) {
        ssize_t n = write(l->fd, p, len);
        if (n > 0) {
            p += n;
            len -= n;
        } else if (n == 0 || errno == EAGAIN) {
            struct pollfd w = { .fd = l->fd, .events = POLLOUT };
            int r = poll(&w, 1, 3000);
            if (r == 0)
                die(l, "it does not accept data");
            else if (r > 0 && w.revents & (POLLERR | POLLHUP | POLLNVAL))
                die(l, "it was unplugged");
        } else if (n < 0 && errno != EINTR) {
            die(l, g_strerror(errno));
        }
    }
}

static void write_byte(Link *l, guint8 b) { link_write(l, &b, 1); }

/* --- names and text ------------------------------------------------------ */

static char *clean_name(const char *s, gsize len, gsize max)
{
    GString *out = g_string_new(NULL);
    for (gsize i = 0; i < len && out->len < max; i++) {
        char c = g_ascii_toupper(s[i]);
        if (c == '_' || c == ' ')
            c = '-';
        if (c >= '!' && c <= '~' && !strchr("<>.,;:=?*[]|/\\()\"", c))
            g_string_append_c(out, c);
    }
    return g_string_free(out, FALSE);
}

/* Turn a PC file name into an 8.3 CP/M name that is not in taken. */
char *link_cpm_name(const char *name, GHashTable *taken)
{
    const char *dot = strrchr(name, '.');
    char *base, *ext;
    if (dot && dot > name) {
        base = clean_name(name, dot - name, 8);
        ext = clean_name(dot + 1, strlen(dot + 1), 3);
    } else {
        base = clean_name(name, strlen(name), 8);
        ext = g_strdup("");
    }
    if (!*base) {
        g_free(base);
        base = g_strdup("FILE");
    }
    char *full = NULL;
    for (int n = 0;; n++) {
        char mark[16] = "";
        if (n)
            g_snprintf(mark, sizeof mark, "~%d", n);
        full = g_strdup_printf("%.*s%s%s%s", n ? (int)(8 - strlen(mark)) : 8, base, mark,
                               *ext ? "." : "", ext);
        if (!taken || !g_hash_table_contains(taken, full))
            break;
        g_free(full);
    }
    g_free(base);
    g_free(ext);
    return full;
}

static gboolean is_text(const guint8 *p, gsize n)
{
    for (gsize i = 0; i < n; i++)
        if (!((p[i] >= 0x20 && p[i] < 0x7f) || (p[i] >= 8 && p[i] <= 13 && p[i] != 11)))
            return FALSE;
    return n && memchr(p, '\n', n);
}

/* Linux line ends to CP/M line ends. Anything that is not text is left alone. */
GBytes *link_to_cpm_text(GBytes *data)
{
    gsize n;
    const guint8 *p = g_bytes_get_data(data, &n);
    if (!is_text(p, n))
        return g_bytes_ref(data);
    GByteArray *out = g_byte_array_sized_new(n + n / 16);
    for (gsize i = 0; i < n; i++) {
        if (p[i] == '\n' && (i == 0 || p[i - 1] != '\r'))
            g_byte_array_append(out, (const guint8 *)"\r", 1);
        g_byte_array_append(out, p + i, 1);
    }
    return g_byte_array_free_to_bytes(out);
}

/* CP/M text to Linux text: drop the end-of-file padding and the CRs. */
GBytes *link_from_cpm_text(GBytes *data)
{
    gsize n, from;
    const guint8 *p = g_bytes_get_data(data, &n);
    from = n > 128 ? n - 128 : 0;
    const guint8 *end = n ? memchr(p + from, 0x1a, n - from) : NULL;
    gsize len = end ? (gsize)(end - p) : n;
    if (!is_text(p, len))
        return g_bytes_ref(data);
    GByteArray *out = g_byte_array_sized_new(len);
    for (gsize i = 0; i < len; i++)
        if (!(p[i] == '\r' && i + 1 < len && p[i + 1] == '\n'))
            g_byte_array_append(out, p + i, 1);
    return g_byte_array_free_to_bytes(out);
}

/* --- drives and files as data -------------------------------------------- */

Drive *drive_copy(const Drive *d)
{
    Drive *n = g_new(Drive, 1);
    *n = *d;
    n->device = g_strdup(d->device);
    return n;
}

void drive_free(Drive *d)
{
    if (d)
        g_free(d->device);
    g_free(d);
}

gboolean drive_is_rom(const Drive *d) { return !strcmp(d->device, "MD1"); }

char *drive_label(const Drive *d)
{
    if (!strcmp(d->device, "MD0"))
        return g_strdup_printf("%c:  RAM disk (empties at power off)", d->letter);
    if (drive_is_rom(d))
        return g_strdup_printf("%c:  ROM disk (read only)", d->letter);
    if (g_str_has_prefix(d->device, "IDE"))
        return g_strdup_printf("%c:  CompactFlash slice %d.%d", d->letter, d->unit, d->sub);
    return g_strdup_printf("%c:  %s:%d", d->letter, d->device, d->sub);
}

void cpm_file_free(CpmFile *f)
{
    if (f)
        g_free(f->name);
    g_free(f);
}

static int by_name(gconstpointer a, gconstpointer b)
{
    return strcmp((*(CpmFile *const *)a)->name, (*(CpmFile *const *)b)->name);
}

GPtrArray *link_parse_files(const char *out, char letter)
{
    GPtrArray *files = g_ptr_array_new_with_free_func((GDestroyNotify)cpm_file_free);
    GMatchInfo *m;
    g_regex_match(regex("^\\s*(\\d+)\\s+(\\d+)k\\s+\\d+\\s+(R/[OW])\\s+([A-P]):"
                        "(\\()?([^\\s()]+)\\)?\\s*$", G_REGEX_MULTILINE), out, 0, &m);
    for (; g_match_info_matches(m); g_match_info_next(m, NULL)) {
        char **g = g_match_info_fetch_all(m);
        if (g[4][0] == letter) {
            CpmFile *f = g_new(CpmFile, 1);
            f->name = g_strdup(g[6]);
            f->records = atoi(g[1]);
            f->read_only = !strcmp(g[3], "R/O");
            f->system = g[5][0] == '(';
            g_ptr_array_add(files, f);
        }
        g_strfreev(g);
    }
    g_match_info_free(m);
    g_ptr_array_sort(files, by_name);
    return files;
}

/* A>  J>  1A>  A0>  A0:NAME>  and ZPM3's  01:42 A0:SYSTEM> */
gboolean link_ends_in_prompt(const char *text)
{
    return matches("(?:^|[\\r\\n])(?:\\d\\d:\\d\\d )?"
                   "(?:\\d{1,2}[A-P]|[A-P]\\d{0,2})(?::[^>\\s]*)?>\\s*$", text);
}

/* --- where the machine is ------------------------------------------------ */

/*
 * These are all printed by RomWBW's own loader (Source/HBIOS/romldr.asm), so
 * they are the same on any build: str_prompt, str_load, str_boot1, str_reboot.
 * The Monitor's "Monitor Ready" comes from dbgmon.asm.
 */
#define BOOT_PROMPT "Boot \\[H=Help\\]:\\s*$"
#define MON_PROMPT  "(?:^|[\\r\\n])[0-9A-F]{2}>\\s*$"

/*
 * Forth and both BASICs in the ROM wait at an ok, which is the only sign left
 * when PIPLine did not see the loader start them: connecting to a machine that
 * is already in Forth, say. Checked against everything else in the ROM:
 *   the RomWBW Monitor shows the memory bank and '>', the Hardware Monitor just
 *   prints Not Implemented, and the Small Computer Monitor on chip U2 uses '*'.
 * A dozen drivers do carry an "OK" status string, but they print it on the end
 * of a line, as in "IDE0: ... OK", so wanting the whole line keeps those out.
 */
#define OK_PROMPT   "(?:^|[\\r\\n])[ \\t]*[Oo][Kk][ \\t\\r\\n]*$"

/*
 * RomWBW polls every serial port and keyboard for two spaces in a row and hands
 * the console to whoever asks (romldr.asm, conpoll). When it lands on a video
 * card this port goes deaf, and the machine says so, sometimes over and over.
 * Two spaces ask for it back, which is what Move console here sends.
 */
#define AWAY_PROMPT "Console on Unit #\\d+\\s*$"

/* ROM applications that hand over to a CP/M prompt, so WHERE_CPM is right. */
static gboolean app_is_cpm(const char *app)
{
    return app && (!strcmp(app, "CP/M 2.2") || !strcmp(app, "Z-System"));
}

Where link_classify(const char *screen, const char *app, gboolean app_is_monitor)
{
    /* First, because nothing else on the screen means anything while the
     * console is somewhere else. */
    if (matches(AWAY_PROMPT, screen))
        return WHERE_AWAY;
    if (matches(BOOT_PROMPT, screen))
        return WHERE_BOOT;
    /* Fuzix asks which partition holds the files. */
    if (matches("(?:^|[\\r\\n])bootdev:\\s*$", screen))
        return WHERE_BOOTDEV;
    if (app && !app_is_cpm(app)) {
        /* A monitor's prompt can read as a CP/M one, so it has to be named as
         * a monitor before the shape is trusted. */
        if (app_is_monitor && matches(MON_PROMPT, screen))
            return WHERE_MONITOR;
        return WHERE_APP;
    }
    if (link_ends_in_prompt(screen))
        return WHERE_CPM;
    if (matches(OK_PROMPT, screen))
        return WHERE_APP;               /* something that takes lines, name unknown */
    return blank(screen) ? WHERE_UNKNOWN : WHERE_BUSY;
}

/* --- things the loader can start ----------------------------------------- */

/*
 * Loader keys that must not be put on a button.
 *
 *   I  moves the console to another serial port. The screen goes dead, and
 *      only a reset brings it back
 *   W  RomWBW Configure writes the settings kept in the clock chip
 *   X  the flash updater writes the ROM itself
 *   N  network boot waits for a server that may not be there
 *   R  reboot, and D and S, which print and come straight back. None of them
 *      start anything, so they do not belong in a list of things to boot
 *
 * Nothing stops any of these being typed in the terminal by hand. They are
 * only kept off the button.
 */
static const char no_button[] = "IWXNRDS";

/*
 * What to type to leave a ROM application and get the Boot prompt back. Each
 * one asks HBIOS for a restart, so the loader comes back by itself.
 *
 * Forth's word is lowercase in the dictionary, and CamelForth compares names
 * byte for byte, so BYE in capitals is not found. Checked against the word in
 * the built ROM, not just the source.
 *
 * The Monitor's B asks for a cold start rather than a warm one, so the whole
 * device list prints again, and the console can move to a video card on the
 * way. The wait below sends the two spaces that ask for it back.
 */
/* The stock RomWBW answers. A machine with something else in its ROM says so
 * in its settings, and link_set_program puts that in front of these. */
static const struct { const char *app, *leave; } leaves[] = {
    { "Monitor",     "B"   },
    { "Forth",       "bye" },
    { "BASIC",       "BYE" },
    { "Tasty BASIC", "BYE" },
};

const char *link_leave_default(const char *app)
{
    for (gsize i = 0; app && i < G_N_ELEMENTS(leaves); i++)
        if (!strcmp(app, leaves[i].app))
            return leaves[i].leave;
    return NULL;
}

/* What this machine was told, falling back on the built-in answer. */
static const char *leave_text(Link *l, const char *app)
{
    Program *p = program_for(l, app);
    return p && p->leave ? p->leave : link_leave_default(app);
}

BootItem *boot_item_new(void)
{
    BootItem *b = g_new0(BootItem, 1);
    b->offer = TRUE;
    return b;
}

BootItem *boot_item_copy(const BootItem *b)
{
    BootItem *n = g_new(BootItem, 1);
    *n = *b;
    n->name = g_strdup(b->name);
    n->answer = g_strdup(b->answer);
    n->leave = g_strdup(b->leave);
    return n;
}

void boot_item_free(BootItem *b)
{
    if (b) {
        g_free(b->name);
        g_free(b->answer);
        g_free(b->leave);
    }
    g_free(b);
}

char *boot_item_command(const BootItem *b)
{
    return b->key ? g_strdup_printf("%c", b->key) : g_strdup_printf("%d.%d", b->unit, b->slice);
}

char *boot_item_label(const BootItem *b)
{
    char *cmd = boot_item_command(b);
    char *out = b->name && *b->name ? g_strdup_printf("%s  %s", cmd, b->name) : g_strdup(cmd);
    g_free(cmd);
    return out;
}

/*
 * Read the loader's own help. Each line is two spaces, the key, spaces, " - "
 * and the name. Only a key that stands alone is taken: that leaves out
 * "<u>[.<s>]", and also "I <u> [<b>]" and "V [<v>]", which need arguments.
 */
GPtrArray *link_parse_boot_help(const char *out)
{
    GPtrArray *items = g_ptr_array_new_with_free_func((GDestroyNotify)boot_item_free);
    GMatchInfo *m;
    g_regex_match(regex("^  ([A-Za-z])\\s+-\\s+(\\S[^\\r\\n]*?)\\s*$", G_REGEX_MULTILINE),
                  out, 0, &m);
    for (; g_match_info_matches(m); g_match_info_next(m, NULL)) {
        char **g = g_match_info_fetch_all(m);
        BootItem *b = boot_item_new();
        b->key = g_ascii_toupper(g[1][0]);
        b->name = g_strdup(g[2]);
        b->offer = strchr(no_button, b->key) == NULL;
        g_ptr_array_add(items, b);
        g_strfreev(g);
    }
    g_match_info_free(m);
    return items;
}

/*
 * Read the loader's Slice Inventory, which lists only slices carrying a RomWBW
 * boot record. A Fuzix slice has none, so it is not in here.
 *
 *   Un.Sl Label
 *   ----- ----------------
 *   2.0   Unlabeled
 */
GPtrArray *link_parse_slices(const char *out)
{
    GPtrArray *items = g_ptr_array_new_with_free_func((GDestroyNotify)boot_item_free);
    GMatchInfo *m;
    g_regex_match(regex("^\\s*(\\d+)\\.(\\d+)\\s+(\\S[^\\r\\n]*?)\\s*$", G_REGEX_MULTILINE),
                  out, 0, &m);
    for (; g_match_info_matches(m); g_match_info_next(m, NULL)) {
        char **g = g_match_info_fetch_all(m);
        BootItem *b = boot_item_new();
        b->unit = atoi(g[1]);
        b->slice = atoi(g[2]);
        /* "Unlabeled" is what the disk says when nobody has run SLABEL on it. */
        b->name = strcmp(g[3], "Unlabeled") ? g_strdup(g[3]) : NULL;
        g_ptr_array_add(items, b);
        g_strfreev(g);
    }
    g_match_info_free(m);
    return items;
}

char *link_where_text(Where w, const char *app)
{
    switch (w) {
    case WHERE_BOOT:
        return g_strdup("At the Boot prompt");
    case WHERE_CPM:
        return g_strdup("At a CP/M prompt");
    case WHERE_MONITOR:
        return g_strdup("In the Monitor");
    case WHERE_APP:
        /* With no name, all that is known is that it is waiting to be typed at. */
        return app ? g_strdup_printf("%s is running", app) : g_strdup("Waiting at an ok prompt");
    case WHERE_BOOTDEV:
        return g_strdup("Fuzix is asking which partition to use");
    case WHERE_AWAY:
        return g_strdup("The console is on the video screen");
    case WHERE_BUSY:
        return g_strdup("A program is running");
    default:
        return g_strdup("Nothing on the screen yet");
    }
}


/* --- reading and typing -------------------------------------------------- */

static void add_text(GString *s, const guint8 *p, gsize n)
{
    for (gsize i = 0; i < n; i++)
        if (p[i])
            g_string_append_c(s, p[i]);
}

/*
 * Notice what the loader says it is doing. The loader prints "Loading <name>"
 * from the same table that makes its menu, so this is the only reliable way to
 * know that the Monitor, and not CP/M, is at the other end of a prompt.
 */
static void watch_text(Link *l, const guint8 *p, gsize n)
{
    add_text(l->watch, p, n);
    if (l->watch->len > WATCH)
        g_string_erase(l->watch, 0, l->watch->len - WATCH);
    char *text = strip_ansi(l->watch->str);
    GMatchInfo *m = NULL;
    if (g_regex_match(regex("Loading ([^\\r\\n]*)", 0), text, 0, &m)) {
        char *name = g_match_info_fetch(m, 1);
        /* The name is followed by progress dots, with no newline after them. */
        g_strchomp(name);
        for (char *end = name + strlen(name); end > name && end[-1] == '.'; end--)
            end[-1] = 0;
        g_free(l->app);
        l->app = name;
        g_string_truncate(l->watch, 0);
    }
    g_clear_pointer(&m, g_match_info_free);
    /* Back at the loader, or into an operating system: no ROM application now. */
    if (matches("Booting Disk Unit \\d+|Restarting System|Boot \\[H=Help\\]:", text)) {
        g_clear_pointer(&l->app, g_free);
        g_string_truncate(l->watch, 0);
    }
    g_free(text);
}

const char *link_app(Link *l) { return l->app; }

/* Read what has arrived, show it in the terminal, and add it to out. */
static gsize read_text(Link *l, GString *out)
{
    guint8 buf[4096];
    gsize n = port_read(l, buf, sizeof buf, 20);
    if (!n)
        return 0;
    add_text(l->tail, buf, n);
    if (l->tail->len > TAIL)
        g_string_erase(l->tail, 0, l->tail->len - TAIL);
    watch_text(l, buf, n);
    if (out)
        add_text(out, buf, n);
    l->on_text(buf, n, l->user);
    return n;
}

gboolean link_poll(Link *l)
{
    GString *out = g_string_new(NULL);
    read_text(l, out);
    gboolean line = strchr(out->str, '\n') != NULL;
    g_string_free(out, TRUE);
    return line;
}

/* The last characters as they look on the screen. after gets what is on the
 * line to the right of the cursor, which is where ZPM3 shows its guesses. */
static char *screen_tail(Link *l, char **after)
{
    char *text = strip_ansi(l->tail->str);
    GString *done = g_string_new(NULL), *line = g_string_new(NULL);
    gsize x = 0;
    for (char *p = text; *p; p++) {
        if (*p == '\a')
            continue;
        if (*p == '\b') {
            if (x)
                x--;
        } else if (*p == '\r' || *p == '\n') {
            g_string_append_len(done, line->str, line->len);
            g_string_append_c(done, *p);
            g_string_truncate(line, 0);
            x = 0;
        } else {
            if (x < line->len)
                line->str[x] = *p;
            else
                g_string_append_c(line, *p);
            x++;
        }
    }
    if (after)
        *after = g_strdup(line->str + x);
    g_string_append_len(done, line->str, line->len);
    g_string_free(line, TRUE);
    g_free(text);
    return g_string_free(done, FALSE);
}

gboolean link_at_prompt(Link *l)
{
    char *t = screen_tail(l, NULL);
    gboolean yes = link_ends_in_prompt(t);
    g_free(t);
    return yes;
}

Where link_where(Link *l)
{
    char *t = screen_tail(l, NULL);
    Program *p = program_for(l, l->app);
    /* Monitor is what RomWBW's own calls itself. Any other is named in settings. */
    gboolean mon = p ? p->monitor : (l->app && !strcmp(l->app, "Monitor"));
    Where w = link_classify(t, l->app, mon);
    g_free(t);
    return w;
}

/*
 * Ask for the console back. Two spaces is what the machine listens for, and it
 * is what the person would press, so there is nothing here they would not do.
 * At a prompt that already belongs to us the spaces are only whitespace.
 */
static gboolean take_console(Link *l, GError **error)
{
    link_write(l, "  ", 2);
    double end = now() + 4;
    while (carry_on(l, error)) {
        read_text(l, NULL);
        if (link_where(l) != WHERE_AWAY)
            return TRUE;
        if (now() > end) {
            FAIL(error, "The console is on the video screen and did not come back. Press the "
                        "space bar two times in the terminal here.");
            return FALSE;
        }
    }
    return FALSE;
}

/* Type like a person: one key, then wait for its echo. */
static void type_text(Link *l, const char *text)
{
    for (; *text && !l->dead; text++) {
        write_byte(l, *text);
        double end = now() + 0.05;
        while (now() < end && !l->dead)
            if (read_text(l, NULL))
                break;
    }
}

/* Type a command and press Return. */
static void enter(Link *l, const char *text)
{
    type_text(l, text);
    double end = now() + 0.1;
    while (now() < end && !l->dead)
        read_text(l, NULL);
    char *after, *t = screen_tail(l, &after);
    if (!blank(after))
        type_text(l, "\x0b");           /* ZPM3 guessed the rest. Ctrl-K takes it away. */
    g_free(after);
    g_free(t);
    /* The line just typed can look like the old prompt. Forget it. */
    g_string_truncate(l->tail, 0);
    write_byte(l, '\r');
}

/* Collect output until a prompt. Gives up after quiet seconds of silence. */
static char *wait_prompt(Link *l, double quiet, GError **error)
{
    GString *out = g_string_new(NULL);
    double last = now();
    gboolean nudged = FALSE;
    while (carry_on(l, error)) {
        if (read_text(l, out)) {
            last = now();
            if (out->len > 400000) {
                FAIL(error, "The machine keeps sending without a stop. Unplug the serial "
                            "adapter, plug it in, and connect again.");
                break;
            }
        } else if (now() - last > 0.12 && link_at_prompt(l)) {
            char *clean = strip_ansi(out->str);
            g_string_free(out, TRUE);
            return clean;
        } else if (now() - last > quiet) {
            /* The machine sometimes holds output until one more key is sent. */
            if (nudged) {
                FAIL(error, "The machine did not come back to the CP/M prompt.");
                break;
            }
            write_byte(l, '\r');
            nudged = TRUE;
            last = now();
        }
    }
    g_string_free(out, TRUE);
    return NULL;
}

#define AT_BOOT "The machine is at the Boot prompt. Start CP/M first: type C in the terminal."

/*
 * Make sure CP/M is waiting for a command, without disturbing a program.
 *
 * The one case this cannot catch is connecting while the machine is already in
 * the Monitor: with no "Loading Monitor" seen, 8E> is indistinguishable from a
 * CP/M prompt for user 8 drive E. CP/M commands typed there do no harm, they
 * are simply not understood.
 */
static gboolean need_prompt(Link *l, GError **error)
{
    read_text(l, NULL);
    if (link_where(l) == WHERE_AWAY && !take_console(l, error))
        return FALSE;
    switch (link_where(l)) {
    case WHERE_BOOT:
        FAIL(error, AT_BOOT);
        return FALSE;
    case WHERE_MONITOR:
        FAIL(error, "The machine is in the Monitor. Its prompt looks like a CP/M prompt, but "
                    "CP/M commands do not work there. Type B in the terminal to get back to the "
                    "Boot prompt, then start CP/M.");
        return FALSE;
    case WHERE_BOOTDEV:
        FAIL(error, "Fuzix is asking which partition to use. PIPLine copies files to CP/M.");
        return FALSE;
    case WHERE_APP:
        /* The name is only known when the loader was seen starting it. */
        if (l->app)
            FAIL(error, "%s is running on the machine, not CP/M. Leave it first.", l->app);
        else
            FAIL(error, "The machine is waiting at an ok prompt, which is Forth or a BASIC, "
                        "not CP/M. Leave it first.");
        return FALSE;
    case WHERE_BUSY:
        FAIL(error, "The machine is not at a CP/M prompt. Finish the program that is running, "
                    "or clear the line you started, then try again.");
        return FALSE;
    default:
        break;                      /* already at a CP/M prompt, or nothing on the screen */
    }
    g_string_truncate(l->tail, 0);
    write_byte(l, '\r');
    double end = now() + 3;
    while (now() < end) {
        if (!carry_on(l, error))
            return FALSE;
        if (!read_text(l, NULL) && link_where(l) == WHERE_CPM)
            return TRUE;
    }
    char *tail = screen_tail(l, NULL);
    if (strstr(tail, "Boot ["))
        FAIL(error, AT_BOOT);
    else if (!blank(tail))
        FAIL(error, "The machine answered, but not with a CP/M prompt. Look at the terminal.");
    else
        FAIL(error, "No answer from the machine. If its console is on the VGA screen, go to the "
                    "Boot prompt and press the space bar two times in the terminal here.");
    g_free(tail);
    return FALSE;
}

/* Turn a CP/M error line in the output into a message, and drop the output. */
static gboolean cpm_error(char **out, GError **error)
{
    GMatchInfo *m = NULL;
    gboolean bad = *out && g_regex_match(
        regex("(?:Bdos Err|CP/M Error) On [A-P][^\\r\\n]*", G_REGEX_CASELESS), *out, 0, &m);
    if (bad) {
        char *said = g_match_info_fetch(m, 0);
        FAIL(error, "CP/M reports: %s", g_strstrip(said));
        g_free(said);
        g_clear_pointer(out, g_free);
    }
    if (m)
        g_match_info_free(m);
    return bad;
}

G_GNUC_PRINTF(4, 5)
static char *command(Link *l, double quiet, GError **error, const char *format, ...)
{
    va_list ap;
    va_start(ap, format);
    char *text = g_strdup_vprintf(format, ap);
    va_end(ap);
    enter(l, text);
    g_free(text);
    char *out = wait_prompt(l, quiet, error);
    cpm_error(&out, error);
    return out;
}

/* --- drives and files ---------------------------------------------------- */

/* Find the ROM disk and list the drives. The letters change with the slice
 * that was started, so they are never assumed. */
static gboolean find_drives(Link *l, GError **error)
{
    if (!need_prompt(l, error))
        return FALSE;
    /* C: first. After a start from a slice it is the ROM disk. After a start
     * from ROM it is slice 2.0, which has its own ASSIGN, or B: has it. */
    for (const char *rom = "CB"; *rom; rom++) {
        char *out = command(l, 8, error, "%c:ASSIGN", *rom);
        if (!out)
            return FALSE;
        GPtrArray *found = g_ptr_array_new_with_free_func((GDestroyNotify)drive_free);
        char rom_letter = 0;
        GMatchInfo *m;
        g_regex_match(regex("([A-P]):=([A-Z]+\\d*):(\\d+)\\s+[A-P]:=(\\d+)\\.(\\d+)", 0), out, 0, &m);
        for (; g_match_info_matches(m); g_match_info_next(m, NULL)) {
            char **g = g_match_info_fetch_all(m);
            Drive *d = g_new(Drive, 1);
            *d = (Drive){ g[1][0], g_strdup(g[2]), atoi(g[3]), atoi(g[4]) };
            if (!rom_letter && drive_is_rom(d))
                rom_letter = d->letter;
            g_ptr_array_add(found, d);
            g_strfreev(g);
        }
        g_match_info_free(m);
        g_free(out);
        if (!found->len) {
            g_ptr_array_unref(found);
            continue;
        }
        g_clear_pointer(&l->drives, g_ptr_array_unref);
        l->drives = found;
        if (!rom_letter) {
            FAIL(error, "The ROM disk has no drive letter, so XM cannot be found.");
            return FALSE;
        }
        l->rom = rom_letter;
        l->stale = FALSE;
        return TRUE;
    }
    FAIL(error, "Cannot find the RomWBW tools on B: or C:.");
    return FALSE;
}

GPtrArray *link_read_drives(Link *l, GError **error)
{
    if (!find_drives(l, error))
        return NULL;
    GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)drive_free);
    for (guint i = 0; i < l->drives->len; i++)
        g_ptr_array_add(out, drive_copy(l->drives->pdata[i]));
    return out;
}

/* Stop if the letter now means a different disk. */
gboolean link_check_drive(Link *l, const Drive *want, GError **error)
{
    if (!(l->stale ? find_drives(l, error) : need_prompt(l, error)))
        return FALSE;
    for (guint i = 0; i < l->drives->len; i++) {
        const Drive *d = l->drives->pdata[i];
        if (d->letter == want->letter && d->sub == want->sub && !strcmp(d->device, want->device))
            return TRUE;
    }
    FAIL(error, "Drive %c: is a different disk now. Press Refresh and choose the drive again.",
         want->letter);
    return FALSE;
}

GPtrArray *link_list_files(Link *l, const Drive *d, GError **error)
{
    if (!link_check_drive(l, d, error))
        return NULL;
    char *out = command(l, 15, error, "%c:STAT %c:*.*", l->rom, d->letter);
    if (!out)
        return NULL;
    GPtrArray *files = link_parse_files(out, d->letter);
    char *lower = g_ascii_strdown(out, -1);
    if (!files->len && !strstr(lower, "not found")) {
        FAIL(error, "Cannot read the list of files on %c:.", d->letter);
        g_clear_pointer(&files, g_ptr_array_unref);
    }
    g_free(lower);
    g_free(out);
    return files;
}

static CpmFile *find_file(GPtrArray *files, const char *name)
{
    for (guint i = 0; i < files->len; i++)
        if (!strcmp(((CpmFile *)files->pdata[i])->name, name))
            return files->pdata[i];
    return NULL;
}

/* CP/M calls it ERA. ZPM3 has no ERA and calls it ERASE. */
static gboolean either_command(Link *l, const char *a, const char *b, const char *args,
                               GError **error)
{
    const char *names[] = { a, b };
    for (int i = 0; i < 2; i++) {
        char *out = command(l, 8, error, "%s %s", names[i], args);
        if (!out)
            return FALSE;
        /* An unknown command comes back as  ERA?  on its own line. */
        gboolean unknown = FALSE;
        char **lines = g_strsplit_set(out, "\r\n", -1);
        for (char **p = lines; *p; p++) {
            char *s = g_strchug(*p);
            if (g_str_has_prefix(s, names[i])) {
                s += strlen(names[i]);
                unknown |= *s == '?' || (*s == ' ' && s[1] == '?');
            }
        }
        g_strfreev(lines);
        g_free(out);
        if (!unknown)
            return TRUE;
    }
    FAIL(error, "This system has no %s or %s command.", a, b);
    return FALSE;
}

static gboolean erase(Link *l, const Drive *d, const char *name, GError **error)
{
    char *args = g_strdup_printf("%c:%s", d->letter, name);
    gboolean ok = either_command(l, "ERA", "ERASE", args, error);
    g_free(args);
    return ok;
}

/* --- XMODEM -------------------------------------------------------------- */

static guint16 crc16(const guint8 *p, gsize n)
{
    guint16 crc = 0;
    while (n--) {
        crc ^= *p++ << 8;
        for (int i = 0; i < 8; i++)
            crc = crc & 0x8000 ? (crc << 1) ^ 0x1021 : crc << 1;
    }
    return crc;
}

/* The first real reason in XM's "++ reason ++" messages, or NULL. After a
 * cancel of ours, XM also talks about the cancel. That is not a reason. */
static char *xm_reason(const char *out)
{
    char *found = NULL;
    GMatchInfo *m;
    g_regex_match(regex("\\+\\+ *(.+?) *\\+\\+", 0), out, 0, &m);
    for (; !found && g_match_info_matches(m); g_match_info_next(m, NULL)) {
        char *said = g_match_info_fetch(m, 1), *lower = g_ascii_strdown(said, -1);
        if (!strstr(lower, "cancel") && !strstr(lower, "deleted"))
            found = g_strdup(said);
        g_free(lower);
        g_free(said);
    }
    g_match_info_free(m);
    return found;
}

/* Start XM and wait until it is ready for the transfer. */
static char *start_xm(Link *l, const char *text, GError **error)
{
    enter(l, text);
    GString *out = g_string_new(NULL);
    double end = now() + 20;
    while (carry_on(l, error)) {
        gsize n = read_text(l, out);
        if (strstr(out->str, "pause, Ctrl-X\r\n"))
            return g_string_free(out, FALSE);
        if (!n && link_at_prompt(l)) {
            char *why = xm_reason(out->str);
            FAIL(error, "XM reports: %s", why ? why : "no reason given");
            g_free(why);
            break;
        }
        if (now() > end) {
            FAIL(error, "XM did not start.");
            break;
        }
    }
    g_string_free(out, TRUE);
    return NULL;
}

/* Cancel XM and get back to the prompt. Works with cancel already set.
 * Returns what XM said. */
static char *stop_xm(Link *l)
{
    /* Let the block that is on its way finish. XM does not listen before that. */
    guint8 buf[4096];
    GString *rest = g_string_new(NULL);
    double end = now() + 5, last = now();
    while (now() < end && now() - last < 0.4 && !l->dead) {
        gsize n = port_read(l, buf, sizeof buf, 20);
        if (n) {
            add_text(rest, buf, n);
            if (rest->len > TAIL)
                g_string_erase(rest, 0, rest->len - TAIL);
            last = now();
        }
    }
    if (matches("\\+\\+\\s+(?:\\d\\d:\\d\\d )?\\S{1,12}>\\s*$", rest->str)) {
        /* XM had already stopped by itself, with a message. */
        g_string_assign(l->tail, rest->str);
        char *said = g_strdup(strstr(rest->str, "++"));
        l->on_text((const guint8 *)"\r\n", 2, l->user);
        l->on_text((const guint8 *)said, strlen(said), l->user);
        g_string_free(rest, TRUE);
        return said;
    }
    g_string_truncate(l->tail, 0);
    g_string_truncate(rest, 0);
    for (int i = 0; i < 6 && !l->dead; i++) {
        /* XM wants two, between 0.1 and 1 second apart. */
        write_byte(l, CAN);
        g_usleep(400000);
        write_byte(l, CAN);
        end = now() + 2.5;
        while (now() < end && !l->dead)
            if (!read_text(l, rest) && link_at_prompt(l))
                return g_string_free(rest, FALSE);
    }
    return g_string_free(rest, FALSE);
}

/* Read up to n bytes for the transfer. They do not go to the terminal.
 * Returns how many came, or -1 if the job must stop. */
static int raw(Link *l, guint8 *buf, int n, double seconds, GError **error)
{
    int got = 0;
    double end = now() + seconds;
    while (got < n && now() < end) {
        if (!carry_on(l, error))
            return -1;
        got += port_read(l, buf + got, n - got, 20);
    }
    return got;
}

typedef struct {
    LinkProgress progress;
    gpointer user;
    GByteArray *data;
} Transfer;

typedef gboolean (*Body)(Link *l, const char *xm_said, Transfer *t, GError **error);

static gboolean transfer(Link *l, const char *text, Body body, Transfer *t, GError **error)
{
    char *out = start_xm(l, text, error);
    if (!out)
        return FALSE;
    GError *e = NULL;
    gboolean ok = body(l, out, t, &e);
    g_free(out);
    if (ok) {
        g_string_truncate(l->tail, 0);
        out = wait_prompt(l, 10, error);
        ok = out != NULL;
        g_free(out);
        return ok;
    }
    char *said = stop_xm(l), *why = xm_reason(said);
    if (why && !g_error_matches(e, LINK_ERROR, LINK_CANCELLED)) {
        FAIL(error, "%s XM reports: %s", e->message, why);
        g_error_free(e);
    } else {
        g_propagate_error(error, e);
    }
    if (!l->dead && !link_at_prompt(l))
        g_prefix_error(error, "XM did not stop, so the machine is not at the CP/M prompt. "
                              "Press Ctrl-X twice in the terminal, or reset it.\n\n");
    g_free(why);
    g_free(said);
    return FALSE;
}

static gboolean receive_body(Link *l, const char *xm_said, Transfer *t, GError **error)
{
    gsize total = 0;
    const char *p = strstr(xm_said, "File size:");
    if (p)
        total = (gsize)atoi(p + strlen("File size:")) * 128;
    guint8 head, b[1028], expect = 1;
    int bad = 0, got;
    gboolean started = FALSE;
    write_byte(l, CRC_REQ);
    for (;;) {
        if ((got = raw(l, &head, 1, 3, error)) < 0)
            return FALSE;
        if (got && head == EOT) {
            write_byte(l, ACK);
            break;
        }
        if (got && head == CAN) {
            FAIL(error, "The machine stopped the transfer.");
            return FALSE;
        }
        int size = !got ? 0 : head == SOH ? 128 : head == STX ? 1024 : 0;
        gboolean ok = FALSE;
        if (size) {
            if ((got = raw(l, b, size + 4, 4, error)) < 0)
                return FALSE;
            ok = got == size + 4 && (b[0] ^ b[1]) == 0xff && crc16(b + 2, size + 2) == 0;
        }
        if (!ok) {
            if (++bad > 10) {
                FAIL(error, "Too many bad blocks.");
                return FALSE;
            }
            while ((got = raw(l, b, 256, 0.3, error)) > 0)
                ;
            if (got < 0)
                return FALSE;
            write_byte(l, started ? NAK : CRC_REQ);
            continue;
        }
        started = TRUE;
        if (b[0] == expect) {
            if (t->data->len + size > MAX_FILE) {
                FAIL(error, "More came than a CP/M file can hold. The copy is not right.");
                return FALSE;
            }
            g_byte_array_append(t->data, b + 2, size);
            expect++;
            bad = 0;
        } else if (b[0] != (guint8)(expect - 1)) {
            FAIL(error, "The blocks arrived in the wrong order.");
            return FALSE;
        }
        write_byte(l, ACK);
        if (t->progress)
            t->progress(t->data->len, total, t->user);
    }
    if (total && t->data->len != total) {
        FAIL(error, "The copy is %u bytes but the file is %zu.", t->data->len, total);
        return FALSE;
    }
    return TRUE;
}

/* Copy one file from the machine. */
GBytes *link_receive(Link *l, const Drive *d, const char *name,
                     LinkProgress progress, gpointer user, GError **error)
{
    Transfer t = { progress, user, g_byte_array_new() };
    char *text = g_strdup_printf("%c:XM SK %c:%s", l->rom, d->letter, name);
    gboolean ok = transfer(l, text, receive_body, &t, error);
    g_free(text);
    if (ok)
        return g_byte_array_free_to_bytes(t.data);
    g_byte_array_unref(t.data);
    return NULL;
}

static gboolean send_body(Link *l, const char *xm_said, Transfer *t, GError **error)
{
    (void)xm_said;
    guint8 reply = 0, pkt[1029];
    int got;
    double end = now() + 30;
    do {
        if ((got = raw(l, &reply, 1, 1, error)) < 0)
            return FALSE;
        if (now() > end) {
            FAIL(error, "XM did not ask for the file.");
            return FALSE;
        }
    } while (!got || reply != CRC_REQ);

    const guint8 *data = t->data->data;
    gsize pos = 0, total = t->data->len;
    guint8 num = 1;
    int bad = 0;
    guint slow = 0;
    while (pos < total) {
        int size = total - pos >= 1024 && bad < 4 ? 1024 : 128;
        pkt[0] = size == 1024 ? STX : SOH;
        pkt[1] = num;
        pkt[2] = 0xff - num;
        memcpy(pkt + 3, data + pos, size);
        guint16 crc = crc16(pkt + 3, size);
        pkt[3 + size] = crc >> 8;
        pkt[4 + size] = crc & 0xff;
        tcflush(l->fd, TCIFLUSH);
        for (int i = 0; i < size + 5; i += BURST) {
            link_write(l, pkt + i, MIN(BURST, size + 5 - i));
            tcdrain(l->fd);
            g_usleep(gaps_us[slow]);
        }
        end = now() + 15;
        do {
            if ((got = raw(l, &reply, 1, 1, error)) < 0)
                return FALSE;
        } while (now() < end && !(got && (reply == ACK || reply == NAK || reply == CAN)));
        if (got && reply == ACK) {
            pos += size;
            num++;
            bad = 0;
            if (t->progress)
                t->progress(pos, total, t->user);
        } else if (got && reply == CAN) {
            FAIL(error, "The machine stopped the transfer. The disk could be full.");
            return FALSE;
        } else {
            slow = MIN(slow + 1, G_N_ELEMENTS(gaps_us) - 1);
            if (++bad > 10) {
                FAIL(error, "Too many bad blocks.");
                return FALSE;
            }
        }
    }
    for (int i = 0; i < 10; i++) {
        write_byte(l, EOT);
        if ((got = raw(l, &reply, 1, 5, error)) < 0)
            return FALSE;
        if (got && reply == ACK)
            return TRUE;
    }
    FAIL(error, "The machine did not confirm the end of the file.");
    return FALSE;
}

static gboolean send_file(Link *l, const Drive *d, const char *name, GBytes *data,
                          LinkProgress progress, gpointer user, GError **error)
{
    gsize n;
    const guint8 *p = g_bytes_get_data(data, &n);
    if (!n) {
        FAIL(error, "The file is empty. XMODEM cannot send an empty file.");
        return FALSE;
    }
    Transfer t = { progress, user, g_byte_array_sized_new(n + 128) };
    g_byte_array_append(t.data, p, n);
    while (t.data->len % 128)
        g_byte_array_append(t.data, (const guint8 *)"\x1a", 1);
    char *text = g_strdup_printf("%c:XM R %c:%s", l->rom, d->letter, name);
    gboolean ok = transfer(l, text, send_body, &t, error);
    g_free(text);
    g_byte_array_unref(t.data);
    return ok;
}

/*
 * Copy one file to the machine.
 *
 * XM refuses a name that exists. To replace a file, the new one goes over
 * under a temporary name first, so a failed copy leaves the old file alone.
 */
gboolean link_send(Link *l, const Drive *d, const char *name, GBytes *data, gboolean replace,
                   LinkProgress progress, gpointer user, GError **error)
{
    if (!replace)
        return send_file(l, d, name, data, progress, user, error);

    GPtrArray *files = link_list_files(l, d, error);
    if (!files)
        return FALSE;
    gboolean there = find_file(files, name) != NULL;
    /* Two names that are not in use: one for the new copy, one to keep the old file. */
    char *spare[2] = { NULL, NULL };
    for (int n = 0, k = 0; n < 100 && k < 2; n++) {
        char *try = g_strdup_printf("%s.T%02d", TEMP_NAME, n);
        if (find_file(files, try) || !strcmp(try, name))
            g_free(try);
        else
            spare[k++] = try;
    }
    g_ptr_array_unref(files);
    gboolean ok = FALSE;
    if (!spare[1]) {
        FAIL(error, "%c: has no free CPMXFER.Tnn name to copy through.", d->letter);
    } else if (!there) {
        ok = send_file(l, d, name, data, progress, user, error);
    } else if (send_file(l, d, spare[0], data, progress, user, error)) {
        /* The old file is only erased once the new one has its name. */
        if (!link_rename(l, d, name, spare[1], error)) {
            g_prefix_error(error, "The new copy is on %c: as %s. ", d->letter, spare[0]);
        } else if (!link_rename(l, d, spare[0], name, error)) {
            GError *back = NULL;
            link_rename(l, d, spare[1], name, &back);
            g_prefix_error(error, back ? "The old file is now %s and the new copy is %s. "
                                       : "The old file is back. The new copy is %s. ",
                           back ? spare[1] : spare[0], spare[0]);
            g_clear_error(&back);
        } else if (!erase(l, d, spare[1], error)) {
            g_prefix_error(error, "The copy worked. The old file is still on %c: as %s. ",
                           d->letter, spare[1]);
        } else {
            ok = TRUE;
        }
    }
    g_free(spare[0]);
    g_free(spare[1]);
    return ok;
}

/* Erase one file, and check that it went. */
gboolean link_erase(Link *l, const Drive *d, const char *name, GError **error)
{
    if (!erase(l, d, name, error))
        return FALSE;
    GPtrArray *files = link_list_files(l, d, error);
    if (!files)
        return FALSE;
    gboolean gone = !find_file(files, name);
    g_ptr_array_unref(files);
    if (!gone)
        FAIL(error, "It is still on %c: after %s.", d->letter, "ERA");
    return gone;
}

/* Rename one file, and check that it worked. */
gboolean link_rename(Link *l, const Drive *d, const char *from, const char *to, GError **error)
{
    char *args = g_strdup_printf("%c:%s=%c:%s", d->letter, to, d->letter, from);
    gboolean ok = either_command(l, "REN", "RENAME", args, error);
    g_free(args);
    GPtrArray *files = ok ? link_list_files(l, d, error) : NULL;
    if (!files)
        return FALSE;
    ok = find_file(files, to) && !find_file(files, from);
    g_ptr_array_unref(files);
    if (!ok)
        FAIL(error, "CP/M did not rename it.");
    return ok;
}

/* --- the loader ---------------------------------------------------------- */

/*
 * Wait until the machine stops printing and is somewhere that can be named.
 * Booting prints a lot, so this waits for quiet rather than for one pattern.
 */
static gboolean settle(Link *l, GString *out, double seconds, GError **error)
{
    double end = now() + seconds, last = now();
    while (carry_on(l, error)) {
        if (read_text(l, out)) {
            last = now();
        } else if (now() - last > 0.3) {
            Where w = link_where(l);
            if (w != WHERE_BUSY && w != WHERE_UNKNOWN)
                return TRUE;
        }
        if (now() > end) {
            FAIL(error, "The machine has not come back to a prompt. Look at the terminal.");
            return FALSE;
        }
    }
    return FALSE;
}

/* Type a loader command and collect what it prints, up to the Boot prompt. */
static char *boot_command(Link *l, const char *text, double quiet, GError **error)
{
    enter(l, text);
    GString *out = g_string_new(NULL);
    double last = now();
    while (carry_on(l, error)) {
        if (read_text(l, out)) {
            last = now();
        } else if (now() - last > 0.2 && link_where(l) == WHERE_BOOT) {
            char *clean = strip_ansi(out->str);
            g_string_free(out, TRUE);
            return clean;
        } else if (now() - last > quiet) {
            FAIL(error, "The loader did not come back to the Boot prompt.");
            break;
        }
    }
    g_string_free(out, TRUE);
    return NULL;
}

/*
 * Get to the Boot prompt, which throws away whatever was running. REBOOT is a
 * RomWBW tool and lives on the ROM disk, so nothing has to be installed.
 *
 * After the restart the console can land on a video card instead of this serial
 * port, and then nothing more arrives here. Two spaces ask the loader to move
 * the console back, which is what the "Move console here" button sends. They do
 * no harm when the console is already here: the loader skips leading spaces.
 */
/*
 * Type something meant to get out of where we are, and wait to see where that
 * left us. TRUE for the Boot prompt or a CP/M prompt, since either is progress:
 * a Forth run from CP/M comes back to CP/M, not to the loader.
 */
static gboolean step_out(Link *l, const char *text, double seconds, GError **error)
{
    enter(l, text);
    l->stale = TRUE;
    double end = now() + seconds;
    gboolean asked = FALSE;
    while (carry_on(l, error)) {
        read_text(l, NULL);
        Where w = link_where(l);
        if (w == WHERE_BOOT || w == WHERE_CPM)
            return TRUE;
        /* A cold start can hand the console to a video card on the way. */
        if (!asked && now() > end - seconds / 3) {
            link_write(l, "  ", 2);
            asked = TRUE;
        }
        if (now() > end)
            return FALSE;
    }
    return FALSE;
}

/*
 * Walk to the Boot prompt, one step a turn.
 *
 * It can take more than one. A Forth or a BASIC started from CP/M leaves to a
 * CP/M prompt, and only then can REBOOT run, so where we ended up is looked at
 * again rather than assumed.
 */
gboolean link_to_boot(Link *l, GError **error)
{
    for (int step = 0; step < 5; step++) {
        read_text(l, NULL);
        Where w = link_where(l);
        switch (w) {
        case WHERE_BOOT:
            return TRUE;
        case WHERE_AWAY:
            if (!take_console(l, error))
                return FALSE;
            continue;
        case WHERE_BOOTDEV:
            FAIL(error, "Fuzix is starting and is waiting for an answer. Press reset on the "
                        "machine to get the Boot prompt back.");
            return FALSE;
        case WHERE_BUSY:
            FAIL(error, "A program is running on the machine. Finish it, or clear the line you "
                        "started, then press Boot again.");
            return FALSE;
        case WHERE_CPM:
        case WHERE_UNKNOWN: {
            if (!l->rom ? !find_drives(l, error) : !need_prompt(l, error))
                return FALSE;
            char *text = g_strdup_printf("%c:REBOOT /W", l->rom);
            gboolean ok = step_out(l, text, 30, error);
            g_free(text);
            if (!ok) {
                if (!*error)
                    FAIL(error, "REBOOT did not bring the Boot prompt back. If the console is "
                                "on the video screen, press Move console here and try again.");
                return FALSE;
            }
            continue;
        }
        default:
            break;                      /* the Monitor, or a ROM program */
        }

        const char *leave = leave_text(l, l->app);
        if (leave) {
            if (!step_out(l, leave, 30, error)) {
                if (!*error)
                    FAIL(error, "Typing %s did not get out of %s.", leave,
                         l->app ? l->app : "it");
                return FALSE;
            }
            continue;
        }
        /*
         * Nothing to look the answer up by, which happens for anything the
         * loader did not start: DX-Forth run from a CP/M drive, say. All that
         * is known is that it waits at an ok, so it is a Forth or a BASIC, and
         * every one of those leaves with bye or BYE. The wrong one is only an
         * unknown word, which earns a complaint and nothing worse, so both can
         * be tried.
         */
        /* A cancelled job can leave half a line typed, and bye stuck on the end
         * of it is not a word. An empty line costs one more ok and clears it. */
        write_byte(l, '\r');
        double quiet = now() + 0.6;
        while (now() < quiet && !l->dead)
            read_text(l, NULL);
        gboolean moved = step_out(l, "bye", 8, NULL);
        if (!moved && carry_on(l, error))
            moved = step_out(l, "BYE", 8, NULL);
        if (!carry_on(l, error))
            return FALSE;
        if (!moved) {
            FAIL(error, "PIPLine could not get out of what is running. Typing bye and BYE did "
                        "nothing. Bring the machine to its Boot prompt yourself, then press "
                        "Boot again.");
            return FALSE;
        }
    }
    FAIL(error, "The machine did not reach the Boot prompt. Look at the terminal.");
    return FALSE;
}

/* The loader's own menu. Pressing H prints it and comes straight back. */
GPtrArray *link_boot_help(Link *l, GError **error)
{
    if (link_where(l) != WHERE_BOOT) {
        FAIL(error, "The machine is not at the Boot prompt.");
        return NULL;
    }
    char *out = boot_command(l, "H", 10, error);
    if (!out)
        return NULL;
    GPtrArray *items = link_parse_boot_help(out);
    g_free(out);
    if (!items->len) {
        FAIL(error, "The loader's list of choices could not be read.");
        g_clear_pointer(&items, g_ptr_array_unref);
    }
    return items;
}

/*
 * The loader's Slice Inventory. It reads the boot record of every slice on
 * every disk, so it is slow, and it prints nothing while it works.
 */
GPtrArray *link_boot_slices(Link *l, GError **error)
{
    if (link_where(l) != WHERE_BOOT) {
        FAIL(error, "The machine is not at the Boot prompt.");
        return NULL;
    }
    char *out = boot_command(l, "S", 90, error);
    if (!out)
        return NULL;
    GPtrArray *items = link_parse_slices(out);
    g_free(out);
    return items;
}

/* Start one thing. Everything that was running is gone after this. */
gboolean link_boot_go(Link *l, const BootItem *b, GError **error)
{
    if (!link_to_boot(l, error))
        return FALSE;
    char *cmd = boot_item_command(b);
    enter(l, cmd);
    g_free(cmd);
    l->stale = TRUE;                /* the drive letters move with the slice */
    if (!settle(l, NULL, 60, error))
        return FALSE;
    /* Fuzix then asks which partition holds the files. */
    if (b->answer && *b->answer && link_where(l) == WHERE_BOOTDEV) {
        enter(l, b->answer);
        if (!settle(l, NULL, 60, error))
            return FALSE;
    }
    return TRUE;
}

/* --- running one line ---------------------------------------------------- */

/*
 * How long the machine may stay silent before this gives up waiting. A line
 * that starts a program which prints nothing to the serial port, like a demo
 * drawing on the video card, looks exactly like a slow command from here, so
 * this has to be longer than the slowest command worth waiting for. Reading a
 * CompactFlash slice with STAT has taken 15 seconds.
 */
#define RUN_QUIET 40.0

/*
 * Type one line where the machine is now, and give back what it printed.
 *
 * Unlike PIPLine's own commands this never sends a carriage return to hurry
 * the machine along. There it knows what is listening; here the line may have
 * started anything, and a key pushed into somebody else's program could do
 * something unwanted.
 *
 * Instead, keys the user types are passed through while this waits, so a
 * program that wants an answer can be answered in the terminal and the prompt
 * comes back by itself. came_back is FALSE if it never did.
 */
char *link_run(Link *l, const char *text, gboolean *came_back, GError **error)
{
    *came_back = FALSE;
    read_text(l, NULL);
    if (link_where(l) == WHERE_AWAY && !take_console(l, error))
        return NULL;
    Where start = link_where(l);
    if (start == WHERE_BUSY) {
        FAIL(error, "The machine is in the middle of something. Wait for it to finish, or clear "
                    "the line you started in the terminal, then try again.");
        return NULL;
    }
    if (start == WHERE_UNKNOWN) {
        FAIL(error, "Nothing has come from the machine yet, so PIPLine cannot tell what would "
                    "read the line. Press Return in the terminal first.");
        return NULL;
    }
    /* Anything typed can move the drive letters, ASSIGN most of all. */
    l->stale = TRUE;
    enter(l, text);

    GString *out = g_string_new(NULL);
    double last = now();
    gboolean spoke = FALSE, stopped = FALSE;
    while (!*came_back) {
        if (!carry_on(l, error)) {
            stopped = TRUE;
            break;
        }
        /* Let the user answer whatever is running. */
        if (l->keys) {
            GBytes *key = l->keys(l->keys_user);
            if (key) {
                gsize n;
                const void *p = g_bytes_get_data(key, &n);
                link_write(l, p, n);
                g_bytes_unref(key);
                last = now();
            }
        }
        if (read_text(l, out)) {
            last = now();
            spoke = TRUE;
        } else if (spoke && now() - last > 0.4 && link_where(l) != WHERE_BUSY) {
            /* It answered and then stopped at something a line can be typed at.
             * WHERE_BUSY is exactly the case where the last line is not one. */
            *came_back = TRUE;
        } else if (now() - last > RUN_QUIET) {
            break;
        }
    }
    if (stopped) {
        g_string_free(out, TRUE);
        return NULL;
    }
    char *clean = strip_ansi(out->str);
    g_string_free(out, TRUE);
    if (*came_back && start == WHERE_CPM)
        cpm_error(&clean, error);
    return clean;
}

/* --- typing a file in ---------------------------------------------------- */

/*
 * What the ROM Forth and BASICs say when a line is wrong, from their own
 * source:
 *   CamelForth types the word it did not know and then '?'
 *     (Source/Forth/camel80h.azm, INTER5).
 *   Nascom BASIC prints '?', the message, then ' Error' (nascom.asm, ERROR:).
 *     That build has the long messages, not the two letter codes.
 *   Tasty BASIC answers WHAT?, HOW? or SORRY (TastyBasic/src/tastybasic.asm).
 *
 * Nothing can be done about an ABORT" message or a program's own output. Those
 * are just text, and there is no way to know they mean trouble.
 */
/* Nascom BASIC: '?', the message, then " Error". It then says Ok again. */
#define WRONG_BASIC "\\?[^\\r\\n]{0,40}Error"
/* Tasty BASIC's third answer. All three of its messages are in capitals. */
#define WRONG_SORRY "(?:^|[\\r\\n])\\s*SORRY"
/*
 * CamelForth types the word it did not know, then '?', then CR, with nothing
 * in between. Tasty BASIC's WHAT? and HOW? look the same. Requiring the line
 * end straight after the '?' keeps out a program printing "your name? ".
 */
#define WRONG_WORD "(?:^|[\\r\\n ])\\S*\\?[\\r\\n]"

gboolean link_line_wrong(const char *said, const char *const *extra)
{
    /* Anything the user said their own Forth or BASIC answers with. Added to
     * the built-in rules rather than replacing them, so this cannot make the
     * careful cases below worse. */
    for (gsize i = 0; extra && extra[i]; i++)
        if (*extra[i] && strstr(said, extra[i]))
            return TRUE;
    /* A named error wins outright: BASIC prints one and then says Ok again. */
    if (matches(WRONG_BASIC, said) || matches(WRONG_SORRY, said))
        return TRUE;
    /*
     * The bare word and '?' is harder, because it is also what a program prints
     * when it asks a question. An ok at the end settles it: a word Forth does
     * not know runs ABORT, which starts the loop again without printing one.
     */
    if (matches("\\b[Oo]k\\s*$", said))
        return FALSE;
    return matches(WRONG_WORD, said);
}

/* Silence after a line that is taken to mean it is ready for the next one. */
/*
 * How long to wait after a line that says nothing back, when nothing has been
 * set. Most lines of a Forth definition say nothing, so this is paid on nearly
 * every one of them and is what makes typing a file in feel slow. Shorter is
 * quicker; too short and a line arrives while the interpreter is still chewing
 * the last one, and the Z180 has almost no room to hold it.
 */

/*
 * Type one line and wait for whatever is listening to deal with it.
 *
 * Forth says "ok " after a line it interpreted, which is the quickest and
 * surest sign it is ready, so that is preferred. It says nothing at all in the
 * middle of a colon definition spread over several lines, and BASIC says
 * nothing when it stores a numbered line, so silence is the fallback.
 */
static char *type_line(Link *l, const char *line, GError **error)
{
    type_text(l, line);
    write_byte(l, '\r');
    GString *said = g_string_new(NULL);
    double last = now();
    while (carry_on(l, error)) {
        if (read_text(l, said)) {
            last = now();
            if (matches("\\b[Oo]k\\s*$", said->str))
                break;
        } else if (now() - last > l->pace / 1000.0) {
            break;
        }
    }
    if (!carry_on(l, NULL)) {
        g_string_free(said, TRUE);
        return NULL;
    }
    return g_string_free(said, FALSE);
}

gboolean link_type_file(Link *l, GBytes *text, LinkProgress progress, gpointer user,
                        GError **error)
{
    gsize n;
    const guint8 *p = g_bytes_get_data(text, &n);
    if (!is_text(p, n)) {
        FAIL(error, "That is not a plain text file, so it cannot be typed in.");
        return FALSE;
    }
    read_text(l, NULL);
    if (link_where(l) == WHERE_AWAY && !take_console(l, error))
        return FALSE;
    if (link_where(l) == WHERE_BUSY) {
        FAIL(error, "The machine is in the middle of something. Wait for it to finish, or clear "
                    "the line you started in the terminal, then try again.");
        return FALSE;
    }
    l->stale = TRUE;

    char *body = g_strndup((const char *)p, n);
    char **lines = g_strsplit(body, "\n", -1);
    g_free(body);
    guint total = g_strv_length(lines);
    /* A file that ends in a newline leaves one empty line. Do not type it. */
    while (total && !*g_strchomp(lines[total - 1]))
        total--;

    gboolean ok = TRUE;
    for (guint i = 0; i < total && ok; i++) {
        char *line = g_strchomp(lines[i]);          /* also drops the CR of a CRLF file */
        /* Forth splits words on spaces only, so a tab would become part of a
         * word. One space is the right swap; a tab inside a string is changed
         * with it, which is the price. */
        for (char *t = line; *t; t++)
            if (*t == '\t')
                *t = ' ';
        char *said = type_line(l, line, error);
        if (!said) {
            ok = FALSE;
            break;
        }
        if (link_line_wrong(said, (const char *const *)l->refusals)) {
            FAIL(error, "Line %u stopped it:\n\n    %s\n\nThe machine said:%s",
                 i + 1, line, g_strchomp(said));
            ok = FALSE;
        }
        g_free(said);
        if (ok && progress)
            progress(i + 1, total, user);
    }
    g_strfreev(lines);
    return ok;
}
