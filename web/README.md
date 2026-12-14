# Web configuration page

`distr/zx-rgbi-config.html` is a single-file page that configures the board over its USB serial port (Web Serial).
Open it in Chrome or Edge on a desktop computer, press **Connect** and pick the board's COM port.
Changes apply at once; **Save to flash** keeps them after a power cycle.
The page gets no reply while the OSD menu is open.

## Sources

`src/` holds the page sources, `distr/` the built page. Rebuild after editing `src/`:

```
node web/build.mjs
```

## Serial protocol

The firmware accepts one command per line, started with `$` and ended with `\n`, in and out of the serial menu:

| Command | Reply |
|---|---|
| `$get` | settings and status as `key=value` lines |
| `$set <key> <value>` | changes a setting with the same limits as the menu keys |
| `$save` | saves the settings to flash |

Every reply ends with a `$ok` or `$err` line. The keys are listed in `print_serial_command_values()` in `src/serial_menu.c`.
