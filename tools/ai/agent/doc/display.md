# Display

Where printed output comes from and how it is labeled and colored.

Structural labels are colorized in supported terminals — errors red, AI
activity cyan, user input green, and status and notice markers magenta.
The plain terminal renders them as ANSI escapes and the TUI as color
pairs, but both classify from one shared label table, so a label colors
the same on either surface. Set `NO_COLOR` to disable ANSI/ncurses
semantic colors.

Everything the agent prints that comes from outside its own code — streamed
or buffered answers, tool output, endpoint error messages — is display-escaped
rather than written raw: newlines, carriage returns, and tabs pass through,
every other control byte and DEL prints as `\xNN`, and bytes 0x80 and above
pass through as UTF-8. A single raw `ESC ( 0` in an answer leaves the terminal
stuck in the DEC graphics charset, and every later line — from any program —
renders as line drawing until something resets it; escaped, the byte is four
visible characters and cannot reprogram the terminal. The escape is
display-only: the reassembled message, the session log, and tool results keep
the exact raw bytes, so the model sees what the endpoint sent and nothing is
concealed. A tty startup also emits `ESC ( B` and SI once, before the first
byte of output, restoring the ASCII charset a previously run program may have
garbled; a healthy terminal ignores it, and `/refresh` re-applies the same
restore mid-session — with piped or TUI output it reports that there is no
terminal to restore rather than writing control bytes into the pipe.
