# Auto Words

A fork of [`words`](https://github.com/hermesagent27/words) that, instead of drawing and speaking
suggested words on screen, drives a 3-axis gantry over BLE to play the words on a physical
game phone.

Open this app in [Bluefy](https://apps.apple.com/us/app/bluefy-web-ble-browser/id1492813488) on an
iPhone pointed at the physical board. The app scans the board, solves it, and writes each word's
cell path to the gantry controller; the gantry plays the word with a passive capacitive stylus.

For the shared Nuxt conventions (deployment, dictionary, auth), see the upstream `words` README.

## Architecture

```
[iPhone running Bluefy]
  auto-words app: camera OCR -> 16 tiles -> solver -> word paths
  Web Bluetooth writes word cell sequences to a GATT characteristic
        |
        v
[Atmega328 board on the gantry, flashed with firmware/auto_words_arm.ino]
  BLE-UART bridge + move parser + EEPROM-backed 16-pose table + per-axis limits
        |
        v
[3-axis gantry] taps/drags the word paths on the physical game phone
```

## Hardware

Verified hardware, against the actual board:

- **MCU / main board:** Arduino Uno-ish clone with an Atmega328 (the arm's stock board).
- **Servo shield:** "Uno 6CH Knob Shield V1.1" stacked on top. Exposes six hobby-servo channels
  (S1..S6, 3-pin headers), two pushbuttons, a buzzer, a smart-LED socket, and six knobs on the
  analog pins.
- **Gantry servos (3):** only three channels are populated:
  - X axis (side-to-side) on channel 1 / D7 — the old gripper motor
  - Z axis (stylus up/down) on channel 3 / D5 — a new MG90S
  - Y axis (fore-aft) on channel 5 / D3 — the old base motor
    Channels 2, 4, and 6 are unplugged.
- **Bluetooth module:** soldered header on the shield's underside (`5V, GND, MCU_RX, MCU_TX`).
  `MCU_RX`/`MCU_TX` are the Atmega328's hardware UART pins (D0 RX / D1 TX). The module is an
  HM-10-class BLE-to-UART bridge, which is what Web Bluetooth in Bluefy can see.
- **Red pushbutton** on the shield, wired to D8.
- **Buzzer** on the shield, wired to D11.

### Pin map (what the firmware uses)

| Wire-protocol servo (app index) | Gantry axis        | Shield channel | Atmega328 pin |
| ------------------------------- | ------------------ | -------------- | ------------- |
| 0                               | X (side-to-side)   | ch1            | D7            |
| 1                               | Z (stylus up/down) | ch3            | D5            |
| 2                               | Y (fore-aft)       | ch5            | D3            |

The app's wire protocol uses servo indices 0–2 in that X/Y/Z order; the firmware maps those onto
the shield's D-pins in `SERVO_PINS`. Channels 2/4/6 (D6/D4/D2) have nothing attached.

Other shield resources the firmware uses:

| Function             | Pin                                |
| -------------------- | ---------------------------------- |
| BLE module TX/RX     | D0 / D1 (hardware UART, 9600 baud) |
| Red rest-lock button | D8 (INPUT_PULLUP, active-low)      |
| Buzzer (boot beep)   | D11                                |

Shield resources present but unused: servo channels ch2/ch4/ch6 (D6/D4/D2), yellow button (D9),
smart LED (D13), the six knobs (A0–A5).

### Design choices baked into the firmware

- **Plain PWM servos, not a serial bus.** Each servo runs off a `Servo`-library PWM pin, one per
  channel. The firmware attaches three `Servo` objects and moves them in software.
- **BLE on the hardware UART.** The Bluetooth module is physically wired to D0/D1, which is the
  Atmega's only hardware UART, shared with the USB-to-serial chip. Consequences:
  - BLE runs at 9600 baud (HM-10 default) on the `Serial` object.
  - **Unplug the BLE module (or lift its TX) when flashing a sketch over USB**; both driving D0/D1
    at once corrupts the upload.
  - There is no live USB debug console while the BLE module is attached. The firmware's USB
    `CAL/SAVE/LIST` console is compiled out by default (`USB_DEBUG 0`); flip it to `1` only with
    the module unplugged, or use the in-app Calibrate panel instead (which works over BLE).
- **Everything rests at 90.** Every axis's rest pose is 90 degrees (mid-travel). On power-up the
  rig attaches all three servos at the ~90 midpoint, moves nowhere (rest is already 90), and holds
  dead-center until the app sends a packet.
- **16 saved cell poses, in EEPROM.** Each of the 16 board cells stores three servo angles
  (X, Z, Y). Factory defaults are baked into the sketch as all-90 placeholders; the in-app
  Calibrate panel saves real values to EEPROM where they survive power cycles and take precedence
  on boot.
- **Hard per-axis travel limits, app-settable.** Each axis has a min and max angle (0–180) stored
  in EEPROM. The firmware clamps every jog, pose, and word move into that axis's [min, max] at
  write time, and the app edits them from the Calibrate panel (SET_MIN / SET_MAX packets). Defaults
  are the full 0–180 range until you set real limits.
- **Gantry conversion EEPROM reset.** The gantry firmware bumps the EEPROM magic from 0xA6 (four-
  servo stylus-mod arm) to 0xA7 (three-axis gantry + limits). Poses and limits saved under the
  miniArm arm firmware are ignored on first boot: flashes 30/90/150 rest angles are gone, and you
  must recalibrate all cells after flashing.
- **Physical rest-lock on the red button.** One press drives the gantry to rest and latches a
  hardware interlock: while latched, the firmware silently drops every motion packet (WORD, REST,
  JOG, GOTO, SAVE, SET_MIN, SET_MAX) and the app shows the lock. A second press clears it. POSE and
  LIST packets still answer while locked so the app can see the rig is alive. This is a hardware
  kill-switch, deliberate and not a pause; a word in flight is aborted mid-path and the gantry
  returns to rest.
- **Boot beep.** One short buzzer chirp at the end of `setup()` means the firmware is live and the
  BLE module is broadcasting.

## Calibration

The pose table that maps each of the 16 cells to servo angles lives in EEPROM on the gantry. First
bring-up is done from the app itself: connect over BLE, open the Calibrate panel at the bottom,
set each axis's hard min/max limits, then pick a cell, jog on-screen, Capture, Save. Saved poses
override the factory defaults in `firmware/auto_words_arm.ino`. The live angle readout populates
immediately on connect (the app sends a POSE read right after BLE connect), so you see the current
angles before jogging anything.

Jogging is press-and-hold: hold −/+ to repeat the jog step (350 ms hold delay, 150 ms repeat),
with one pose read on release. Jogging stops at the axis's hard limits. While the red-button
rest-lock is latched, the app disables every motion and limit button and shows the lock, because
the firmware silently drops those packets in that state. On the firmware side, all BLE notifies are
paced ~40 ms apart so a hold-repeat jog stream or a 16-entry LIST cannot overflow the HM-10's UART
TX buffer.

The legacy USB serial calibration path (`CAL` / `POSE` / `SAVE <cell>` / `LIST` / `END`, 115200
baud) still exists in the sketch behind `USB_DEBUG`, but it is only usable while the BLE module is
unplugged, because both share the same UART pins (see Design choices above).

## BLE protocol

The HM-10 bridge hands each BLE write to the Atmega as a plain UART byte stream, so the firmware
reassembles packets byte-by-byte by opcode length (200 ms inter-byte timeout to resync).

Service `0000FFE0-0000-1000-8000-00805F9B34FB`, characteristic
`0000FFE1-0000-1000-8000-00805F9B34FB` (HM-10 class module UART on the board).

App -> gantry:

- `[0x01][L][i0..iN]` — play one word at the firmware's default 20 ms/deg interpolation rate
- `[0x08][L][stepMs][i0..iN]` — play one word at `stepMs` ms per 1-degree interpolation step
  (uint8, firmware clamps 5..200). The app's Settings slider sends words through this packet so
  Tristan can tune play speed without reflashing; a word in flight keeps its own rate.
- `[0x0B][L][stepMs][park][zStepMs][x,y,z x L]` — **WORD_HUMAN, the packet the app
  actually plays with now.** `poses` are L absolute XYZ angles, each the cell's saved pose plus
  a fresh per-visit nudge (±2 deg per axis), so the stylus never taps the same spot twice in one
  game. `L` is bounded by the firmware packet buffer (currently max 40 poses per packet).
  X/Y run at `stepMs` ms per degree and the stylus Z axis at `zStepMs` (uint8 each, firmware
  clamps 5..200; a zStepMs of 0 keeps Z matched to X/Y). Each move eases on a cosine-blend ramp
  whose strength is set through CONFIG. `park` = 1 parks at rest when the word ends; 0 lifts the
  stylus and hovers for the next word. A word in flight keeps its own rates.
- `[0x0C][easePct][stepMs][zSettle][hoverS][zStepMs][zEasePct][zLiftDeg]` — motion tuning for
  moves made outside word play (rest, jog, Go to): X/Y and Z easing 0..100% (0 = constant speed,
  100 = full S-curve), X/Y and Z ms per degree, Z settle pause in 10 ms units, idle hover timeout
  in seconds, and the Z pen-up lift in degrees (how far the stylus rises off the tap height
  between words and before travel; 180 = all the way to the rest height). The pen-up cap keeps
  short-hop taps from crawling the whole tap-to-rest Z span on every word. Not persisted on the
  arm; the app re-sends it before each word. **CONFIG is 8 bytes as of v0.13.0 — reflash the
  firmware; an older sketch parses 7 of the 8 bytes and drops the last one.**
- `[0x02]` — rest pose
- `[0x03][servo][delta]` — jog one axis (int8 degrees), clamped to that axis's limits
- `[0x04]` — read current pose (responds with POSE)
- `[0x05][cell]` — move to one cell
- `[0x06][cell][s0..s2]` — save the single 3-angle pose of one cell (XYZ); the rest slot (16)
  saves its plain 3-angle rest pose the same way.
- `[0x07]` — report all 17 slots' saved poses (3 bytes each), then each axis's min/max limits,
  then a rest-lock state snapshot
- `[0x09][servo][deg]` — set the hard min angle for one axis (0–180)
- `[0x0A][servo][deg]` — set the hard max angle for one axis (0–180)

Gantry -> app (notifications starting with 0xAA):

- `[0xAA][0x01]` — done with the current move
- `[0xAA][0x02][locked]` — rest-lock state (1 = red-button lock engaged, 0 = released),
  emitted on lock toggles and after LIST snapshots
- `[0xAA][0x04][s0..s2]` — current pose
- `[0xAA][0x06][cell][s0..s2]` — one saved entry: 3 bytes for every slot (cells 0..15 and the
  rest slot, 16)
- `[0xAA][0x08][servo][min][max]` — one axis's hard limits

## Humanizing (what makes it not look like a bot)

Four deliberate imperfections, all tunable from the Settings panel and persisted in the app's
settings cookie:

- **Slightly-off tile contact point.** Each cell calibrates ONE pose at its tap point (pick a
  cell, jog to the center, Capture, Save). Every tile visit lands at that pose plus a fresh
  uniform-random nudge of ±2 degrees per axis, so the stylus does not tap the exact same spot
  every time. EEPROM magic bumped 0xA7 -> 0xA8 (corner ranges) -> 0xA9 (back to one pose per
  cell); flashes of this firmware require recalibrating all 16 cells.
- **Non-linear speed.** Every move eases via a cubic ease-in-out (fast mid-stroke, slow into
  and out of each tile) rather than a constant per-tick step, and the firmware adds a ~2-degree
  perpendicular bow mid-segment so no swipe is a perfectly straight line.
- **Randomized timing.** Two [min, max] bands in Settings: the pause between successive words
  and the pause between letter tiles inside a word. Each pause is a fresh uniform random drawn
  per occurrence, not a fixed delay.
- **Not always the best play.** Per board lock, the app asks the solver for its top 3 DISTINCT
  playable word combinations and picks one at random; the same board will not always play the
  same set. Separately, every 3rd-to-7th word (random in that band) the app deliberately flubs:
  either swipes a short bogus string of unrelated tiles and pauses like a mistyped try, or
  fat-fingers one wrong adjacent tile mid-word, backtracks to unselect it, and finishes the
  word. The flub cadence re-rolls after every flub.

The old time-warning red flash and its 3000 ms test hook are gone (v0.6.0). With the arm
connected, the board stays locked until the gantry finishes and parks at rest, then the DONE
notify refreshes the camera for the next picture. With no arm connected, the previous 2500 ms
time-based auto-refresh still applies so the on-screen solver keeps cycling.

The stylus tip is a fixed mount on the Z carriage; the gantry lifts it between words by going to
the rest pose.

## Deploy

Nuxt 4 + Vercel, same conventions as `words`. Required env: `APP_PASSWORD`, `GITHUB_TOKEN`,
`GITHUB_REPO=hermesagent27/auto-words`. Custom domain `autowords.my-apps.space` via Namecheap
CNAME.
