# Web pages and archives

Reading a page of files on a mirror, and opening an archive into a folder.

## A web page in a panel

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

## Unpacking an archive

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
