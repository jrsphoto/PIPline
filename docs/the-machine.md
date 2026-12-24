# Talking to the machine

What PIPLine knows about where the machine is, the terminal, typing at it, and
starting something else on it.

## Where the machine is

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

* RomWBW gives the console to whichever port asks for it, so it can end up on
  a video card, and then it says `Console on Unit #2`, sometimes over and over,
  and this serial port goes deaf. PIPLine now sees that for what it is, says so
  in the **Machine** line, and asks for the console back by itself the moment
  it needs the machine. The two spaces it sends are the same ones **Move
  console here** sends, and the same ones you would press.

## The terminal and the command box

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

## Typing a file in, for Forth and the BASICs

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

## Starting something else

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

## Machines that are not this one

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
