/*
 * link.h - talk to a RomWBW machine at its CP/M prompt over the serial port.
 *
 * Nothing here knows about the window. It types CP/M commands, reads the
 * answers, and moves files with XMODEM through RomWBW's XM program.
 */
#ifndef LINK_H
#define LINK_H

#include <glib.h>

#define LINK_ERROR (link_error_quark())
GQuark link_error_quark(void);
enum { LINK_FAILED, LINK_CANCELLED };

typedef struct Link Link;
typedef void (*LinkText)(const guint8 *data, gsize len, gpointer user);
typedef void (*LinkProgress)(gsize done, gsize total, gpointer user);
/* Anything the user typed while a line is running, or NULL. See link_run. */
typedef GBytes *(*LinkKeys)(gpointer user);

typedef struct {
    char letter;
    char *device;               /* MD0, MD1, IDE0 and so on */
    int sub, unit;
} Drive;

typedef struct {
    char *name;
    int records;                /* 128 bytes each */
    gboolean read_only, system;
} CpmFile;

/*
 * Where the machine is. The window shows this and switches buttons on and off.
 *
 * WHERE_MONITOR has to be told apart from WHERE_CPM by what the loader said it
 * started, not by the prompt. The Monitor prints the memory bank as two hex
 * digits and then '>', so its prompt reads as 8E>, which is exactly the shape
 * of a CP/M prompt for user 8 drive E.
 */
typedef enum {
    WHERE_UNKNOWN,              /* nothing on the screen yet, or cannot tell */
    WHERE_BUSY,                 /* something is running: the last line is not a prompt */
    WHERE_BOOT,                 /* the RomWBW loader, at Boot [H=Help]: */
    WHERE_CPM,                  /* a CP/M, ZSDOS or ZPM3 command prompt */
    WHERE_MONITOR,              /* the RomWBW Monitor */
    WHERE_APP,                  /* another ROM application: Forth, a BASIC, and so on */
    WHERE_BOOTDEV,              /* Fuzix, asking bootdev: */
    WHERE_AWAY,                 /* the console went to a video card, so this port is deaf */
} Where;

/*
 * One thing the loader can be asked to start. Either a key at the Boot prompt
 * (M for the Monitor, C for CP/M 2.2) or a disk slice typed as unit.slice.
 */
typedef struct {
    char key;                   /* loader key, or 0 for a disk slice */
    int unit, slice;            /* used when key is 0 */
    char *name;                 /* what to show: "Monitor", "ZPM3" */
    char *answer;               /* typed after it starts, for Fuzix's bootdev: */
    char *leave;                /* typed to get out of it, when the built-in guess is wrong */
    gboolean monitor;           /* its prompt looks like a CP/M one but is not */
    gboolean offer;             /* FALSE for loader keys that must not go on a button */
} BootItem;

/* Ports. Text and names. These need no machine. */
char **link_find_ports(void);
char *link_cpm_name(const char *name, GHashTable *taken);
GBytes *link_to_cpm_text(GBytes *data);
GBytes *link_from_cpm_text(GBytes *data);
gboolean link_ends_in_prompt(const char *text);
GPtrArray *link_parse_files(const char *stat_output, char letter);
Where link_classify(const char *screen, const char *app, gboolean app_is_monitor);
char *link_where_text(Where w, const char *app);
GPtrArray *link_parse_boot_help(const char *help_output);
GPtrArray *link_parse_slices(const char *slice_output);
/* A line Forth or BASIC refused. extra holds anything the user added, or NULL. */
gboolean link_line_wrong(const char *said, const char *const *extra);
const char *link_leave_default(const char *app);    /* the built-in guess, or NULL */

BootItem *boot_item_new(void);
BootItem *boot_item_copy(const BootItem *b);
void boot_item_free(BootItem *b);
char *boot_item_label(const BootItem *b);       /* "2.0  ZPM3", "M  Monitor" */
char *boot_item_command(const BootItem *b);     /* what gets typed: "2.0", "M" */

Drive *drive_copy(const Drive *d);
void drive_free(Drive *d);
gboolean drive_is_rom(const Drive *d);
char *drive_label(const Drive *d);
void cpm_file_free(CpmFile *f);

/* The link. on_text gets everything the machine sends, for the terminal. */
Link *link_open(const char *port, LinkText on_text, gpointer user, GError **error);
void link_close(Link *l);
void link_cancel(Link *l, gboolean on);         /* safe from another thread */
const char *link_dead(Link *l);                 /* why the port stopped, or NULL */
gboolean link_poll(Link *l);                    /* TRUE if a new line came in */
void link_write(Link *l, const void *data, gsize len);
void link_touched(Link *l);                     /* the user typed something */
gboolean link_at_prompt(Link *l);
Where link_where(Link *l);                      /* no typing: reads the screen */
const char *link_app(Link *l);                  /* ROM application started, or NULL */

/*
 * The loader. link_to_boot gets from a CP/M prompt to the Boot prompt, which
 * throws away whatever was running. The other two want the Boot prompt already.
 */
gboolean link_to_boot(Link *l, GError **error);
GPtrArray *link_boot_help(Link *l, GError **error);
GPtrArray *link_boot_slices(Link *l, GError **error);
gboolean link_boot_go(Link *l, const BootItem *b, GError **error);

/*
 * One line, typed wherever the machine is now. came_back says whether a prompt
 * returned; FALSE means the line started a program that is now waiting for the
 * user. Keys the user types reach the machine while this waits, so the program
 * can be answered in the terminal.
 */
void link_set_keys(Link *l, LinkKeys keys, gpointer user);

/*
 * What the window knows about this machine, which another machine will not
 * share: how to leave a ROM program, which of them has a prompt that looks like
 * CP/M, and any wording its Forth or BASIC uses to refuse a line. The built-in
 * answers cover a stock RomWBW; these override and extend them.
 */
void link_set_program(Link *l, const char *app, const char *leave, gboolean monitor);
void link_set_refusals(Link *l, const char *const *words);
/* How long to wait after a typed line that says nothing back, in milliseconds. */
void link_set_pace(Link *l, int ms);
void link_forget_programs(Link *l);
char *link_run(Link *l, const char *text, gboolean *came_back, GError **error);

/*
 * Type a text file in, line by line, as if the person typed it. For Forth and
 * the BASICs, where there is no file to copy. Stops at the first line the
 * machine answers with an error.
 */
gboolean link_type_file(Link *l, GBytes *text, LinkProgress progress, gpointer user,
                        GError **error);

/* Jobs. Each one wants the machine at a CP/M prompt. */
GPtrArray *link_read_drives(Link *l, GError **error);
gboolean link_check_drive(Link *l, const Drive *d, GError **error);
GPtrArray *link_list_files(Link *l, const Drive *d, GError **error);
GBytes *link_receive(Link *l, const Drive *d, const char *name,
                     LinkProgress progress, gpointer user, GError **error);
gboolean link_send(Link *l, const Drive *d, const char *name, GBytes *data, gboolean replace,
                   LinkProgress progress, gpointer user, GError **error);
gboolean link_erase(Link *l, const Drive *d, const char *name, GError **error);
gboolean link_rename(Link *l, const Drive *d, const char *from, const char *to, GError **error);

#endif
