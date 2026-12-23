# How PIPLine talks to the machine

Reference for `link.c`. `CLAUDE.md` is the guide to working on the program;
this is the detail behind the one part of it that cannot be guessed at.

Everything here was taken from RomWBW's own source, not from general knowledge
about CP/M. John's build is checked out at
`/home/john/Documents/Retrocomputers/RCBus/My System/RomWBW`, version
3.7.0-dev.24, the one actually in the machine. His notes on the hardware and
its traps are in `../My System/BUILD_NOTES.md` and `../My System/CLAUDE.md`.
Check there before changing any pattern in this file.

## The shape of it

There is no agent or protocol on the CP/M side. PIPLine types at the console and
reads what comes back. Everything below follows from that.

* `link_open` sets the port to 115200 8N1 raw, `flock` plus `TIOCEXCL` so no
  other program can share it.
* `type_text` sends one character at a time and waits up to 50 ms for its echo.
  `enter` then sends Ctrl-K first if ZPM3 has auto-completed the rest of the
  line, clears the saved tail, and sends CR.
* `screen_tail` replays backspace, CR and LF over the last bytes received to
  work out what the screen actually shows. `link_ends_in_prompt` matches the
  prompt shapes of CP/M 2.2, CP/M 3 and ZPM3 (`A>`, `A0>`, `A0:NAME>`,
  `01:42 A0:SYSTEM>`).
* `need_prompt` refuses to act if a program is running or the machine is at the
  RomWBW `Boot` prompt. `wait_prompt` collects output until the prompt returns,
  and sends one extra CR if the machine goes quiet (some commands hold their
  output until another key arrives).
* `command()` wraps the two and turns `Bdos Err` or `CP/M Error` into a GError.
* Drive letters are read with `ASSIGN`, run from `C:` and then `B:` because the
  ROM disk letter moves depending on what was booted. The ROM disk is identified
  as device `MD1`. Letters are marked stale by `link_touched` after anything the
  user types, and re-read before the next job.
* Files are listed with `STAT d:*.*` and parsed by `link_parse_files`.
* Transfers run RomWBW's own `XM` with XMODEM-CRC. Sending uses
  `XM R d:NAME`, receiving uses `XM S`.

## Knowing where the machine is

`link_classify` turns the screen plus the last ROM application the loader
announced into a `Where`. The ROM application matters: the Monitor prints the
memory bank then `>`, so `8E>` is also a valid CP/M prompt for user 8 drive E.
`watch_text` scans everything arriving for the loader's own `Loading <name>`,
`Booting Disk Unit`, `Restarting System` and `Boot [H=Help]:` messages, which
all come from `Source/HBIOS/romldr.asm`, so they hold for any RomWBW build.

`AWAY_PROMPT` is tested before everything else, because nothing else on the
screen means anything while the console belongs to another port. RomWBW's
`conpoll` hands the console to whichever port sends two spaces in a row, so on
a machine with a video card it can land there and repeat `Console on Unit #2`
many times while this port goes deaf. `take_console` sends the two spaces back,
and `need_prompt`, `link_run`, `link_type_file` and `link_to_boot` all call it
first. Sending them is safe at a prompt that is already ours: they are only
whitespace, and they are the same two the person would press.

When no `Loading` was seen, `OK_PROMPT` is the fallback: Forth and both BASICs
wait at an `ok`, and nothing else in the ROM does. This was checked rather than
assumed. The RomWBW Monitor shows the bank and `>`, the Hardware Monitor only
prints "Not Implemented", and the Small Computer Monitor on chip U2 uses `*`.
About a dozen drivers carry an `"OK$"` status string, but they print it on the
end of a line, as in `IDE0: ... OK`, so matching the whole line keeps them out.
All of those cases are in `tests/test_link.c`.

Without the fallback, connecting to a machine already in Forth left it reading
as `WHERE_BUSY`, and both `link_run` and `link_type_file` refuse that, so the
command box and Type the file in did nothing in exactly the place they were
written for.

The one case still unresolved is connecting while the machine is already in the
Monitor: no `Loading Monitor` was seen, so `8E>` reads as CP/M. Documented in
`need_prompt`, harmless in practice, and pinned by a test.

`need_prompt` refuses on every `Where` that is not a CP/M prompt, each with its
own message. That is the guard that stops CP/M commands going into the Monitor.

## Starting something else

`link_to_boot` walks to the Boot prompt, taking one step a turn and looking
again, up to five times. One step is not enough: a Forth or BASIC started from
CP/M leaves to a **CP/M prompt**, and only then can `REBOOT` run. `step_out`
therefore counts either the Boot prompt or a CP/M prompt as progress.

When `link_app` is NULL there is nothing to look the answer up by, which is the
case for anything the loader did not start. All that is known is the `ok`, so
`bye` then `BYE` are tried; the wrong one is an unknown word and nothing worse.
A bare CR goes first, because a cancelled job can leave half a line typed and
`bye` stuck on the end of it is not a word.

The routes:

| Where | Types | Restart |
|---|---|---|
| `WHERE_CPM` | `REBOOT /W` (RomWBW tool, ROM disk at 256KB and up) | warm |
| `WHERE_MONITOR` | `B` | **cold**, so the device list reprints |
| `WHERE_APP`, Forth | `bye` | warm |
| `WHERE_APP`, either BASIC | `BYE` | warm |

