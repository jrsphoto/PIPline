# PIPLine

<img src="pipline.png" width="200" alt="PIPLine icon">

A Linux program that copies files to and from a CP/M machine running
[RomWBW](https://github.com/wwarthen/RomWBW), over the serial console. Two file
panels sit above the machine's console, and each one shows whatever you point
it at: a folder on this PC, a web page listing, a drive on the machine, or a
CompactFlash card in a PC reader.

Nothing has to be installed on the CP/M machine. PIPLine uses the tools that are
already on the RomWBW ROM disk.

It is written in C, with GTK 4 for the window, VTE for the terminal, libsoup for
reading a web page and libarchive for opening a zip.

## What you need

* Linux with GTK 4.14 or newer, VTE for GTK 4, libsoup 3, libarchive, and a C
  compiler
* A RomWBW machine with its console on a serial port, at 115200 baud
* To read a CompactFlash card: a card reader, and polkit, which is what puts up
  the password box. Every ordinary desktop already has it. Nothing else needs
  it, so the rest of the program works without it.

On Arch:

    sudo pacman -S --needed base-devel gtk4 vte4 libsoup3 libarchive

On Debian or Ubuntu:

    sudo apt install build-essential libgtk-4-dev libvte-2.91-gtk4-dev \
        libsoup-3.0-dev libarchive-dev

## Build it and start it

    make
    ./pipline

To build it and put it in your apps menu:

    ./install.sh

It lists USB serial adapters. For any other serial port, name it:

    ./pipline --port /dev/ttyS0

It does not open the port when it starts. Choose the port and press **Connect**,
so that starting the program never takes the port away from something else.

Close any other terminal program first. Only one program can use the serial
port. If the port will not open, your user probably needs to be in the `uucp`
group (Arch) or the `dialout` group (Debian, Ubuntu).

## Use it

Each panel has a **Showing** chooser at the left of its bar, and the rest of the
bar follows it: an address box, up one and Browse for a folder or a page, the
drive list and Refresh for the machine, or the card and slice choosers for a
card in a reader. The columns follow too, since a drive and a card have notes
and an exact byte count while a folder has a date and a rounded size.

The two copy buttons go left to right and right to left, and each one says where
the files would land, so the direction is never a guess. Every useful pairing
works: a folder, a page or a card onto a drive, a drive or a card into a folder,
a page into a folder, and a folder into a folder. Nothing can be put onto a web
page or onto a card, and a drive to a drive is not written, since it would mean
bringing every file over and sending it straight back.

1. Get the machine to a CP/M prompt in the terminal. If the console is on a
   video card, go to the RomWBW `Boot` prompt and press **Move console here**.
   Then start CP/M.
2. Set a panel to **The machine**, press **Refresh** and choose the drive.
3. Select files and press the copy button pointing the way you want. Hold Ctrl
   or Shift to select more than one.

You can see each CP/M command in the terminal as PIPLine types it.

## The rest of the guide

| | |
|---|---|
| [docs/copying.md](docs/copying.md) | The panels, copying, View, Edit, Delete and Rename |
| [docs/card.md](docs/card.md) | A CompactFlash card in a PC reader |
| [docs/web-and-archives.md](docs/web-and-archives.md) | Reading a page of files on a mirror, and opening an archive |
| [docs/the-machine.md](docs/the-machine.md) | The terminal, typing at the machine, and booting something else |
| [docs/settings.md](docs/settings.md) | Colours, text size, tooltips and the terminal log |

For how the program is built and how to work on it, see
[CLAUDE.md](CLAUDE.md), [MACHINE.md](MACHINE.md) for what the CP/M machine does
and how that was established, and [PORTING.md](PORTING.md) for what a Mac build
would have to change.

## What it has been tested on

An RCBus system with an SC722 Z180 CPU card at 18.432 MHz, running RomWBW, with
its console on a serial port.

Card reading has been checked against a RomWBW hd1k card in a USB reader and
against an image of one, and the files it hands back were compared byte for byte
with `cpmcp` from cpmtools across four slices and three user areas.

## How it works

It types `ASSIGN` to find the drive letters, `STAT` to list files, and `XM` to
copy with XMODEM. The drive letters change with the slice that was started, so
it reads them again each time the terminal has been used. To change what the
machine is running it uses `REBOOT /W`, then the loader's own `H` and `S` to
find out what can be started. All of those are RomWBW's own tools.

| File | What it is |
|---|---|
| `main.c` | The window |
| `link.c` | CP/M commands and XMODEM |
| `web.c` | Reading a web page listing, and fetching a file |
| `arc.c` | Opening an archive into a folder |
| `card.c` | Reading a CompactFlash card in a PC reader |
| `pipline-card.c` | The small program that reads the card as root, and does nothing else |
| `tests/` | Checks that need no machine, no network and no card: `make check` |
| `docs/` | The rest of this guide |

## Credits

Written by John Scherer. Developed with the help of Claude, by Anthropic.

## License

MIT. See `LICENSE`.
