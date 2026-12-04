# USB Killer

![USB Killer logo](logo.png)

HID stack stress tool for the Cardputer-ADV Flipper port. Three engines:

1. **Storm** — floods valid keyboard, consumer-control and mouse reports at the
   interrupt endpoint rate. Random modifiers, reserved keycodes, every 16-bit
   consumer usage, extreme mouse deltas, button mashing. Linux profiles also
   send the `Alt+SysRq+C` chord where `kernel.sysrq` permits it.
2. **Fuzz** — installs a caller-supplied HID report descriptor through the
   `usb_hid_fuzz` interface, waits for enumeration, then writes raw report
   payloads that do not have to match the descriptor. Descriptors include
   inverted logical ranges, zero-sized fields, overflowing report counts,
   unbalanced collections, zero-length items and truncated long items.
3. **Command** — one-shot keystroke payload. `Windows cmd` opens cmd through
   Win+R and types a PowerShell `-EncodedCommand` blob that enables
   SeShutdownPrivilege and raises `NtRaiseHardError(0xC0000022, …, 6)`, which
   bugchecks Windows from a standard user token. No admin, no UAC prompt.

Combo alternates storm and fuzz. The device stays within USB spec at the
electrical level: this is descriptor and report fuzzing plus keystroke payloads,
not VBUS overvoltage. Storm and fuzz panics depend on a bug in the host's HID
stack; the command path is the known unprivileged hard-error bugcheck.

## Controls

- Up/Down — select a built-in profile or the `Load script...` entry
- OK — start / stop, or open the script browser on the load entry
- Hold OK — load a `.usk` script from `/ext/apps_data/usb_killer`
- Back — stop and exit

## Script format

One command per line. `#` starts a comment. Unknown commands and out-of-range
values abort the load with the line number.

```
name Windows        # 1..23 characters, quotes optional
mode combo          # storm | fuzz | combo | command
duration 180        # seconds, 0 = until stopped
burst 1024          # reports per burst, 1..2048
delay 0             # ms between bursts, 0..1000
cycles 0            # 0 = until stopped, else 1..1000 phases
descstart 0         # first descriptor index, 0..255
sysrq 0             # 1 = send Alt+SysRq+C during storm bursts
```

## Descriptor set

| Index | Shape |
|---|---|
| 0 | vendor baseline, 16-byte input report |
| 1 | 128 nested Push / 128 Pop |
| 2 | report count 255 × 32-bit fields |
| 3 | zero report size, count 255 |
| 4 | logical minimum above logical maximum |
| 5 | usage range 0x0000..0xFFFF |
| 6 | truncated mid-collection |
| 7 | zero-length items |
| 8 | long item claiming 255 bytes, data absent |
| 9 | report ID 0 mixed with report ID 1 |
| 10 | 128 nested collections |
| 11 | delimiter misuse |
| 12 | usage page 0xFFFF, 32-bit logical max |
| 13 | report count 255 × 8-bit fields |

## Firmware hooks

`components/furi_hal/furi_hal_usb_hid_tinyusb.c` gains a third HID mode next to
the stock keyboard and U2F configurations:

- `furi_hal_usb_hid_fuzz_descriptor_set()` registers a descriptor while USB is
  detached
- `usb_hid_fuzz` selects the configuration; TinyUSB is reinstalled with
  `wDescriptorLength` patched to the registered descriptor
- `furi_hal_usb_hid_fuzz_send()` writes raw reports on report ID 0 or any other
  ID

The stock `usb_hid` interface is left untouched; fuzz mode is only active while
the app holds it and is restored to the previous interface on exit.

## Build

```
idf.py -B build_cardputer_adv \
  -DFLIPPER_BOARD=m5stack_cardputer_adv \
  -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.m5stack_cardputer_adv" \
  reconfigure build
```
