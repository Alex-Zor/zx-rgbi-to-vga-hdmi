# OSD Menu Guide

## Hardware Connections

### Button Wiring

Connect three push buttons between GPIO pins and GND on the **RP2040 Zero**:

| Button | GPIO |
|---|---|
| UP | `GPIO26` |
| DOWN | `GPIO27` |
| SEL | `GPIO28` |

**Notes:**
- All buttons use internal pull-up resistors (active LOW)
- No external pull-up resistors required

## Button Layout

- **UP** — Navigate up / Increase value
- **DOWN** — Navigate down / Decrease value
- **SEL** — Select item / Toggle mode / Enter or exit tuning mode

## Basic Navigation

### Opening & Closing the Menu
- **Open:** Press **UP**, **DOWN**, or **SEL**
- **Close:** Select **EXIT** from the main menu, or wait 10 seconds for auto-timeout

### Quick Video Output Toggle (VGA ↔ DVI/HDMI)
- **Hold SEL for 5+ seconds** while the menu is closed to switch between VGA and DVI/HDMI output (automatically resets to the default resolution for that output).

---

## Menu Structure

### MAIN MENU

```text
OUTPUT SETTINGS      >
CAPTURE SETTINGS     >
IMAGE ADJUST         >
ABOUT                >
SAVE
EXIT
```

The bottom status bar displays the active detected input mode:
`Input: 7M RGBI` | `Input: 3.5M RGBI` | `Input: 14M/2 RGBI` | `Input: 14M MONO`

### OUTPUT SETTINGS

```text
MODE         [resolution]    - Video output resolution (or 576P@50 GENLOCK)
SCANLINES    ON/OFF          - CRT scanlines (VGA DIV3, DIV4, or SCANDOUBLER)
SCANDOUBLER  ON/OFF          - Experimental 576p@50 genlock (VGA only)
BUFFERING    X1/X3           - Single or triple buffering (disabled in SCANDOUBLER)
FRAME BLEND  ON/OFF          - 2-frame blend for Multicolor/Gigascreen (RGBI only)
< BACK TO MAIN
```

**Available Modes:**
- **DVI / HDMI:** `640X480@60`, `720X576@50`
- **VGA:** `640X480@60`, `768X576@60`, `800X600@60`, `1024X768@60 DIV3`, `1024X768@60 DIV4`, `1280X1024@60 DIV3`, `1280X1024@60 DIV4`

*(Press SEL on `MODE` to enter tuning mode `>`, cycle with UP/DOWN, and press SEL again to apply.)*

### CAPTURE SETTINGS

```text
SYNC          COMPOSITE/SEPARATE - Composite CSYNC on SSI or separate HS+VS
512x192 ALLOW/DENY               - At 14 MHz clock: ALLOW = 512x192 Mono, DENY = 14M/2 RGBI
INVERSION     >                  - Per-pin input inversion mask submenu
< BACK TO MAIN
```

### PIN INVERSION MASK

```text
F   (FREQ)      ON/OFF
SSI (HSYNC)     ON/OFF
KSI (VSYNC)     ON/OFF
I   (BRIGHT)    ON/OFF
R   (RED)       ON/OFF
G   (GREEN)     ON/OFF
B   (BLUE)      ON/OFF
< BACK TO CAPTURE
```

Press **SEL** on any signal to toggle input inversion immediately (default: all `OFF`).

### IMAGE ADJUST

```text
H_POS    [value]             - Horizontal position (stored separately for RGBI and 14M MONO)
V_POS    [value]             - Vertical position (stored separately for RGBI and 14M MONO)
DELAY    [0..31]             - Capture sampling phase within the pixel window
RESET TO DEFAULTS            - Restore default shifts and delay
< BACK TO MAIN
```

### ABOUT

Displays firmware version, hardware target (`RP2040 Zero`), repository URL, and `< BACK TO MAIN`.

---

## Saving Settings

Select **SAVE** in the main menu and press **SEL** to write settings (protected by CRC-32) to flash memory. Select **EXIT** to discard unsaved changes.
