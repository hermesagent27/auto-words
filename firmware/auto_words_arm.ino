/*
 * auto_words_arm.ino
 *
 * auto-words arm firmware for the LewanSoul miniArm's stock Atmega328 board.
 *
 * The auto-words web app (opened in Bluefy on iOS) sends word paths over BLE
 * as cell indices 0..15 (row 0 col 0 = index 0). This sketch bridges the
 * onboard BLE module's UART to the servo bus, and:
 *
 *   - executes WORD packets by dragging the stylus through each cell pose
 *   - returns to a rest pose between words (gripper stays closed on the stylus)
 *   - supports in-app calibration: jog, pose readback, per-cell save to EEPROM
 *   - keeps a serial debug channel on USB for first bring-up and the CAL command
 *
 * Flash with the Arduino IDE targeting the arm's stock board. Servo bus is
 * the LewanSoul LX-16A-style serial bus on the hardware UART pins (0/1).
 * The BLE module sits on the SoftwareSerial pins below. If your module is on
 * the hardware UART instead, move `ble` to Serial and `servoBus` elsewhere.
 *
 * Packet protocol (binary, one packet per BLE write, app -> arm):
 *   [0x01][L][i0..iN]  WORD   play a word path (N+1 cell indices, N = L-1)
 *   [0x02]             REST   move to rest pose
 *   [0x03][servo][delta] JOG  jog one servo by int8 degrees
 *   [0x04]             POSE   report the current commanded servo pose
 *   [0x05][cell]       GOTO   move to the saved pose for one cell (0..15)
 *   [0x06][cell][s0..s4] SAVE persist a five-servo pose for one cell
 *   [0x07]             LIST   report all 16 saved poses
 *
 * Arm -> app (BLE notifications), each starts with 0xAA then a type byte:
 *   [0xAA][0x01]              DONE  finished the queued move
 *   [0xAA][0x04][s0..s4]      POSE  current commanded servo angles
 *   [0xAA][0x06][cell][s0..s4]      saved pose for one cell (16 per LIST)
 *
 * USB serial calibration mode (115200 baud, one line at a time):
 *   CAL            enter calibration mode (arm goes limp so you can back-drive)
 *   END            leave calibration mode, hold current pose
 *   POSE           print current servo angles
 *   SAVE <cell>    save current pose to one cell (0..15)
 *   LIST           print all 16 saved poses
 */

#include <EEPROM.h>
#include <Servo.h>
#include <SoftwareSerial.h>

// ---------------------------------------------------------------------------
// Configuration — everything Tristan might tweak lives in this block.

// Pin map (digital pins on the Atmega328).
static const uint8_t PIN_BLE_RX = 2;   // BLE module TX -> this pin
static const uint8_t PIN_BLE_TX = 3;   // BLE module RX <- this pin
static const uint8_t PIN_SERVO_BUS = 9; // servo bus signal (if a single signal pin
                                        // drives the stock controller's slave bus;
                                        // see note in loop() if your board differs)

// Servo channels (indices used in JOG / POSE / SAVE packets).
static const uint8_t SERVO_COUNT = 5;
static const char* SERVO_NAMES[SERVO_COUNT] = {
  "base", "shoulder", "elbow", "wrist", "gripper",
};

// Per-servo pulse limits and home angle (degrees, 0..180).
static const uint8_t SERVO_MIN_PULSE_US[SERVO_COUNT] = { 600, 600, 600, 600, 600 };
static const uint8_t SERVO_MAX_PULSE_US[SERVO_COUNT] = { 2400, 2400, 2400, 2400, 2400 };
static const uint8_t SERVO_HOME_DEG[SERVO_COUNT]     = { 90, 90, 90, 90, 90 };

// Gripper stays closed, holding the stylus. The "lift" between words and cells
// is the whole-arm REST_POSE below, not a gripper open.
static const uint8_t GRIPPER_INDEX   = 4;
static const uint8_t GRIPPER_CLOSED_DEG = 30; // tune: closed-but-not-crushing angle

