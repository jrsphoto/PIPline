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

The line under the buttons says what the machine is doing: at the Boot prompt,
at a CP/M prompt, in the Monitor, running a ROM program, waiting at an ok
prompt, busy, or with its console on the video screen. It works this
out from the console, and it matters, because the Monitor shows the memory bank
and a `>`, so its prompt reads as `8E>` and looks exactly like a CP/M prompt for
user 8 drive E. PIPLine tells them apart by watching the loader say which
program it started, and it will not type CP/M commands into the Monitor.

If you connect to a machine that is already in Forth or a BASIC, there was no
such message to see, so it goes by the `ok` those wait at instead. That is why
the command box and **Type the file in** work in Forth even when PIPLine did not
start it.

You can see each CP/M command in the terminal as PIPLine types it.

* It asks before it replaces a file. The new file goes over under a spare
  name first (`CPMXFER.T00`, or the next free one). The old file is only erased
  once the new one has its proper name, so a failure at any step leaves one
  good copy, and the message says where it is. The drive needs space for both.
* Names that do not fit CP/M are shortened. It shows you the new names first.
* RomWBW gives the console to whichever port asks for it, so it can end up on
  a video card, and then it says `Console on Unit #2`, sometimes over and over,
  and this serial port goes deaf. PIPLine now sees that for what it is, says so
  in the **Machine** line, and asks for the console back by itself the moment
  it needs the machine. The two spaces it sends are the same ones **Move
  console here** sends, and the same ones you would press.
* **Convert text files** changes the line ends in plain text, both ways. It
  does not change programs. Turn it off to get an exact copy.
* The address box takes a web address as well as a folder. Put in
  something like `https://dxforth.mirrors.minimaltype.com/` and the page is
  listed as if it were a folder, so software can go straight from a mirror to
  the machine without being saved on the PC first.
  * It reads the plain index pages that mirrors put up, where every file is an
    ordinary link. A page that builds its list as you look at it has no links
    to find, and it will say so.
  * Only links that lead further into the same folder are shown. That leaves
    out the parent link, the column sorting links an index adds, and anything
    pointing at another site.
  * **Copy to CP/M**, **View** and **Type the file in** all work. Each one
    fetches what it needs into a temporary folder first, and that folder is
    emptied when you close the window.
  * **Delete**, **Rename** and **New folder** are off while a page is showing,
    because nothing on a page can be changed.
  * A page does not say how big its files are, so the Size column is empty
    until something is fetched.
* **Unpack**, in the right-click menu, and a double-click on an archive, open it
  into a folder you choose and then show that folder in the other panel. It
  works on an archive on a page as well as one on this PC: a page one is
  fetched first. Zip, tar, gzip, lzh and the other formats libarchive reads all
  work.
  * `.LBR`, CP/M's own archive, is deliberately left out. There is no standard
    tool for it on Linux, and its members are often squeezed or crunched. Your
    RomWBW ROM disk carries `NULU`, which opens one properly on the machine, so
    copy the `.LBR` across and open it there.
  * A name inside an archive is not trusted. Anything absolute, or with `..` in
    it, is skipped rather than written, so an archive cannot put a file outside
    the folder you picked.
* **Type the file in** sends a text file to Forth or a BASIC the way you would
  type it, one line at a time. Nothing is copied and no drive is used, so it
  works with the Forth and the BASICs in the ROM, where there is no disk to
  load from. It asks first, and the question says where the machine is, so you
  can catch it if the machine is at a CP/M prompt instead.
  * It waits for each line to be dealt with before sending the next. Pasting
    into the terminal instead would lose characters, because the machine has
    almost no room to hold what arrives.
  * Forth answers `ok` to a line it has taken, and then the next goes straight
    out. It says nothing at all in the middle of a `: ... ;` definition, and
    BASIC says nothing when it stores a numbered line, so those wait instead.
    **Wait after each line** in Settings is how long, 250 milliseconds to start
    with. Most lines of a Forth definition pay it, so it is what decides how
    long a file takes. The 250 is sized for a slow machine. On an 18.432 MHz
    Z180, DX-Forth under ZPM3 takes 50 without trouble, so try lowering it. A
    slower CPU needs more: raise it again if lines start arriving damaged.
  * It stops at the first line the machine refuses, and says which line it was
    and what the machine said. It knows the wording of the ROM Forth, Nascom
    BASIC and Tasty BASIC. If yours is something else, put what it says into
    **Refused lines** in Settings, separated by commas. Those are added to what
    PIPLine already knows rather than replacing it. It cannot tell an `ABORT"`
    message, or a program's own output, from ordinary text.
  * Tabs become single spaces, because Forth splits words on spaces only and a
    tab would become part of a word. A tab inside a string is changed with them.
