# Auto Words

A fork of [`words`](https://github.com/hermesagent27/words) that, instead of drawing and speaking
suggested words on screen, drives a LewanSoul miniArm over BLE to play the words on a physical
game phone.

Open this app in [Bluefy](https://apps.apple.com/us/app/bluefy-web-ble-browser/id1492813488) on an
iPhone pointed at the physical board. The app scans the board, solves it, and writes each word's
cell path to the arm; the arm plays the word with a stylus.

For the shared Nuxt conventions (deployment, dictionary, auth), see the upstream `words` README.

## Architecture

```
[iPhone running Bluefy]
  auto-words app: camera OCR -> 16 tiles -> solver -> word paths
  Web Bluetooth writes word cell sequences to a GATT characteristic
        |
        v
[Atmega328 board on the arm, flashed with firmware/auto_words_arm.ino]
  BLE-UART bridge + move parser + EEPROM-backed 16-pose table
        |
        v
[miniArm] taps/drags the word paths on the physical game phone
```

## Hardware

Verified hardware, against the actual board:

- **MCU / main board:** Arduino Uno-ish clone with an Atmega328 (the arm's stock board).
- **Servo shield:** "Uno 6CH Knob Shield V1.1" stacked on top. Exposes six hobby-servo channels
  (S1..S6, 3-pin headers), two pushbuttons, a buzzer, a smart-LED socket, and six knobs on the
  analog pins. This is the shield shipped with the miniArm starter kits; its I/O map below is
  from the published kit listing, and the arm's channel assignments are confirmed from the
  physical board.
- **Arm servos (4):** plug into shield channels 2–5 (wrist, elbow, shoulder, base). The gripper
  servo is off the arm entirely: a fixed stylus tip is bolted on in its place, so channel 1
  (S1, D7) is vacated and channel 6 (S6, D2) remains unused aux.
- **Bluetooth module:** soldered header on the shield's underside (`5V, GND, MCU_RX, MCU_TX`).
  `MCU_RX`/`MCU_TX` are the Atmega328's hardware UART pins (D0 RX / D1 TX). The module is an
  HM-10-class BLE-to-UART bridge, which is what Web Bluetooth in Bluefy can see.
- **Red pushbutton** on the shield, wired to D8.
- **Buzzer** on the shield, wired to D11.

### Pin map (what the firmware uses)

| Wire-protocol servo (app index) | Arm joint | Shield channel | Atmega328 pin |
| ------------------------------- | --------- | -------------- | ------------- |
| 0                               | Base      | ch5            | D3            |
| 1                               | Shoulder  | ch4            | D4            |
| 2                               | Elbow     | ch3            | D5            |
| 3                               | Wrist     | ch2            | D6            |

The app's wire protocol uses servo indices 0–3 in base→wrist order; the firmware maps those
onto the shield's D-pins in `SERVO_PINS`. Nothing is attached to ch1/D7 since the gripper came
off.

Other shield resources the firmware uses:

| Function             | Pin                                |
| -------------------- | ---------------------------------- |
| BLE module TX/RX     | D0 / D1 (hardware UART, 9600 baud) |
| Red rest-lock button | D8 (INPUT_PULLUP, active-low)      |
| Buzzer (boot beep)   | D11                                |

Knob map (stock firmware only — the auto-words firmware ignores the knobs):

| Knob (Pot) | Analog pin | Arm joint            | Shield channel |
| ---------- | ---------- | -------------------- | -------------- |
| 1          | A0         | (was gripper, removed) | ch1          |
| 2          | A1         | Wrist                | ch2            |
| 3          | A2         | Elbow                | ch3            |
| 4          | A3         | Shoulder             | ch4            |
| 5          | A4         | Base                 | ch5            |
| 6          | A5         | aux                  | ch6            |

Knobs 4 and 5 share A4/A5 with the Uno's I²C SDA/SCL lines, so attaching any I²C peripheral to
the shield fights those two knobs. Knob direction per joint depends on servo mounting orientation
and is not normalized. While the app is connected, do NOT drive the arm with the knobs: the
firmware cannot see those moves, so app jogs would be relative to stale angles.

Shield resources present but unused: vacated gripper servo channel ch1 (D7), aux servo ch6 (D2),
yellow button (D9), smart LED (D13), the six knobs (A0–A5).

### Design choices baked into the firmware

- **Plain PWM servos, not a serial bus.** The stock arm board on this kit runs each servo off a
  plain `Servo`-library PWM pin, one per channel. There is no LewanSoul serial-servo bus to
  bridge, so the firmware attaches five `Servo` objects and interpolates joint angles in
  software.
- **BLE on the hardware UART.** The Bluetooth module is physically wired to D0/D1, which is the
  Atmega's only hardware UART, shared with the USB-to-serial chip. Consequences:
  - BLE runs at 9600 baud (HM-10 default) on the `Serial` object.
  - **Unplug the BLE module (or lift its TX) when flashing a sketch over USB**; both driving D0/D1
    at once corrupts the upload.
  - There is no live USB debug console while the BLE module is attached. The firmware's USB
    `CAL/SAVE/LIST` console is compiled out by default (`USB_DEBUG 0`); flip it to `1` only with
    the module unplugged, or use the in-app Calibrate panel instead (which works over BLE).
- **16 saved cell poses, in EEPROM.** Each of the 16 board cells stores four servo angles.
  Factory defaults are baked into the sketch as placeholders; the in-app Calibrate panel saves
  real values to EEPROM where they survive power cycles and take precedence on boot.
- **Fixed stylus tip.** The gripper servo is off the arm; a stationary stylus tip is mounted to
  the wrist instead. Lifting between words and cells is done by the whole arm moving to a rest
  pose. The stylus-mod firmware bumps the EEPROM magic from 0xA5 to 0xA6, so poses saved under
  the five-servo firmware are ignored on first boot: recalibrate all cells after flashing.
- **Physical rest-lock on the red button.** One press drives the arm to rest and latches a
  hardware interlock: while latched, the firmware silently drops every motion packet (WORD,
  REST, JOG, GOTO, SAVE) and the app shows the lock. A second press clears it. POSE and LIST
  packets still answer while locked so the app can see the arm is alive. This is a hardware
  kill-switch, deliberate and not a pause; a word in flight is aborted mid-path and the arm
  returns to rest.
- **Boot beep.** One short buzzer chirp at the end of `setup()` means the firmware is live and
  the BLE module is broadcasting.

## Calibration

The pose table that maps each of the 16 cells to servo angles lives in EEPROM on the arm. First
bring-up is done from the app itself: connect over BLE, open the Calibrate panel at the bottom,
pick a cell, jog the arm on-screen, Capture, Save. Saved poses override the factory defaults in
`firmware/auto_words_arm.ino`.

Jogging is press-and-hold: hold −/+ to repeat the jog step (350 ms hold delay, 150 ms repeat),
with one pose read on release. While the red-button rest-lock is latched on the arm, the app
disables every motion button (jog, Go to cell, Save, Rest, Send words) and shows the lock,
because the firmware silently drops those packets in that state. On the firmware side, all BLE
notifies are paced ~40 ms apart so a hold-repeat jog stream or a 16-entry LIST cannot overflow
the HM-10's UART TX buffer.

The legacy USB serial calibration path (`CAL` / `POSE` / `SAVE <cell>` / `LIST` / `END`, 115200
baud) still exists in the sketch behind `USB_DEBUG`, but it is only usable while the BLE module
is unplugged, because both share the same UART pins (see Design choices above).

## BLE protocol

The HM-10 bridge hands each BLE write to the Atmega as a plain UART byte stream, so the firmware
reassembles packets byte-by-byte by opcode length (200 ms inter-byte timeout to resync).

Service `0000FFE0-0000-1000-8000-00805F9B34FB`, characteristic
`0000FFE1-0000-1000-8000-00805F9B34FB` (HM-10 class module UART on the board).

App -> arm:

- `[0x01][L][i0..iN]` — play one word at the firmware's default 20 ms/deg interpolation rate
- `[0x08][L][stepMs][i0..iN]` — play one word at `stepMs` ms per 1-degree interpolation step
  (uint8, firmware clamps 5..200). The app's Settings slider sends words through this packet so
  Tristan can tune arm play speed without reflashing; a word in flight keeps its own rate.
- `[0x02]` — rest pose
- `[0x03][servo][delta]` — jog one servo (int8 degrees)
- `[0x04]` — read current pose (responds with POSE)
- `[0x05][cell]` — move to one cell
- `[0x06][cell][s0..s3]` — save pose for one cell
- `[0x07]` — report all 16 saved poses

Arm -> app (notifications starting with 0xAA):

- `[0xAA][0x01]` — done with the current move
- `[0xAA][0x02][locked]` — rest-lock state changed (1 = red-button lock engaged, 0 = released)
- `[0xAA][0x04][s0..s3]` — current pose
- `[0xAA][0x06][cell][s0..s3]` — one saved pose

The stylus tip is a fixed mount on the wrist; the arm lifts it between words by going to a rest
pose.

## Deploy

Nuxt 4 + Vercel, same conventions as `words`. Required env: `APP_PASSWORD`, `GITHUB_TOKEN`,
`GITHUB_REPO=hermesagent27/auto-words`. Custom domain `autowords.my-apps.space` via Namecheap
CNAME.
