# A CompactFlash card in a reader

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
  every slice the card has room for. A 512 MB CP/M partition has room for 64,
  and a card in use may well have six of them.
  These are the same slices the machine letters as drives when it boots. A
  slice cleared with `CLRDIR` but still empty does appear, since it is ready to
  use; one that was never used at all does not.
* The Notes column shows the user area, which the serial port cannot see at all:
  a job over the port runs in whichever user area the machine happens to be in.
  A file copied out of user 3 is named `u3-NAME` on this PC, because two user
  areas can hold the same name and one folder cannot.
* Files come off the card in whole 128-byte records, the same as over the serial
  port, so the same file fetched either way is identical. CP/M stores no byte
  length, so the padding at the end of the last record cannot be told from data.
  `cpmtools` trims the trailing zeros off it and so gives a slightly shorter
  file.
* PIPLine works out the card layout itself, from the same rules RomWBW's loader
  uses, so there is nothing to set. A card with a type `2E` partition is the
  newer hd1k with 8 MB slices; one without is the older hd512 with 8.125 MB
  slices counted from the front of the card.

## What it does not do

Writing. Nothing in PIPLine opens a card for writing, and the program that reads
it as root has no write in it either. To put files onto a slice, copy them over
the serial port to the machine, which is what the rest of the program is for.
