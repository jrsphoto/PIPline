# Settings and logs

## The Settings window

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

## Keeping the terminal text

* **File > Save terminal text...** writes everything the terminal still holds,
  scrollback included, to a text file.
* **Keep a log of the terminal** in **Config** writes everything the machine
  sends to `~/.local/state/rcbus/pipline.log` as it arrives, with a line for
  each session. One old log is kept when it passes 4 MB. Useful for a fault
  that happened an hour ago.
