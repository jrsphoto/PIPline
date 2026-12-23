# Putting PIPLine on a Mac

Notes for a session starting cold on a Mac. Written on Linux, so **nothing here
has been compiled or run on a Mac**: it is an inventory of what the code does
that is Linux-only, not a report of what happened when it was tried. Treat every
line as something to check, and correct this file as you find out.

Read `CLAUDE.md` first for how the program is put together, and `MACHINE.md`
before touching `link.c`.

## Settle the terminal question before anything else

PIPLine has no agent on the CP/M side. It types at the console and reads what
comes back, and the terminal is how the person drives the machine. It is not a
side panel that can be left out.

That terminal is **VTE**, a GNOME component built around Linux pseudo-terminal
behaviour. Whether it builds and works on macOS is the question that decides
whether this is a port or a rewrite, and everything else in this file is small
by comparison. So find out first:

```
brew install gtk4 vte3 libsoup libarchive pkg-config
pkg-config --modversion vte-2.91-gtk4
```

If that works, carry on down this file. If it does not, stop and say so, because
the answer changes the size of the job by an order of magnitude and that is
John's decision, not yours. Do not start writing a replacement terminal without
asking him.

A replacement would have to keep what `main.c` already relies on: bytes in and
out of the worker thread, the PC character set converted to UTF-8 on the way in,
a settable number of columns and lines, the colours and size from the Settings
window, and no keyboard shortcuts stealing keys from WordStar.

## What you need on the Mac

The **Xcode Command Line Tools**, not the full Xcode:

```
xcode-select --install
```

Homebrew needs them, and a `make` and `pkg-config` build of a C program needs
nothing more. Full Xcode is for app bundles, Interface Builder and the iOS
toolchain, none of which this uses. If a Homebrew formula later insists on full
Xcode, that is a fact about the formula; note it here.

Then the libraries, as in the block above. `gio-unix-2.0` comes with GLib and
should already be there.

## What ports unchanged

Most of it, and all of the hard-won parts:

* `link.c`'s conversation with the machine, the prompt shapes, the ways out of
  each ROM program, XMODEM through `XM`, the 16 bytes every 2 ms pacing.
* `card.c`'s layout detection, directory parsing and file reading.
* `web.c`, `arc.c`, and every test. `make check` should pass on a Mac on day
  one, and if it does not, that is a real finding worth chasing.
* The serial port itself. `termios`, `flock` and `TIOCEXCL` all exist on macOS.

`pc_delete` already copes with a filesystem that has no Trash: it catches
`G_IO_ERROR_NOT_SUPPORTED` and offers to delete for good instead. If GIO's trash
does not work on macOS, that path already handles it, but check what the person
actually sees.

## The four Linux-only spots

### 1. Finding serial ports

`link_find_ports` in [link.c:114](link.c#L114) globs `/dev/serial/by-id/*`,
`/dev/ttyUSB*` and `/dev/ttyACM*`.

macOS wants `/dev/cu.usbserial-*` and `/dev/cu.usbmodem*`. **Use `cu.` and not
`tty.`**: the `tty.` device waits for carrier detect when it is opened, so
opening one on a three-wire cable hangs. That single letter is the most likely
way to lose an afternoon here.

The `--port` option's placeholder text says `/dev/ttyS0`
([main.c:5335](main.c#L5335)) and should say a `cu.` name.

### 2. Saying which program has the port

`port_users` in [link.c:135](link.c#L135) walks `/proc/*/fd` to name the program
holding the port, so the error can say "The serial port is in use by minicom"
rather than just failing.

macOS has no `/proc`. Either shell out to `lsof -t <port>` and read the names
back, or use `proc_pidinfo` from libproc. Whichever, keep the behaviour: if it
cannot work out who has the port, it must return NULL and let the open fail with
its own message, not invent a name.

### 3. Finding the card helper

`reader_path` in [card.c:307](card.c#L307) reads `/proc/self/exe` to find
`pipline-card` next to the running program.

macOS has `_NSGetExecutablePath` from `<mach-o/dyld.h>`, then `realpath`.

### 4. The card: listing them, and the password

Two parts, both in `card.c`, and this is the only place that needs root.

`card_devices` ([card.c:795](card.c#L795)) reads `/sys/block/*/removable` and
`/sys/block/*/size`, which is what keeps fixed disks and the empty slots of a
multi-slot reader out of the list. macOS has neither. `diskutil list -plist` and
`diskutil info -plist <disk>` give removable and size as a property list, or
IOKit gives the same without shelling out. **Keep both tests.** Dropping the
size test brings back the bug where a reader's empty slots were offered as
cards, and dropping the removable test offers the startup disk.

`start_reader` ([card.c:415](card.c#L415)) runs `pipline-card` through `pkexec`,
which is polkit and does not exist on macOS. The cheap route is
`osascript -e 'do shell script "..." with administrator privileges'`, which shows
a native password box. The proper route is Authorization Services. Either way
the rules that make this safe do not change:

* `pipline-card` stays the only thing that runs as root, links against libc
  alone, opens one path read only, and refuses anything that is not a block
  device.
* An image file never involves root at all.

Two macOS specifics to get right:

* The raw device is `/dev/rdiskN`; `/dev/diskN` is the buffered one. Reads from
  `rdisk` must be block aligned. Every read this program makes already is: the
  first sector, each directory and each 4096 byte allocation block all sit on
  512 byte boundaries. Do not add an unaligned read.
* macOS automounts partitions it recognises, and John's card has a FAT16
  partition as well as the CP/M one, so Finder will mount that. Reading the raw
  device read only should still be allowed; if it is not,
  `diskutil unmountDisk` is the escape, and that belongs in the error message
  rather than being done behind the person's back.

## Installing it

`install.sh` writes a `.desktop` file, which means nothing on macOS. A Mac wants
an `.app` bundle, which is a directory with `Contents/MacOS/pipline`,
`Contents/Info.plist` and an icon, plus the Homebrew libraries either required
at their install paths or copied in. Leave this until the program runs from the
terminal; `./pipline` is enough to find everything else out.

The Breeze scrollbar workaround in `apply_look` is harmless here. It is one CSS
rule for a KDE theme that will not be loaded.

## How to work on it

* **A branch, not `main`.** Half of this is rewriting parts that work on Linux,
  and `main` is what drives the machine on John's bench. Nothing lands on `main`
  until it builds on both.
* Keep `link.c`, `web.c`, `arc.c` and `card.c` free of any reference to the
  window, as they are now. Where something has to differ by platform, put the
  difference behind a function with the same name on both and keep the callers
  unchanged.
* `make check` needs no machine, no network, no card and no reader. It is the
  one thing that tells you the port has not broken the parts that were right.
* John has the RCBus machine and the card reader. He tests on real hardware, and
  he is the only one who can see the window. For anything about layout, spacing
  or wording, ask him to run it and send a picture.