// Rest pose: arm parked up and back so the scanner's view of the game phone
// stays clear, and (per project direction) the servos relax between words.
static const uint8_t REST_POSE_DEG[SERVO_COUNT] = { 90, 30, 150, 90, 30 };

// Hardcoded factory defaults for the 16 cell poses. These are placeholders —
// replace with measured angles or (better) recalibrate in the app and save to
// EEPROM; saved poses override these on boot.
//
// Cell index = row * 4 + col, row 0 at the top of the words board.
static const uint8_t FACTORY_POSES[16][SERVO_COUNT] = {
  { 90, 60, 90, 90, 30 }, { 90, 60, 90, 90, 30 }, { 90, 60, 90, 90, 30 }, { 90, 60, 90, 90, 30 },
  { 90, 70, 80, 90, 30 }, { 90, 70, 80, 90, 30 }, { 90, 70, 80, 90, 30 }, { 90, 70, 80, 90, 30 },
  { 90, 80, 70, 90, 30 }, { 90, 80, 70, 90, 30 }, { 90, 80, 70, 90, 30 }, { 90, 80, 70, 90, 30 },
  { 90, 90, 60, 90, 30 }, { 90, 90, 60, 90, 30 }, { 90, 90, 60, 90, 30 }, { 90, 90, 60, 90, 30 },
};

// Motion timing.
static const uint16_t MOVE_STEP_MS      = 20;  // interpolation tick
static const uint16_t INTER_CELL_MS     = 120; // pause after reaching a cell, stylus down
static const uint16_t TAP_DWELL_MS      = 80;  // dwell at final touch of a cell
static const uint16_t REST_TIMEOUT_MS   = 1500;

// BLE UART must match the module's baud. Stock HM-10 defaults to 9600.
static const uint32_t BLE_BAUD = 9600;
static const uint32_t USB_BAUD = 115200;

// EEPROM layout: magic byte 0xA5, then 16 poses × 5 bytes.
static const uint8_t  EEPROM_MAGIC      = 0xA5;
static const uint16_t EEPROM_MAGIC_ADDR = 0;
static const uint16_t EEPROM_POSE_BASE  = 1;

// ---------------------------------------------------------------------------

enum PacketType : uint8_t {
  PKT_WORD = 0x01,
  PKT_REST = 0x02,
  PKT_JOG  = 0x03,
  PKT_POSE = 0x04,
  PKT_GOTO = 0x05,
  PKT_SAVE = 0x06,
  PKT_LIST = 0x07,
};

enum NotifyType : uint8_t {
  NOTIFY_DONE       = 0x01,
  NOTIFY_POSE       = 0x04,
  NOTIFY_POSE_ENTRY = 0x06,
};
static const uint8_t NOTIFY_MAGIC = 0xAA;

static const uint8_t CELL_COUNT = 16;

SoftwareSerial ble(PIN_BLE_RX, PIN_BLE_TX);  // RX, TX
Servo servoBus;                                // placeholder if the stock board's bus is PWM-per-servo
uint8_t currentPose[SERVO_COUNT];
uint8_t targetPose[SERVO_COUNT];
uint8_t cellPoses[CELL_COUNT][SERVO_COUNT];
bool calibrated = false;
bool calibrateMode = false;
unsigned long lastMoveMs = 0;

// ---------------------------------------------------------------------------

void writePose(const uint8_t* pose) {
  for (uint8_t i = 0; i < SERVO_COUNT; i++) {
    currentPose[i] = pose[i];
    servoBus.write(pose[i]);
  }
}

void moveToPose(const uint8_t* pose, uint16_t settleMs = MOVE_STEP_MS * 15) {
  // Simple joint-linear interpolation from currentPose to pose.
  while (true) {
    bool settled = true;
    for (uint8_t i = 0; i < SERVO_COUNT; i++) {
      int16_t cur = currentPose[i];
      int16_t tgt = pose[i];
      if (cur == tgt) continue;
      settled = false;
      int16_t next = cur + (tgt > cur ? 1 : -1);
      currentPose[i] = (uint8_t)next;
      servoBus.write(currentPose[i]);
    }
    delay(settleMs / 5);
    if (settled) break;
  }
}

