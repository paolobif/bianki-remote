# BiAnki remote

A two-button remote for reviewing [Anki](https://apps.ankiweb.net) flashcards on a stationary bike. Print it, wire two switches and strap it beside your shifter.

**Website and build guide:** https://paolobif.github.io/bianki-remote/

![The BiAnki remote](images/remote.png)

**Status:** this version of the case hasn't been test-printed yet. Print the lid first and check that your switches click in.

**Stationary bikes and trainers only.** Don't review cards while riding on the road.

## What's here

| Path | What it is |
|---|---|
| `files/BiAnki_remote_PETG.3mf` | Print file with settings |
| `files/BiAnki_tray.stl`, `files/BiAnki_lid.stl` | The two printed parts |
| `files/BiAnki_remote.step` | Editable CAD model |
| `files/BiAnki_parts_list.csv` | Parts list with shop links |
| `files/BiAnki_wiring_diagram.png` | Wiring diagram |
| `firmware/` | PlatformIO project for the Seeed Studio XIAO ESP32-S3 |
| `index.html` | The website, with step-by-step build instructions |

## Wiring

| Connection | Board pin |
|---|---|
| Good button, either pin | D10 |
| Again button, either pin | D9 |
| Other pin of both buttons | GND |

Solder with USB unplugged. Read the battery notes on the website before you add a battery.

![The remote strapped to the inside of the right brake hood](images/on-the-bar.png)

## Controls

- **Good** sends Space: once to show the answer, again to mark it Good.
- **Again** sends 1. Hold it for about a second to undo.
- Works over USB-C, or pair with "XIAO-Anki" over Bluetooth.
- Undo sends Cmd+Z. For Windows or Android, change `MOD_CMD` in `firmware/src/main.cpp` from `0x08` to `0x01`.

## Licenses

- **Code** (firmware and website): MIT, see `LICENSE`.
- **Design files** (3D models, wiring diagram, parts list and build instructions): CC BY-NC 4.0, see `LICENSE-design.txt`. You can make and remix them for noncommercial use with credit. Ask first before selling.
- `three.min.js` is by the three.js authors, under its own MIT license.

Designed by Paolo Bifulco. Not affiliated with Anki or with any shop linked here.