* **View**, **Rename**, **Delete** and **New folder** in the middle work on
  the list you used last. The line above them says which. They are also in
  the right-click menu, with Copy. Right-click on a selected file to keep the
  whole selection; right-click on another file to choose only that one. Delete
  and F2 (rename) work from the keyboard while a list has the keyboard.
* **Delete** sends PC files to the Trash. If the folder has no Trash, as on
  some network drives, it asks again before it deletes them for good. On CP/M
  it uses ERA, and CP/M has no Trash, so it asks first. It cannot erase or
  rename read only files, or anything on the ROM disk.
* **Edit** opens a file in an editor, and so does a double-click on a file on
  this PC. **Settings** can name the program, such as `gedit` or `kate`, with
  the file name put after it. Left empty, the desktop decides, the way it would
  if you opened the file from a file manager.
* Editing a file that is on the machine brings a copy over first. A small
  **Editing** window stays up while you work. Save in your editor as often as
  you like, then press **Send it back**: the file on the machine is replaced and
  the window closes. **Cancel** closes it without sending, and asks first if you
  saved something you never sent. Either way the copy is removed from this PC.
  A send that fails leaves the window up with your changes still there, so you
  can try again. The drive is remembered from when the copy came over, so
  changing the drive chooser part way through cannot send it to the wrong disk.
  A read only file, and anything on the ROM disk, cannot be edited this way,
  for the same reason it cannot be renamed. A copy fetched from a web page is
  thrown away when you close the window, so Edit stays off for a page.
* **View** shows a text file in a window, or a hex dump for a program. A CP/M
  file is read over the serial port to do this, but it is not saved on the PC.

### A CompactFlash card in a reader

Set a panel to **A card in a reader** and it shows the same slices the machine
boots, read straight off the card. A listing that takes seconds over the serial
port comes back at once, and so does a copy.

* Reading a card needs permission, so the desktop asks for your password the
  first time. That is a small program, `pipline-card`, which is the only part of
  PIPLine that ever runs as root. It opens the one card, read only, and can do
  nothing else. One password covers the rest of the session.
* **Reading only.** Nothing can be written to a card, and no part of PIPLine
  opens one for writing. Delete, Rename, New folder and Edit are all switched
  off for a card panel.
* The card chooser lists whatever is in a reader, and **An image file...** opens
  a dump of a card instead, which needs no password at all. The card you used
  last stays in the list, so an image can be picked again without hunting for
  it. **Refresh** looks for a card again after you put one in.
* The slice chooser holds the slices that have a CP/M directory on them, not
  every slice the card has room for. Yours has room for 64 and six are in use.
  These are the same slices the machine letters as drives when it boots. A
  slice cleared with `CLRDIR` but still empty does appear, since it is ready to
  use; one that was never used at all does not.
* The Notes column shows the user area, which the serial port cannot see at all:
  a job over the port runs in whichever user area the machine happens to be in.
  A file copied out of user 3 is named `u3-NAME` on this PC, because two user
  areas can hold the same name and one folder cannot.
* Files come off the card in whole 128-byte blocks, the same as over the serial
  port, so the same file fetched either way is identical. `cpmtools` trims the
  padding off the last block and so gives a slightly shorter file.
* PIPLine works out the card layout itself, from the same rules RomWBW's loader
  uses, so there is nothing to set. A card with a type `2E` partition is the
  newer hd1k with 8 MB slices; one without is the older hd512 with 8.125 MB
  slices counted from the front of the card.
* CP/M stores files in 128-byte blocks, so a program that comes back can be up
  to 127 bytes longer than the original.
* It works in the user area that the prompt is in, normally 0.
* In the terminal, Ctrl+Shift+C copies, Ctrl+Shift+V pastes, and Shift+Page Up
  scrolls back.
* **Type to the machine**, above the terminal, sends one line and waits for the
  machine to come back. It goes wherever the machine is, not only to CP/M, so
  it works at the Boot prompt and in Forth, a BASIC or the Monitor. Up and down
  go back through the lines you typed before, and the button next to the box
  lists them. They are kept between sessions. After a line that worked, the
  CP/M list is read again, in case the line made or erased a file.
  * A line can start a program rather than finish, as `C:XDEMO` does. The
    terminal keeps the keyboard while PIPLine waits, so answer the program
    there and the prompt comes back by itself. After a couple of seconds the
    keyboard moves to the terminal for you and the message says so.
    **Cancel** stops PIPLine waiting; it does not stop the program.
  * It never sends a carriage return to hurry the machine along. PIPLine does
    that for its own commands, where it knows what is listening, but a key
    pushed into a program it did not start could do anything.
