# OpenCreator Jukebox (oc-jukebox)

Plays melodies with the X/Y motors, and a bass line with the bed (Z motor), of the **Flashforge Creator 5 / 5 Pro** running OpenCreator.
Native C daemon with a web page on port **8794** (Italian / English). No extra packages.

> **Disclaimer**
>
> This plugin is provided "as is", without warranty of any kind, express or implied. Whoever installs or uses it does so entirely at
> their own risk and under their own full responsibility. To the maximum extent permitted by law, the author accepts no
> liability of any kind for any damage, loss or injury, direct or indirect, to the printer, to prints, to property, to data or
> to people, arising from installing it, using it or not being able to use it. By installing it you accept these terms.

Included, all traditional or public-domain tunes: Jingle Bells, Tu scendi dalle stelle, Astro del ciel (Silent Night),
We Wish You a Merry Christmas, Deck the Halls, Joy to the World.

## Printer or SBC?

| Where | Plugin |
|---|---|
| **Creator 5** (this one, native C) | `oc-plugin install https://github.com/pappicio/oc-jukebox` |
| **SBC** (Python, nothing runs on the printer) | `oc-plugin install https://github.com/pappicio/oc-tunneled-jukebox` |

Only one of the two is installed. If an SBC is found this installer asks where, and with 256 MB of memory it proposes the SBC. Both work
in SoC and in tunneled mode. To move it there: install the other one on the SBC (it copies songs and settings, then stops),
`oc-plugin remove oc-jukebox` here, and install the other one again.

## Build

    make clean && make CROSS_COMPILE=/path/to/mips-xburst2-linux-gnu-

The binary goes to `bin/oc-jukebox` (static). It must be there before installing.

## Install

    oc-plugin install /usr/data/oc-jukebox-src      # local folder, or the git URL

Then open `http://<printer>:8794`.

## What it does when you press Play

1. checks that the printer is not printing or busy
2. `G28`, then lowers the bed by 50 mm and moves to the center of the window
3. plays: each note is one straight move, consecutive notes turn by 90 degrees (squares), always inside
   X 50-220, Y 45-205 (Settings; X can never pass 245, because the tool docks are approached from X250).
   The bed plays the bass in the same moves, going up and down by a few mm, always between its lowered position and 30 mm below it
4. at the end restores acceleration, minimum cruise ratio and the G-code state, and turns the motors off (Settings)

The pitch comes from the speed: `mm/s = Hz * rotation_distance / full_steps_per_rotation`, read from the live Klipper
config. If a song would need more than the maximum speed it is played an octave lower.

It stops by itself if a print starts, the motors are turned off or something else moves the head.
Stop takes about 2-3 seconds: the moves already queued in Klipper are finished. For an emergency use the emergency stop.

**Movement** can be X and Y (squares), only X or only Y. The notes are the same: on CoreXY both motors turn in every case.

**Volume: Loud** sets the current bandwidth of the X, Y and Z motor drivers to 50% while playing
(`MCLIB_SET_BANDWIDTH`, always at a standstill), which makes the steps easier to hear, and puts the configured value
back at the end, after Stop, on errors, and at the next start if the daemon was killed. Printers without that command
play at normal volume.

## Songs

RTTTL text, one song per line: `Name:d=4,o=5,b=120:c,8d,e.,p,2c6`. An optional fourth part is the bass for the bed:
`Name:d=4,o=5,b=120:c,e,g,c6:2c,2g` (same default length, octave 4 when not written; C4-B4 sounds best).
Bass can be turned off, or moved by an octave, at the top of the page. Import, edit, export and delete them from the page.
All songs and settings live outside the plugin, in `/usr/data/opencreator/oc-jukebox-data/` (`songs/*.rtttl`,
`settings.conf`), and survive updates and uninstall. The included songs are copied there once each: if you change or
delete one, it does not come back.

## Tunneled mode

The daemon stays on the Creator and uses the SBC's Moonraker (`OC_MOONRAKER_URL` from oc-plugin, or the IP in Settings).

## On the touchscreen

With [HappyScreen](https://opencreatorcfw.github.io/happyscreen/) 0.8.0 or newer the touchscreen can have a **Jukebox** page. Turn on
**Add to HappyScreen** in the web page and tick the songs you want there; it is saved at once. It is off until you want it. On the
screen: **Settings**, **HappyPlugins**, or hold a widget on the home screen and add **Jukebox**.

- One button for each ticked song, and **Next** and **Stop** while one plays. It plays once, with the choices of the web page.
- **A song takes two taps**, because the head and the bed move: before the second one check that the bed is clear and nobody has their
  hands inside. Never during a print.
- It works in SoC and in tunneled mode, through Moonraker: nothing is asked while its page is closed. The API Server of the printer
  (1.34.0 or newer) puts the page there, and takes it away when it is turned off or the plugin is removed.

## Tests (on a PC)

    gcc -O1 -pthread -o test/jb src/*.c -lm && python3 test/run_tests.py test/jb
    python3 test/test_happyscreen.py test/jb

Use at your own risk: keep the bed clear and your hands out while it plays. License: GPLv3.

## What it installs or checks

The OpenCreator plugins work together, so installing or updating any of them checks that these are present on both
machines, and installs the missing ones:

| Machine | Plugin | What it is for |
|---|---|---|
| Creator 5 (SoC) | [api-server](https://github.com/pappicio/api-server) | dashboard of the Creator, SoC / tunneled switch, sync with the SBC |
| SBC | [oc-plugin manager for SBC](https://github.com/pappicio/oc-plugin-manager-for-SBC-) | `oc-plugin` on the SBC: installs and starts its plugins |
| SBC | [oc-tunneled-mode-monitor](https://github.com/pappicio/oc-tunneled-mode-monitor) | dashboard of the SBC, SoC / tunneled switch, sync with the Creator |

The two machines find each other with OpenCreator's own link ([oc-plugin link](https://opencreatorcfw.github.io/cfw/rpi-klipper/link/)): mDNS is not needed any more. The plugins opencreator-mdns and oc-tunneled-mdns are removed when all the plugins on both machines are up to date.

- **At install** it asks if an SBC is connected. If yes, it asks IP address (suggested when the two are linked), user `[pi]`,
  SSH port `[22]` and password. Without an SBC, only the Creator side is installed.
- What is already there is updated only when its repository has a newer version; its settings stay. The password goes to `ssh` only and is not stored.
- **An update** asks for the other machine only if something is missing there or too old.
- If the other machine is off or the password is wrong, this plugin is installed all the same.
- During a print nothing of this is installed. To run the check later, from the plugin folder: `sh scripts/oc-peer.sh`
- **Uninstalling** removes only this plugin, never the ones in the table.