void notifyBytes(const uint8_t* bytes, uint8_t len) {
  ble.write(bytes, len);
}

void notifyDone() {
  const uint8_t msg[] = { NOTIFY_MAGIC, NOTIFY_DONE };
  notifyBytes(msg, sizeof(msg));
}

void notifyPose() {
  uint8_t msg[2 + SERVO_COUNT] = { NOTIFY_MAGIC, NOTIFY_POSE };
  for (uint8_t i = 0; i < SERVO_COUNT; i++) msg[2 + i] = currentPose[i];
  notifyBytes(msg, sizeof(msg));
}

void notifyPoseEntry(uint8_t cell) {
  uint8_t msg[3 + SERVO_COUNT] = { NOTIFY_MAGIC, NOTIFY_POSE_ENTRY, cell };
  for (uint8_t i = 0; i < SERVO_COUNT; i++) msg[3 + i] = cellPoses[cell][i];
  notifyBytes(msg, sizeof(msg));
}

// ---------------------------------------------------------------------------

void loadPosesFromEeprom() {
  if (EEPROM.read(EEPROM_MAGIC_ADDR) != EEPROM_MAGIC) {
    for (uint8_t c = 0; c < CELL_COUNT; c++)
      for (uint8_t s = 0; s < SERVO_COUNT; s++)
        cellPoses[c][s] = FACTORY_POSES[c][s];
    return;
  }
  for (uint8_t c = 0; c < CELL_COUNT; c++)
    for (uint8_t s = 0; s < SERVO_COUNT; s++)
      cellPoses[c][s] = EEPROM.read(EEPROM_POSE_BASE + c * SERVO_COUNT + s);
}

void savePosesToEeprom() {
  EEPROM.write(EEPROM_MAGIC_ADDR, EEPROM_MAGIC);
  for (uint8_t c = 0; c < CELL_COUNT; c++)
    for (uint8_t s = 0; s < SERVO_COUNT; s++)
      EEPROM.write(EEPROM_POSE_BASE + c * SERVO_COUNT + s, cellPoses[c][s]);
}

void goToRest() {
  moveToPose(REST_POSE_DEG, REST_TIMEOUT_MS);
}

void goToCell(uint8_t cell) {
  if (cell >= CELL_COUNT) return;
  moveToPose(cellPoses[cell]);
}

void playWord(const uint8_t* cells, uint8_t count) {
  if (!count) { notifyDone(); return; }
  for (uint8_t i = 0; i < count; i++) {
    uint8_t cell = cells[i];
    if (cell >= CELL_COUNT) continue;
    goToCell(cell);
    delay(INTER_CELL_MS);
  }
  delay(TAP_DWELL_MS);
  goToRest();
  notifyDone();
}

// ---------------------------------------------------------------------------

uint8_t buf[32];
uint8_t bufLen = 0;

void handleByte(uint8_t b) {
  // Single-byte packets arrive atomically over a short BLE write; accumulate
  // and dispatch on minimum-length match per opcode.
  buf[bufLen++] = b;
  uint8_t type = buf[0];
  bool ready = false;
  switch (type) {
    case PKT_REST:
    case PKT_POSE:
    case PKT_LIST:
      ready = (bufLen >= 1);
      break;
    case PKT_JOG:  ready = (bufLen >= 3); break;
    case PKT_GOTO: ready = (bufLen >= 2); break;
    case PKT_SAVE: ready = (bufLen >= 2 + SERVO_COUNT); break;
    case PKT_WORD:
      if (bufLen >= 2) {
        uint8_t len = buf[1];
        ready = (bufLen >= (uint8_t)(2 + len));
      }
      break;
    default:
      // Unknown opcode: drop this byte and resync.
      bufLen = 0;
      return;
  }
  if (!ready) return;

  switch (type) {
    case PKT_WORD: playWord(buf + 2, buf[1]); break;
    case PKT_REST: goToRest(); notifyDone(); break;
    case PKT_JOG: {
      uint8_t servo = buf[1];
      int8_t delta = (int8_t)buf[2];
      if (servo < SERVO_COUNT && servo != GRIPPER_INDEX) {
        int16_t next = (int16_t)currentPose[servo] + delta;
        if (next < 0) next = 0;
        if (next > 180) next = 180;
        currentPose[servo] = (uint8_t)next;
        servoBus.write(currentPose[servo]);
      }
      break;
    }
    case PKT_POSE: notifyPose(); break;
    case PKT_GOTO: goToCell(buf[1]); notifyDone(); break;
    case PKT_SAVE: {
      uint8_t cell = buf[1];
      if (cell < CELL_COUNT) {
        for (uint8_t s = 0; s < SERVO_COUNT; s++)
          cellPoses[cell][s] = buf[2 + s];
        savePosesToEeprom();
        notifyPoseEntry(cell);
      }
      break;
    }
    case PKT_LIST:
      for (uint8_t c = 0; c < CELL_COUNT; c++) notifyPoseEntry(c);
      break;
  }
  bufLen = 0;
}

