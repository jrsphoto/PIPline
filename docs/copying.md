# Copying files

The two file panels, and everything in the middle column between them. For a
card in a reader see [card.md](card.md), for web pages and archives see
[web-and-archives.md](web-and-archives.md), and for the terminal, the command
box and booting see [the-machine.md](the-machine.md).

## The panels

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

## Copying onto the machine

* It asks before it replaces a file. The new file goes over under a spare
  name first (`CPMXFER.T00`, or the next free one). The old file is only erased
  once the new one has its proper name, so a failure at any step leaves one
  good copy, and the message says where it is. The drive needs space for both.
* Names that do not fit CP/M are shortened. It shows you the new names first.
* **Convert text files** changes the line ends in plain text, both ways. It
  does not change programs. Turn it off to get an exact copy.

## What CP/M does to a file on the way

* CP/M stores files in 128-byte blocks, so a program that comes back can be up
  to 127 bytes longer than the original.
* It works in the user area that the prompt is in, normally 0.

## The buttons in the middle

* **View**, **Rename**, **Delete** and **New folder** in the middle work on
  the list you used last. The line above them says which. They are also in
  the right-click menu, with Copy. Right-click on a selected file to keep the
  whole selection; right-click on another file to choose only that one. Delete
  and F2 (rename) work from the keyboard while a list has the keyboard.
* **Delete** sends PC files to the Trash. If the folder has no Trash, as on
  some network drives, it asks again before it deletes them for good. On CP/M
  it uses ERA, and CP/M has no Trash, so it asks first. It cannot erase or
  rename read only files, or anything on the ROM disk.
* **View** shows a text file in a window, or a hex dump for a program. A CP/M
  file is read over the serial port to do this, but it is not saved on the PC.

## Editing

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
