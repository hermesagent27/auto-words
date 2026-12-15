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

## Calibration

The pose table that maps each of the 16 cells to servo angles lives in EEPROM on the arm. First
bring-up uses the USB serial port at 115200 baud:

- `CAL` — put the arm into limp calibration mode (servos relax so you can back-drive)
- Jog the stylus onto the center of one cell on the physical game board
- `POSE` — print the current servo angles
- `SAVE <cell>` — persist the current pose to that cell (0..15)
- `LIST` — dump all saved poses
- `END` — exit calibration mode, servos hold

From then on the app itself can recalibrate: open the Calibrate panel at the bottom, pick a cell,
jog the arm on-screen, Capture, Save. Saved poses override the factory defaults in
`firmware/auto_words_arm.ino`.

## BLE protocol

Service `0000FFE0-0000-1000-8000-00805F9B34FB`, characteristic
`0000FFE1-0000-1000-8000-00805F9B34FB` (HM-10 class module UART on the board).

App -> arm:

- `[0x01][L][i0..iN]` — play one word: N+1 cell indices 0..15 (N = L-1)
- `[0x02]` — rest pose
- `[0x03][servo][delta]` — jog one servo (int8 degrees)
- `[0x04]` — read current pose (responds with POSE)
- `[0x05][cell]` — move to one cell
- `[0x06][cell][s0..s4]` — save pose for one cell
- `[0x07]` — report all 16 saved poses

Arm -> app (notifications starting with 0xAA):

- `[0xAA][0x01]` — done with the current move
- `[0xAA][0x04][s0..s4]` — current pose
- `[0xAA][0x06][cell][s0..s4]` — one saved pose

Gripper stays closed around the stylus the whole time; the arm lifts the stylus between words by
going to a rest pose, not by opening the gripper.

## Deploy

Nuxt 4 + Vercel, same conventions as `words`. Required env: `APP_PASSWORD`, `GITHUB_TOKEN`,
`GITHUB_REPO=hermesagent27/auto-words`. Custom domain `autowords.my-apps.space` via Namecheap CNAME.
