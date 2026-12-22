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
} Where;

/* Ports. Text and names. These need no machine. */
char **link_find_ports(void);
char *link_cpm_name(const char *name, GHashTable *taken);
GBytes *link_to_cpm_text(GBytes *data);
GBytes *link_from_cpm_text(GBytes *data);
gboolean link_ends_in_prompt(const char *text);
GPtrArray *link_parse_files(const char *stat_output, char letter);
Where link_classify(const char *screen, const char *app);
char *link_where_text(Where w, const char *app);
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