* **Boot to** and **Boot** start something else on the machine. PIPLine first
  gets it to the Boot prompt, then types your choice. It asks before it does
  anything, because everything running on the machine stops and the CP/M drive
  letters change. Afterwards it reads the drive letters again.
  * From a CP/M prompt it runs RomWBW's own `REBOOT /W`.
  * From Forth it types `bye`, from either BASIC `BYE`, and in the Monitor `B`.
    All of those ask RomWBW to restart, so the Boot prompt comes back on its
    own. The Monitor's `B` is a cold start, so the whole list of cards prints
    again on the way, and that takes longer.
  * Something the loader did not start, such as DX-Forth run from a drive,
    has no name to look the answer up by. All PIPLine can see is the `ok` it
    waits at, so it tries `bye` and then `BYE`, which is how every Forth and
    BASIC leaves. The wrong one is only an unknown word.
  * It can take more than one step. A Forth started from CP/M leaves to a CP/M
    prompt, not to the loader, so PIPLine looks at where it ended up and
    carries on from there rather than assuming one step was enough.
  * Fuzix it cannot leave, and it says so instead of guessing. Press reset.
* **Set up...**, also in **Config > Boot choices**, is the list behind that
  button. **Ask the machine** goes to the Boot prompt and reads the loader's own
  menu, plus every slice that carries a RomWBW boot record, and adds anything
  new. Name them what you like.
  * A Fuzix slice carries no RomWBW boot record, so the loader cannot see it and
    you add that one by hand. Fuzix also asks `bootdev:` once it starts, so put
    the answer, `hda3`, in the **Then answer with** box.
  * Slices with no label of their own come in with no name. `SLABEL` on the
    machine sets a real label if you want one.
  * **Leave it by typing** says how to come back to the Boot prompt from that
    program. PIPLine already knows the ones in a stock RomWBW, so leave it
    empty for those: `bye` for Forth, `BYE` for either BASIC, `B` in the
    Monitor. Fill it in if your ROM holds something else.
  * **Its prompt looks like a CP/M prompt** is for a monitor. Most show
    something ending in `>`, which reads as a CP/M prompt, and PIPLine would
    then type CP/M commands into it. Tick this and it will not. RomWBW's own
    Monitor is already known about.
  * The loader's `I`, `W` and `X` are left off the button on purpose. `I` moves
    the console to another port and the screen goes dead, `W` writes the
    settings kept in the clock chip, and `X` writes the ROM. You can still type
    any of them in the terminal.
* **File > Save terminal text...** writes everything the terminal still holds,
  scrollback included, to a text file.
* **Keep a log of the terminal** in **Config** writes everything the machine
  sends to `~/.local/state/rcbus/pipline.log` as it arrives, with a line for
  each session. One old log is kept when it passes 4 MB. Useful for a fault
  that happened an hour ago.
* **Config > Settings** sets the text colour, background and text
  size of the left list, the right list, the row the command box sits on, and
  the terminal. The command box row follows the desktop theme until you set it,
  so on a light theme it is a pale strip above the black screen. Give it the
  same colours as the terminal to make the whole pane one piece. With **Fit the terminal text to
  the pane** ticked, the terminal uses the largest text that shows the whole
  screen. Untick it to choose a size. The terminal then fills the pane, like any
  terminal, with as many columns and lines as fit. The size it has now is shown
  at the top right, next to the lines choice. **Defaults** puts everything back.
* **Show tooltips** in the same window turns the notes that come up over
  buttons on and off. That window is also where the terminal log and the editor
  are set.
* The menus have no keyboard shortcuts, because every key goes to the machine.
  WordStar uses Ctrl+Q, for one.

## Other machines

Most of what PIPLine knows comes from RomWBW's own loader, so it is the same on
any RomWBW build: the Boot prompt, the `Loading` line, the menu, the slice list
and the CP/M prompts. The drive letters, the menu and the slice list are read
from the machine rather than assumed.

Three things do differ from one ROM to another, and all three can be set without
rebuilding. How to leave a ROM program, and whether its prompt reads as a CP/M
one, are set per program in **Config > Boot choices**. What a Forth or BASIC
says when it refuses a line is set in **Config > Settings**. The built-in
answers cover a stock RomWBW, so none of this needs touching unless your ROM
holds something unusual.

## What it has been tested on

An RCBus system with an SC722 Z180 CPU card at 18.432 MHz, running RomWBW.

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
| `tests/` | Checks that need no machine and no network: `make check` |

## Credits

Written by John Scherer. Developed with the help of Claude, by Anthropic.

## License

MIT. See `LICENSE`.
