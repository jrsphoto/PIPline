/*
 * arc.h - unpack an archive into a folder.
 *
 * Nothing here knows about the window, the serial port or the network. It is
 * for the zip files that software mirrors hand out, and gets tar, gzip, lzh and
 * the rest from libarchive at no extra cost.
 *
 * CP/M's own .LBR is deliberately not handled. There is no standard tool for
 * it, its members are often squeezed or crunched, and RomWBW's ROM disk already
 * carries NULU, which opens one properly on the machine itself.
 */
#ifndef ARC_H
#define ARC_H

#include <gio/gio.h>

#define ARC_ERROR (arc_error_quark())
GQuark arc_error_quark(void);
enum { ARC_FAILED };

/* Text. These need no file. */
gboolean arc_is_archive(const char *name);
char *arc_safe_name(const char *entry);     /* NULL for a name that climbs out */

/* done is called in the main loop. folder is where the files ended up. */
typedef void (*ArcDone)(const char *folder, GError *error, gpointer user);
typedef void (*ArcProgress)(const char *name, int done, gpointer user);

void arc_unpack(const char *path, const char *folder, ArcProgress progress, ArcDone done,
                gpointer user);
void arc_cancel(void);

#endif
