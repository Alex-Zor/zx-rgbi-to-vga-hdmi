# Web configuration page

`distr/zx-rgbi-config.html` is a single-file page that configures the board over its USB serial port (Web Serial).
Open it in Chrome or Edge on a desktop computer, press **Connect** and pick the board's COM port.
Changes apply at once; **Save to flash** keeps them after a power cycle.
The page gets no reply while the OSD menu is open.
**Screen capture** shows the captured picture as fast as the USB port gives it; meanwhile the board outputs black
(the sync stays) to send faster, and turns the picture back on at **Stop** or 2 s after the last frame.

## Sources

`src/` holds the page sources, `distr/` the built page. Rebuild after editing `src/`:

```
node web/build.mjs
```

## Serial protocol

The firmware accepts one command per line, started with `$` and ended with `\n`:

| Command | Reply |
|---|---|
| `$get` | settings and status as `key=value` lines, and what the page needs to show them (below) |
| `$set <key> <value>` | changes a setting |
| `$save` | saves the settings to flash |
| `$frame [full]` | the next captured picture: the lines changed since the last `$frame` (all with `full`), see `print_serial_frame()` |

Every reply ends with a `$ok` or `$err` line. The keys are listed in `print_serial_command_values()` in `src/serial_menu.c`.

The page keeps no lists of modes: `$get` also gives

| Line | Meaning |
|---|---|
| `<key>.opts=<value>=<name>\|...` | the choices of a list setting that can be chosen now |
| `<key>.range=<min>,<max>,<step>` | the limits of a numeric setting |
| `off=<key>,...` | the settings that have no effect now (shown dimmed) |
| `stat.<name>=<text>` | scandoubler genlock statistics, shown as they come |

The lists are in `src/options.c`, shared with the OSD menu. A new mode there needs no change of the page.
