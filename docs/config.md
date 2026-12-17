# /sd/config.txt and /sd/wificfg.txt

What this machine is called, and what network it belongs to. Read once at boot,
by the filesystem server, as soon as the card is up and before `/sd/startup`
runs.

    # /sd/config.txt -- what this machine is
    hostname = jamboree
    timezone = CET-1CEST,M3.5.0,M10.5.0/3

    # /sd/wificfg.txt -- what network it joins
    ssid     = the-network
    password = ...

**Two files, because one of them is a secret.** The network's name and password
were in config.txt and are still read from there, so a card written before this
split keeps working. `wificfg.txt` is read afterwards and wins. What the split
buys is that the file holding the password can be handled as one thing -- taken
out, replaced, put back -- while the settings nobody needs to hide stay in a
file that can be read, copied and shown.

Both are refused to processes all the same, because either may hold the
password. A card with the credentials in both files says so at boot, by naming
the one it used.

**With a key file, wificfg.txt is not needed at all.** A board whose store
holds the network's password under `wifi.<ssid>` and opens at boot from
`/sd/unlock.key` joins by itself: the store opens before `/sd/startup`, and
`wifi auto` scans and picks the network it has a key for. The password is then
nowhere on the card in clear text. Tried on the Fruit Jam with wificfg.txt
taken off the card: "the scan found 10", joined, and an address. See
[keys.md](keys.md#opening-at-boot-the-key-file).

The file is protected by its NAME. Renamed on a computer -- `oldwificfg.txt`
-- it is an ordinary file again and `cat` shows the password. Take it off the
card rather than renaming it there.

Everything else -- `hostname`, `timezone`, `usb_address` -- stays in
config.txt, and the split changed nothing about any of it. The same parser
reads both files, so it does not actually police which setting goes where;
what the files mean is a convention, and the one rule the code has is that the
second file wins. Putting a hostname in wificfg.txt would work and would be a
way to confuse yourself later.

Keys are case-insensitive and a value runs to the end of the line with the
spaces either side trimmed.

A `#` starts a comment when it begins the line or follows a blank, and not when
it sits in the middle of a word -- so `password = se#cret` keeps its hash and
`ssid = home # the one downstairs` still ends at it. That distinction is not
pedantry: any `#` used to end the line, so a password containing one was
silently cut short and the only symptom was a network that would not join.
A password may now hold `#` anywhere except directly after a space, which is
the whole of what is left of the trade. No file, or no card, and nothing
is lost: the machine is called `ubiqos`, as it always has been.

A hostname is also an mDNS label, so it may hold letters, digits and hyphens
and nothing else, and may not begin or end with one. Anything else is said out
loud and ignored rather than announced and refused later by the responder.

## The time zone

    timezone = CET-1CEST,M3.5.0,M10.5.0/3

The clock comes from the network in UTC (`ntp:` in the log), and this says how
far the board is from it. Two forms:

- **A TZ rule, with summer time.** The POSIX form Linux, ESP-IDF and Zephyr
  take: the standard time's name and offset, the summer time's name, and when
  each starts. The board works out each year's two dates from the rule and
  changes its clock by itself, at the hour the rule names. The line above is
  Sweden, and most of Europe: summer time from the last Sunday of March
  (`M3.5.0`) at two in the morning, to the last Sunday of October (`M10.5.0`)
  at three.
- **A bare offset, without it:** `timezone = +2`, `-3:30` or `0`, hours east of
  UTC. That is the offset that is true today, and somebody has to change it
  twice a year, as the boards' `+2` needed changing on 25 Oct 2026.

**A TZ rule's offset counts hours west of UTC**, as POSIX's always has: CET is
an hour east, and is written `CET-1`. The bare offset counts east. The two read
the same sign the other way round, and the first character tells them apart:
a rule starts with its name.

Some more, from the zones' own rules:

| Where | timezone |
|---|---|
| Sweden, most of Europe | `CET-1CEST,M3.5.0,M10.5.0/3` |
| Finland, the Baltics | `EET-2EEST,M3.5.0/3,M10.5.0/4` |
| UK, Ireland, Portugal | `GMT0BST,M3.5.0/1,M10.5.0` |
| US Eastern | `EST5EDT,M3.2.0,M11.1.0` |
| US Pacific | `PST8PDT,M3.2.0,M11.1.0` |
| Sydney | `AEST-10AEDT,M10.1.0,M4.1.0/3` |
| India, no summer time | `IST-5:30` |
| UTC | `0` or `UTC0` |

A rule must name its dates: one with a summer time and no dates (`CET-1CEST`)
is refused, since POSIX leaves those dates to the implementation and that would
mean guessing. Only the `Mm.w.d` form of date is taken -- day `d` (0 is Sunday)
of week `w` (5 is the last) of month `m` -- not the Julian-day ones. Anything
refused is said at boot, and the clock keeps the zone it had: the one kept in
flash, if any, else UTC. `config set timezone` refuses it before it is kept.
The log's `ntp:` line names
the zone in force, `CET` or `CEST`. The rules were checked against macOS's own
time zone files for every half hour from 2025 to 2030 for the zones above, and
New Zealand, Tokyo and São Paulo besides.

## The USB cable's address

    usb_address = 192.168.7.1

The board's address on the network over its USB cable, and the default when
the file does not say. The computer at the other end is offered the next
address up by the board's own DHCP server, on a /24 -- 192.168.7.2 here -- with
no router and no DNS server, so it never tries to reach the internet through
the board. The name still works: `hostname.local` answers on the cable as on
the WiFi.

Choose one that is not on any network the computer already has. The last
number must be 1 to 253, to leave room for the computer's; loopback, multicast
and 169.254 are refused, with a line saying so, and the default kept.

It was 169.254, from AutoIP, until 18 Sep 2026. On a computer with more than
one network that address range is routed out of one of the others, and the
board could not be reached on its own cable -- see `kernel/lwipdhcpd.c`.

A board without a card gives each board its own default in its header -- the
Challenger+ is 192.168.8.1 -- and can keep another in flash, below.

## The WiFi keepalive

    wifi_keepalive = 10

Seconds between the ARP requests the board sends its router while the WiFi
has an address, so that the link is never idle; 10 when the file does not say,
and 0 turns it off. Anything else than 0 to 3600 is refused with a line saying
so.

It is there because a TP-Link Deco mesh threw an idle Fruit Jam off with
reason 34, "too many frames unacknowledged", every one to five hours, at
-42 dBm. With power save already off, traffic was what made the difference: a
ping every ten seconds from another machine stopped the kicks for as long as
it ran. See `keep_alive` in `kernel/ehnet.c`.

Only on boards whose WiFi is ESP-Hosted, which is the Fruit Jam's; the setting
is read everywhere and does nothing elsewhere.

## Without a card: settings kept in flash

A board with no card -- the Challenger+, the NUCLEO boards -- keeps the part of
config.txt that is nobody's secret in a flash sector of its own, set from the
console:

    ubiqos:/> config set hostname bridge
    kept: hostname = bridge -- it takes effect at the next start
    ubiqos:/> config set usb_address 10.0.9.1
    kept: usb_address = 10.0.9.1 -- it takes effect at the next start
    ubiqos:/> config
    hostname     challenger
    usb address  192.168.8.1
    kept in flash:
      hostname = bridge
      usb_address = 10.0.9.1
    ubiqos:/> config unset hostname
    forgotten: hostname -- the default returns at the next start

- **hostname, usb_address and timezone**, checked as config.txt's are:
  `config set` refuses what the next start would refuse. On the STM32H5 boards
  usb_address is not among them; they have no network on the USB cable.
- **At the next start, not now.** mDNS has announced the name, and the address
  is what the computer at the other end of the cable was given. `reboot`.
- **A card still wins.** The flash is read first and config.txt after it, so a
  board that has both takes the card's word: a Fruit Jam with `fjtest` in flash
  and `hostname = fruit-jam` on its card is fruit-jam.
- **No network and no password.** The password belongs in the key store, sealed:
  `key set wifi.<ssid>`. The sector is plain text that anybody with a probe
  can read.
- **Where:** the one sector after the key store (`UBIQOS_FLASH_CONFIG_BASE` in
  kernel/flashmod.h), clear of everything a UF2 writes, so a new system leaves
  the settings as they were. One copy, with a checksum: power lost during a
  write loses the settings and the board starts on its defaults.

## When it is read, and why that is the whole of it

The filesystem server reads it as soon as the card is up and before
`/sd/startup` runs, and lwIP does not start until it has. That ordering is not
tidiness: mDNS announces a name ONCE and cannot unsay it, so a stack that comes
up before the card has been read answers to the wrong name for ever.

The flag that says the card has been looked at is set AFTER the reading, not
before. It was before -- so that an early return still counted as having
tried -- and reading the card takes milliseconds during which the USB task ran,
saw the flag, and started lwIP with a hostname nobody had read yet. The log
showed `answering to ubiqos.local` three lines above `config: hostname
jamboree`. It was right the first time it was tested, which is how a race that
usually wins survives.

## The password

`wifi connect <ssid>` has always taken the password from the keyboard: never
echoed, never an argument, never over the serial port. (Since the ESP32-C6 runs
ESP-Hosted, `wifi` is a front for `ehrpc`, which asks.) A file could undo all of that in
one `cat`, so it does not:

* the kernel reads both files itself, through the FAT library, and hands the
  bytes to nothing;
* the password can live in the key store instead, under `wifi.<network name>`,
  and then it is not on the card at all -- see [keys.md](keys.md). It is sealed
  there, so it is for a board somebody unlocks, not for one that must join by
  itself at boot;
* the filesystem server refuses to open or read those two paths for any
  process. `cat` says "this one is not readable" -- a refusal has an answer of
  its own, `UBIQOS_FS_REFUSED`, precisely so it is not confused with a missing
  file. Both paths, not just the old one: a rule that covered only config.txt
  would have made the new file the hole;
* writing is still allowed, so an editor can replace it, and so is `rm`;
* the board joins the network named there by itself at boot. The kernel hands
  the password to the WiFi driver, which does the joining, so no process ever
  sees it. If the network is not there yet -- after a power cut the board is up
  long before the access points -- the driver goes on trying, once a minute in
  the end, until it is.

`usbdisk` is the hole that remains, and it is left open deliberately: it hands
the whole card to a host as a block device, which is what it is for, and
anybody who can type that command can put the card in a reader anyway.

## What is asked for, and where

If the file names a network but no password, or there is no card at all,
`wifi connect <ssid>` joins by hand and asks for the password. **It asks
wherever it is run -- and that is the whole of the answer to "what about a
build with no video".** Nothing typed is kept: without the file, the next boot
asks again.

Asking at boot would need a console, and a build without video has no keyboard
of its own; a boot that stops to ask a question nobody can answer is worse than
one that says what it does not know. So boot never asks. It reads the card,
says what it found -- 

    config: hostname jamboree, a network but no password

-- and leaves it there. `wifi connect` in `/sd/startup` is not the way to fill
the gap either: that shell's standard input is the script, so a prompt would
read the next line of the file. Put both settings in wificfg.txt for a machine
that should connect by itself, and type `wifi connect <ssid>` at whatever
console you have for a machine that should not.