`link_leave_default` holds that table. Forth's word is lowercase in the dictionary
and CamelForth compares names byte for byte, so `BYE` in capitals is not found;
this was checked against the word in the built ROM, not only the source. For
any other ROM application, and for `WHERE_BOOTDEV`, it fails with a message
telling the user to reach the Boot prompt by hand rather than guessing a key.

It then waits for the Boot prompt, sending two spaces part way through in case
the console landed on a video card. `link_boot_help` types `H` and
`link_boot_slices` types `S`; both return to the Boot prompt by themselves,
because the loader presets its stack with `prompt` as the return address.

`link_parse_boot_help` only accepts a menu line whose key stands alone, which
drops `I <u> [<b>]` and `V [<v>]`. `no_button` then withholds the rest that
must not be automated:

| Key | Why |
|---|---|
| `I` | moves the console to another port; the screen goes dead until a reset |
| `W` | RomWBW Configure writes the settings kept in the clock chip |
| `X` | the flash updater writes the ROM |
| `N` | network boot waits for a server that may not be there |
| `R`, `D`, `S` | print and come straight back; they start nothing |

Slice Inventory reports only slices carrying a RomWBW boot record, and reports
no useful name unless `SLABEL` has been run. A Fuzix slice has no such record,
so it cannot be discovered at all. That is why the list of boot targets lives
in the settings and is editable, rather than being read fresh each time, and
why a `BootItem` carries an `answer` typed after the boot for Fuzix's
`bootdev:`.

## The serial pacing constant

The Z180 console has almost no input buffer. `BURST` is 16 bytes with a 2 ms gap
(`gaps_us`), measured on an 18.432 MHz SC722. 32 bytes at 2 ms loses characters.
Do not raise it without measuring on real hardware.

## Replacing a file

`XM` refuses a name that already exists, so `link_send` copies to a spare
`CPMXFER.Tnn` name, renames the old file aside, renames the new one into place,
then erases the old one. Every step is ordered so that a failure leaves one good
copy and the error message says where it is. Keep that ordering if you touch it.

## Known CP/M quirks already handled

* ZPM3 has `ERASE` not `ERA`, and `REN` syntax differs. `either_command` tries
  one, detects the `ERA?` unknown-command reply, then tries the other.
* CP/M stores files in 128 byte records, so a file that comes back can be up to
  127 bytes longer than the original.
* Jobs run in the current user area, whatever the prompt shows.
* The ROM disk is read only; `drive_is_rom` guards erase and rename.
* The machine sends the PC character set, VTE wants UTF-8; `terminal_show`
  converts.

## Typing one line

`link_run` sends a line wherever the machine currently is. It refuses on
`WHERE_BUSY` and `WHERE_UNKNOWN`, and always marks the drive letters stale,
since `ASSIGN` is one of the things a user may well type. It reports through
`came_back` whether a prompt returned.

Two things set it apart from `command()`:

* **It never sends a nudge carriage return.** `wait_prompt` does, because it
  knows what is listening. A typed line may have started anything, so a key
  pushed into it could do something unwanted.
* **It passes the user's keys through while it waits**, via the `LinkKeys`
  callback the worker sets at `link_open`. Without that, a line like `C:XDEMO`
  leaves the user with no way to answer the program it started, because
  `type_bytes` drops keys while `app.busy`. `app.take_keys` is the exception
  that lets them through for this one kind of job, and must stay off for
  transfers, where injecting bytes would corrupt the XMODEM stream.

`came_back` is decided by: the machine answered, then went quiet for 0.4 s, and
`link_where` is not `WHERE_BUSY`. `WHERE_BUSY` is precisely "the last line is
not something you can type at", which is what launching a program leaves
behind. Requiring that it answered first avoids a false positive from the empty
screen tail that `enter()` leaves. `RUN_QUIET` is the backstop and is set well
above the slowest command worth waiting for, which is `STAT` on a CompactFlash
slice at about 15 seconds.

Nothing here is unit tested: it needs a live `Link`, and the parsing it leans on
is covered by the `link_classify` cases.

## Typing a file in

`link_type_file` types a text file line by line for Forth and the BASICs, where
there is no file to copy. `type_line` sends one line through `type_text`, which
already waits for each character's echo, then waits for the interpreter.

Deciding when the interpreter is ready is the whole difficulty. Forth prints
`ok ` after a line it interpreted, which is the quickest and surest sign, so
that is preferred; but it prints nothing in the middle of a colon definition
spread over several lines, and BASIC prints nothing when it stores a numbered
line. `LINE_QUIET` seconds of silence is the fallback. A Forth word that
computes silently for longer than that and then prints will have the next line
typed into it and lose characters.

`link_line_wrong` holds the error wordings, each taken from the relevant source
file and named in a comment. The rules differ by interpreter and cannot be one
list: Nascom BASIC prints its error **and then** `Ok`, so a named error has to
win outright, while a bare word ending in `?` is only an error when no `ok`
follows, since Forth's `ABORT` never prints one. A program printing something
like `Ready?` on its own line is still a false positive; that is a known limit,
not a bug to chase.