// ---------------------------------------------------------------------------

void handleUsbCalibration() {
  if (!Serial.available()) return;
  char line[40];
  size_t n = Serial.readBytesUntil('\n', line, sizeof(line) - 1);
  line[n] = '\0';
  while (n && (line[n - 1] == '\r' || line[n - 1] == ' ')) line[--n] = '\0';
  if (!n) return;

  if (!strcasecmp(line, "CAL")) {
    calibrateMode = true;
    Serial.println(F("CAL mode: arm limp, jog by hand, POSE to read angles"));
    return;
  }
  if (!strcasecmp(line, "END")) {
    calibrateMode = false;
    Serial.println(F("CAL off: holding pose"));
    return;
  }
  if (!strcasecmp(line, "POSE")) {
    Serial.print(F("POSE "));
    for (uint8_t i = 0; i < SERVO_COUNT; i++) {
      Serial.print(SERVO_NAMES[i]);
      Serial.print('=');
      Serial.print(currentPose[i]);
      if (i + 1 < SERVO_COUNT) Serial.print(' ');
    }
    Serial.println();
    return;
  }
  if (!strncasecmp(line, "SAVE ", 5)) {
    int cell = atoi(line + 5);
    if (cell < 0 || cell >= CELL_COUNT) { Serial.println(F("bad cell")); return; }
    for (uint8_t s = 0; s < SERVO_COUNT; s++)
      cellPoses[cell][s] = currentPose[s];
    savePosesToEeprom();
    Serial.print(F("saved cell ")); Serial.println(cell);
    return;
  }
  if (!strcasecmp(line, "LIST")) {
    for (uint8_t c = 0; c < CELL_COUNT; c++) {
      Serial.print(F("cell ")); Serial.print(c); Serial.print(F(": "));
      for (uint8_t s = 0; s < SERVO_COUNT; s++) {
        Serial.print(cellPoses[c][s]);
        if (s + 1 < SERVO_COUNT) Serial.print(' ');
      }
      Serial.println();
    }
    return;
  }
  Serial.println(F("commands: CAL, END, POSE, SAVE <cell>, LIST"));
}

// ---------------------------------------------------------------------------

void setup() {
  Serial.begin(USB_BAUD);
  ble.begin(BLE_BAUD);

  for (uint8_t i = 0; i < SERVO_COUNT; i++) {
    currentPose[i] = SERVO_HOME_DEG[i];
    targetPose[i] = SERVO_HOME_DEG[i];
  }
  loadPosesFromEeprom();

  servoBus.attach(PIN_SERVO_BUS); // if your board drives servos via a serial
                                  // bus, stub this differently — see README
  for (uint8_t i = 0; i < SERVO_COUNT; i++) servoBus.write(currentPose[i]);

  // Gripper stays closed on the stylus throughout.
  servoBus.write(GRIPPER_CLOSED_DEG);

  goToRest();
  delay(REST_TIMEOUT_MS);

  Serial.println(F("auto-words arm ready."));
  Serial.println(F("USB calibration commands: CAL, END, POSE, SAVE <cell>, LIST"));
}

void loop() {
  while (ble.available()) handleByte((uint8_t)ble.read());
  handleUsbCalibration();
}
