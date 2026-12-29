/*
 * auto_words_arm.ino
 *
 * auto-words gantry firmware for the "Uno 6CH Knob Shield V1.1" stacked on
 * the stock Atmega328 (Uno) board.
 *
 * The auto-words web app (opened in Bluefy on iOS) sends word paths over BLE
 * as cell indices 0..15 (row 0 col 0 = index 0). The onboard Bluetooth module
 * is wired to the hardware UART (D0/D1), so this sketch talks BLE on the
 * stock `Serial` and drives the servos as plain PWM outputs via the Arduino
 * Servo library — there is no serial servo bus on this shield.
 *
 * GANTRY CONVERSION (2026-12-21): this is no longer the LewanSoul miniArm.
 * The controller's servo channels now drive a 3-axis gantry that carries a
 * passive capacitive stylus over the word board:
 *   shield ch1/D7 -> X axis, gantry side-to-side (the old gripper motor)
 *   shield ch3/D5 -> Z axis, stylus up/down    (Hiwonder LFD-01M, replaced
 *                                               the earlier MG90S)
 *   shield ch5/D3 -> Y axis, gantry fore-aft   (the old base motor)
 * Channels 2/4/6 are unplugged. Every axis rests at 90 degrees (mid-travel)
 * and the rig powers on, drives all three to rest, and sits holding there
 * until the app sends a packet. Wire protocol carries three angles per pose.
 *
 * Shield I/O map (published for the Uno 6CH Knob Shield V1.1):
 *   servo channel 1            -> D7   (X axis)
 *   servo channel 3            -> D5   (Z axis)
 *   servo channel 5            -> D3   (Y axis)
 *   servo channel 2 / 4 / 6    -> D6/D4/D2 (unplugged)
 *   red pushbutton             -> D8   (physical REST trigger, see below)
 *   yellow pushbutton          -> D9   (unused)
 *   buzzer                     -> D11  (one beep on BLE connect)
 *   smart LED                  -> D13  (unused)
 *   knobs                      -> A0..A5 (unused)
 *
 * FLASHING NOTE: the BLE module shares D0/D1 with the USB-to-serial chip.
 * Unplug the module (or lift its TX) when uploading a sketch; plug it back
 * for normal operation. There is no USB debug channel while the module is
 * attached — both live on the same UART, so the debug port is disabled by
 * default (see USB_DEBUG below).
 *
 * TODO(bluetooth): The companion web app currently uses acceptAllDevices to
 * work around this HM-10 clone not advertising its FFE0 service UUID in the
 * advertisement packet. Once the module is AT-configured to include FFE0 in
 * its broadcast data, revert the app to a filtered scan for cleaner UX.
 *
 * Red-button REST lock:
 *   Tap the red button -> arm drives to the rest pose and the command gate
 *   latches CLOSED: incoming BLE packets (except POSE status queries) are
 *   ignored. Tap it again -> gate opens and command processing resumes.
 *   Bounced edges are debounced in software. The latch is intentional: it is
 *   a hardware interlock, not a pause.
 *
 * Packet protocol (binary, one packet per BLE write, app -> arm):
 *   [0x02]             REST   move to rest pose
 *   [0x03][servo][delta] JOG  jog one servo by int8 degrees
 *   [0x04]             POSE   report the current commanded servo pose
 *   [0x05][cell]       GOTO   move to the saved pose for one cell (0..15)
 *   [0x06][cell][s0..s2] SAVE persist the single 3-angle pose (tap point) of
 *                              one cell (0..15); the rest slot (16) keeps its
 *                              three-angle rest pose
 *   [0x07]             LIST   report all 16 saved poses plus the rest pose,
 *                              all per-axis limits, and current rest-lock state
 *   [0x0B][L][step][park][zStep][x,y,z x L] WORD_HUMAN play a word path:
 *                              L ABSOLUTE poses (one per cell visit), played in
 *                              order at step ms per degree on X/Y and zStep ms
 *                              per degree on Z (0 = Z follows the X/Y rate).
 *                              Then park at rest if park != 0, otherwise just
 *                              lift Z and wait for the next word.
 *   [0x08][x][z][y]    MOVE   move to these angles and stay there (app Go to)
 *   [0x0C][ease][step][settle][hover][zStep][zEase][zLift] CONFIG ease 0..100 %
 *                              for X/Y, rest/jog ms per degree for X/Y, Z settle
 *                              in 10 ms units, hover timeout s, rest/jog ms
 *                              per degree for Z, Z ease 0..100 %, Z pen-up lift
 *                              in degrees (how far the stylus rises between
 *                              words / before travel; 180 = all the way to rest)
 *   [0x09][servo][deg] SET_MIN set the hard lower limit (deg) for one servo
 *   [0x0A][servo][deg] SET_MAX set the hard upper limit (deg) for one servo
 *   Servo index order on the wire: 0=X, 1=Z, 2=Y
 *   (the firmware maps these onto shield channels internally; the old miniArm
 *   base/shoulder/elbow/wrist indices are gone with the arm itself).
 *
 * Arm -> app (BLE notifications), each starts with 0xAA then a type byte:
 *   [0xAA][0x01]              DONE  finished the queued move
 *   [0xAA][0x04][s0..s2]      POSE  current commanded servo angles
 *   [0xAA][0x06][cell][s0..s2]      saved pose for one slot (3 bytes each;
 *                                   cells 0..15 and the rest pose, slot 16)
 *   [0xAA][0x02][locked]      REST LOCK state (locked: 1, unlocked: 0),
 *                              emitted on lock toggles and after LIST
 *   [0xAA][0x08][servo][min][max]   LIMITS hard angle limits for one servo
 */

#include <EEPROM.h>
#include <Servo.h>

// ---------------------------------------------------------------------------
// Configuration - everything Tristan might tweak lives in this block.

// Servo pins, in WIRE-PROTOCOL servo-index order (0=X, 1=Z, 2=Y).
// Shield channels: X=ch1=D7, Z=ch3=D5, Y=ch5=D3. Ch2/4/6 (D6/D4/D2) are
// unplugged — the miniArm's wrist/shoulder/elbow/gripper channels are gone.
static const uint8_t SERVO_COUNT = 3;
static const uint8_t SERVO_PINS[SERVO_COUNT] = { 7, 5, 3 };
static const char* SERVO_NAMES[SERVO_COUNT] = {
  "x", "z", "y",
};

static const uint8_t PIN_BTN_REST = 8;   // red pushbutton (to GND, active low)
static const uint8_t PIN_BUZZER   = 11;  // small buzzer

// Rest pose: every gantry axis parked at mid-travel (90 deg) so the rig
// powers up dead-center and holds until the app sends a packet.
static const uint8_t REST_POSE_DEG[SERVO_COUNT] = { 90, 90, 90 };

// Hardcoded factory default for the 16 cell poses. Each cell stores ONE
// 3-angle (X,Z,Y) pose at its tap point; the app nudges it by a couple of
// degrees per visit at play time so the stylus never taps the exact same
// spot twice. 90/90/90 = gantry center; RECALIBRATE AFTER FLASHING.
// Cell index = row * 4 + col, row 0 at the top.
static const uint8_t FACTORY_POSES[16][SERVO_COUNT] = {
  { 90, 90, 90 }, { 90, 90, 90 }, { 90, 90, 90 }, { 90, 90, 90 },
  { 90, 90, 90 }, { 90, 90, 90 }, { 90, 90, 90 }, { 90, 90, 90 },
  { 90, 90, 90 }, { 90, 90, 90 }, { 90, 90, 90 }, { 90, 90, 90 },
  { 90, 90, 90 }, { 90, 90, 90 }, { 90, 90, 90 }, { 90, 90, 90 },
};

// Hard per-axis travel limits (app-settable, EEPROM-backed). Defaults are the
// full 0..180 servo range; each axis clamps at write time to its own [min,max].
static const uint8_t LIMIT_MIN_DEFAULT = 0;
static const uint8_t LIMIT_MAX_DEFAULT = 180;

// Motion timing. MOVE_STEP_MS is the interpolation tick (ms per degree on the
// dominant axis); WORD_HUMAN can override it per word within
// MOVE_STEP_MS_MIN..MAX so the app's speed slider can't demand a rate the
// mechanics or the HM-10 link can't take.
static const uint16_t MOVE_STEP_MS      = 20;  // interpolation tick, default
static const uint16_t MOVE_STEP_MS_MIN  = 5;   // WORD_HUMAN clamp floor
static const uint16_t MOVE_STEP_MS_MAX  = 200; // WORD_HUMAN clamp ceiling
static const uint16_t REST_TIMEOUT_MS   = 1500;
static const uint8_t  AXIS_Z            = 1;    // wire order: X, Z, Y

// BLE UART. HM-10-class modules default to 9600 baud; the app writes packets
// and listens for notifications on this link.
static const uint32_t BLE_BAUD = 9600;

// USB debug channel shares the UART with the BLE module on this hardware, so
// it is OFF by default. Flip to 1 only when the BLE module is unplugged.
#define USB_DEBUG 0
static const uint32_t USB_BAUD = 115200;

// Buzzer greeting on boot/BLE-ready: one short beep.
static const uint16_t BEEP_FREQ_HZ = 2000;
static const uint16_t BEEP_MS      = 120;

// Button debounce.
static const uint16_t BTN_DEBOUNCE_MS = 50;

// EEPROM layout: magic byte, then 16 cell poses x 3 bytes (one pose each),
// then the rest pose (3 bytes + its own magic), then the per-axis min/max
// limit pairs.
// Bumped 0xA5 (5-servo arm) -> 0xA6 (4-servo stylus mod) -> 0xA7 (gantry
// conversion, 3 axes + limits) -> 0xA8 (2-pose corner ranges) -> 0xA9 (back
// to ONE 3-angle pose per cell): every old save silently fails the magic
// check and the cell poses / rest pose fall back to FACTORY_POSES /
// REST_POSE_DEG, and the limits fall back to LIMIT_MIN/MAX_DEFAULT.
// RECALIBRATE AFTER FLASHING.
static const uint8_t  EEPROM_MAGIC      = 0xA9;
static const uint16_t EEPROM_MAGIC_ADDR = 0;
static const uint16_t EEPROM_POSE_BASE  = 1;
// Rest pose (SERVO_COUNT bytes) follows the cell poses, with its own magic so
// EEPROMs without it fall back to REST_POSE_DEG.
static const uint16_t EEPROM_POSE_STRIDE = SERVO_COUNT;  // one 3-angle pose per cell
static const uint16_t EEPROM_REST_BASE  = EEPROM_POSE_BASE + 16 * EEPROM_POSE_STRIDE;
static const uint16_t EEPROM_REST_MAGIC_ADDR = EEPROM_REST_BASE + SERVO_COUNT;
// Per-axis limits: SERVO_COUNT pairs [min, max], with their own magic.
static const uint16_t EEPROM_LIMIT_BASE       = EEPROM_REST_MAGIC_ADDR + 1;
static const uint16_t EEPROM_LIMIT_MAGIC_ADDR = EEPROM_LIMIT_BASE + 2 * SERVO_COUNT;

// ---------------------------------------------------------------------------

// Active interpolation ticks: MOVE_STEP_MS unless a CONFIG or the current
// WORD_HUMAN play overrode them. X and Y share moveStepMs; Z runs its own
// rate on zMoveStepMs so stylus taps can tune separately from the swipe.
uint16_t moveStepMs = MOVE_STEP_MS;
uint16_t zMoveStepMs = MOVE_STEP_MS;

enum PacketType : uint8_t {
  PKT_REST = 0x02,
  PKT_JOG  = 0x03,
  PKT_POSE = 0x04,
  PKT_GOTO = 0x05,
  PKT_SAVE = 0x06,
  PKT_LIST = 0x07,
  PKT_WORD_HUMAN = 0x0B,
  PKT_MOVE = 0x08,
  PKT_SET_MIN = 0x09,
  PKT_SET_MAX = 0x0A,
  PKT_CONFIG = 0x0C,
};

enum NotifyType : uint8_t {
  NOTIFY_DONE       = 0x01,
  NOTIFY_REST_LOCK  = 0x02,
  NOTIFY_POSE       = 0x04,
  NOTIFY_POSE_ENTRY = 0x06,
  NOTIFY_LIMITS     = 0x08,
};
static const uint8_t NOTIFY_MAGIC = 0xAA;

static const uint8_t CELL_COUNT = 16;
// Calibration slot that addresses the rest pose in SAVE/GOTO/LIST.
static const uint8_t REST_SLOT = CELL_COUNT;

Servo servos[SERVO_COUNT];
uint8_t currentPose[SERVO_COUNT];
// millis() when a word ended hovering (not parked); 0 = not hovering.
unsigned long hoverSince = 0;
// App-tunable through CONFIG; these are the power-on defaults.
unsigned long hoverTimeoutMs = 3000;
uint16_t zSettleMs = 100;   // let servos arrive around a tap/lift
uint8_t easePercent = 100;   // X/Y: 0 = constant speed, 100 = full S-curve
uint8_t zEasePercent = 100;  // Z: same blend, tuned separately
// Pen-up lift: how far Z rises off the tap height between words and before
// travel, toward the rest pose. 180 = rise all the way to the rest height
// (pre-v0.13.0 behavior); smaller values skip the full-range Z crawl.
uint8_t zHoverDeg = 180;
uint8_t cellPoses[CELL_COUNT][SERVO_COUNT];  // one 3-angle pose per cell
uint8_t restPose[SERVO_COUNT];
uint8_t servoMin[SERVO_COUNT];
uint8_t servoMax[SERVO_COUNT];

// Hardware rest-lock state. When true, motion commands over BLE are dropped.
bool restLocked = false;

// Button edge tracking.
uint8_t btnLastRaw = HIGH;
uint8_t btnStable  = HIGH;
unsigned long btnLastChangeMs = 0;

#if USB_DEBUG
  #define DBG_PRINT(x)   Serial.print(x)
  #define DBG_PRINTLN(x) Serial.println(x)
#else
  #define DBG_PRINT(x)
  #define DBG_PRINTLN(x)
#endif

// Notify pacing: at 9600 baud a byte costs ~1 ms and the HM-10 clones have a
// tiny TX buffer. Back-to-back notifies (16-entry LIST, or JOG+POSE cycles
// during press-and-hold jogging) can overflow it and silently drop bytes, so
// every notify space-waits long enough for the previous message to drain.
// This also paces the old WORD path's notifyDone, which is harmless.
static const uint16_t NOTIFY_PACE_MS = 40;

unsigned long lastNotifyMs = 0;

// ---------------------------------------------------------------------------

// Forward declarations: jogServoTo and the packet parser call these before
// their definitions below.
void notifyPose();
extern uint8_t bufLen;
void discardIncoming();

// ---------------------------------------------------------------------------
// CORE MOTION. Straight moves between poses, each eased by a cosine S-curve
// blend. X and Y share one rate and curve (moveStepMs / easePercent); Z runs
// its own (zMoveStepMs / zEasePercent) so stylus taps and lifts tune
// separately from the swipe. One tick = 1 degree of travel on the axis group
// being stepped; the groups start together and land on their own schedules.

// Same degree -> pulse mapping Servo.write() uses, so saved poses don't shift.
uint16_t degToUs(uint8_t deg) {
  return map(deg, 0, 180, MIN_PULSE_WIDTH, MAX_PULSE_WIDTH);
}

// Progress of a move, 0.0..1.0, blended linear -> cosine S-curve by percent
// (0 = constant speed, 100 = full S-curve).
float easeRamp(uint16_t t, uint16_t maxDelta, uint8_t percent) {
  if (t >= maxDelta) return 1.0f;
  float x = (float)t / (float)maxDelta;
  float s = sinf((float)M_PI * 0.5f * x);
  float k = percent / 100.0f;
  return x + (s * s - x) * k;
}

// Move the axes from currentPose toward requested[]. Interpolates in
// microseconds (~0.1 deg) so a short axis glides alongside a long one instead
// of waiting between whole-degree steps. X/Y step when moveStepMs comes due,
// Z when zMoveStepMs does, so a mixed move lets each group land on its own
// schedule instead of pinning Z to the X/Y timeline (or vice versa).
void moveToAbsolute(const uint8_t* requested) {
  uint8_t pose[SERVO_COUNT];
  int16_t startUs[SERVO_COUNT], endUs[SERVO_COUNT];
  uint8_t ticksXY = 0, ticksZ = 0;
  for (uint8_t i = 0; i < SERVO_COUNT; i++) {
    pose[i] = constrain(requested[i], servoMin[i], servoMax[i]);
    startUs[i] = degToUs(currentPose[i]);
    endUs[i] = degToUs(pose[i]);
    uint8_t d = (uint8_t)abs((int16_t)pose[i] - (int16_t)currentPose[i]);
    if (i == AXIS_Z) ticksZ = d;
    else if (d > ticksXY) ticksXY = d;
  }
  if (!ticksXY && !ticksZ) return;

  // 1 ms wall clock: each group draws its next eased tick when its own period
  // comes due. easeRamp returns exactly 1.0 on a group's final tick, so every
  // axis lands exactly on its clamped target.
  uint8_t tickXY = 0, tickZ = 0;
  uint32_t elapsed = 0;
  while (tickXY < ticksXY || tickZ < ticksZ) {
    delay(1);
    elapsed++;
    if (tickXY < ticksXY && elapsed >= (uint32_t)(tickXY + 1) * moveStepMs) {
      tickXY++;
      float p = easeRamp(tickXY, ticksXY, easePercent);
      for (uint8_t i = 0; i < SERVO_COUNT; i++) {
        if (i == AXIS_Z || startUs[i] == endUs[i]) continue;
        int16_t us = startUs[i] + (int16_t)lroundf((endUs[i] - startUs[i]) * p);
        servos[i].writeMicroseconds(constrain(us, (int16_t)degToUs(servoMin[i]),
                                                  (int16_t)degToUs(servoMax[i])));
      }
    }
    if (tickZ < ticksZ && elapsed >= (uint32_t)(tickZ + 1) * zMoveStepMs) {
      tickZ++;
      float p = easeRamp(tickZ, ticksZ, zEasePercent);
      int16_t us = startUs[AXIS_Z]
        + (int16_t)lroundf((endUs[AXIS_Z] - startUs[AXIS_Z]) * p);
      servos[AXIS_Z].writeMicroseconds(constrain(us, (int16_t)degToUs(servoMin[AXIS_Z]),
                                                     (int16_t)degToUs(servoMax[AXIS_Z])));
    }
    discardIncoming();
  }
  for (uint8_t i = 0; i < SERVO_COUNT; i++) currentPose[i] = pose[i];
}

uint16_t clampMoveStepMs(uint16_t stepMs) {
  if (stepMs < MOVE_STEP_MS_MIN) return MOVE_STEP_MS_MIN;
  if (stepMs > MOVE_STEP_MS_MAX) return MOVE_STEP_MS_MAX;
  return stepMs;
}

// Jog one axis to an absolute angle via the same eased coordinated move
// word play uses, then report the landed pose so the app readout tracks it.
void jogServoTo(uint8_t idx, uint8_t deg) {
  if (deg < servoMin[idx]) deg = servoMin[idx];
  if (deg > servoMax[idx]) deg = servoMax[idx];
  if (deg == currentPose[idx]) return;
  uint8_t pose[SERVO_COUNT];
  for (uint8_t i = 0; i < SERVO_COUNT; i++) pose[i] = currentPose[i];
  pose[idx] = deg;
  moveToAbsolute(pose);
  notifyPose();
}

void notifyBytes(const uint8_t* bytes, uint8_t len) {
  unsigned long now = millis();
  unsigned long since = now - lastNotifyMs;  // wrap-safe by unsigned math
  if (since < NOTIFY_PACE_MS)
    delay(NOTIFY_PACE_MS - since);
  Serial.write(bytes, len);  // BLE module is on hardware Serial.
  lastNotifyMs = millis();
}

void notifyDone() {
  const uint8_t msg[] = { NOTIFY_MAGIC, NOTIFY_DONE };
  notifyBytes(msg, sizeof(msg));
}

void notifyRestLock() {
  const uint8_t msg[] = { NOTIFY_MAGIC, NOTIFY_REST_LOCK, (uint8_t)(restLocked ? 1 : 0) };
  notifyBytes(msg, sizeof(msg));
}

void notifyLimits(uint8_t servo) {
  uint8_t msg[5] = { NOTIFY_MAGIC, NOTIFY_LIMITS, servo, servoMin[servo], servoMax[servo] };
  notifyBytes(msg, sizeof(msg));
}

void notifyPose() {
  uint8_t msg[2 + SERVO_COUNT] = { NOTIFY_MAGIC, NOTIFY_POSE };
  for (uint8_t i = 0; i < SERVO_COUNT; i++) msg[2 + i] = currentPose[i];
  notifyBytes(msg, sizeof(msg));
}

void notifyPoseEntry(uint8_t cell) {
  // Every slot (cells and rest) reports its single 3-angle pose.
  const uint8_t* pose = (cell == REST_SLOT) ? restPose : cellPoses[cell];
  uint8_t msg[3 + SERVO_COUNT] = { NOTIFY_MAGIC, NOTIFY_POSE_ENTRY, cell };
  for (uint8_t i = 0; i < SERVO_COUNT; i++) msg[3 + i] = pose[i];
  notifyBytes(msg, sizeof(msg));
}

// ---------------------------------------------------------------------------

void loadPosesFromEeprom() {
  bool restSaved = EEPROM.read(EEPROM_REST_MAGIC_ADDR) == EEPROM_MAGIC;
  for (uint8_t s = 0; s < SERVO_COUNT; s++)
    restPose[s] = restSaved ? min(EEPROM.read(EEPROM_REST_BASE + s), (uint8_t)180) : REST_POSE_DEG[s];
  if (EEPROM.read(EEPROM_MAGIC_ADDR) != EEPROM_MAGIC) {
    for (uint8_t c = 0; c < CELL_COUNT; c++)
      for (uint8_t s = 0; s < SERVO_COUNT; s++)
        cellPoses[c][s] = FACTORY_POSES[c][s];
  } else {
    for (uint8_t c = 0; c < CELL_COUNT; c++)
      for (uint8_t s = 0; s < SERVO_COUNT; s++)
        cellPoses[c][s] = min(EEPROM.read(EEPROM_POSE_BASE + c * EEPROM_POSE_STRIDE + s), (uint8_t)180);
  }
  bool limitsSaved = EEPROM.read(EEPROM_LIMIT_MAGIC_ADDR) == EEPROM_MAGIC;
  for (uint8_t s = 0; s < SERVO_COUNT; s++) {
    uint8_t lo = limitsSaved ? min(EEPROM.read(EEPROM_LIMIT_BASE + 2 * s),     (uint8_t)180) : LIMIT_MIN_DEFAULT;
    uint8_t hi = limitsSaved ? min(EEPROM.read(EEPROM_LIMIT_BASE + 2 * s + 1), (uint8_t)180) : LIMIT_MAX_DEFAULT;
    if (lo > hi) { uint8_t tmp = lo; lo = hi; hi = tmp; }
    servoMin[s] = lo;
    servoMax[s] = hi;
  }
}

void savePosesToEeprom() {
  EEPROM.write(EEPROM_MAGIC_ADDR, EEPROM_MAGIC);
  for (uint8_t c = 0; c < CELL_COUNT; c++)
    for (uint8_t s = 0; s < SERVO_COUNT; s++)
      EEPROM.update(EEPROM_POSE_BASE + c * EEPROM_POSE_STRIDE + s, cellPoses[c][s]);
}

void saveRestToEeprom() {
  for (uint8_t s = 0; s < SERVO_COUNT; s++)
    EEPROM.write(EEPROM_REST_BASE + s, restPose[s]);
  EEPROM.write(EEPROM_REST_MAGIC_ADDR, EEPROM_MAGIC);
}

void saveLimitToEeprom(uint8_t servo) {
  EEPROM.write(EEPROM_LIMIT_BASE + 2 * servo,     servoMin[servo]);
  EEPROM.write(EEPROM_LIMIT_BASE + 2 * servo + 1, servoMax[servo]);
  EEPROM.write(EEPROM_LIMIT_MAGIC_ADDR, EEPROM_MAGIC);
}

// Move X and Y together; Z stays where it is.
void moveXY(const uint8_t* pose) {
  uint8_t target[SERVO_COUNT] = { pose[0], currentPose[AXIS_Z], pose[2] };
  moveToAbsolute(target);
}

// Move Z only (tap or lift), settling before and after so XY isn't still
// travelling when the stylus touches.
void moveZ(uint8_t z) {
  uint8_t target[SERVO_COUNT] = { currentPose[0], z, currentPose[2] };
  delay(zSettleMs);
  moveToAbsolute(target);
  delay(zSettleMs);
  discardIncoming();
}

// Pen-up target for a tap height: lift from the tap toward the rest pose's Z
// by at most zHoverDeg, never past the rest height. The board is flat, so any
// Z at least this high clears the tiles everywhere; lifting only this far
// skips the full-range crawl to the rest Z on every word.
uint8_t penUpZ(uint8_t tapZ) {
  int16_t rest = (int16_t)restPose[AXIS_Z];
  int16_t dirn = rest >= (int16_t)tapZ ? 1 : -1;
  int16_t lift = (int16_t)zHoverDeg;
  if (lift > abs(rest - (int16_t)tapZ)) lift = abs(rest - (int16_t)tapZ);
  return (uint8_t)constrain((int16_t)tapZ + dirn * lift, 0, 180);
}

// Lift to pen-up height above the target's tap depth, travel, then drop.
void hoverAndTap(const uint8_t* pose) {
  moveZ(penUpZ(pose[AXIS_Z]));
  moveXY(pose);
  moveZ(pose[AXIS_Z]);
}

// Pen up first, then X/Y home.
void goToRest() {
  moveZ(restPose[AXIS_Z]);
  moveXY(restPose);
}

void goToCell(uint8_t cell) {
  if (cell == REST_SLOT) { goToRest(); return; }
  if (cell >= CELL_COUNT) return;
  // GOTO targets the cell's one saved pose.
  hoverAndTap(cellPoses[cell]);
}

// playWordHuman: WORD_HUMAN. The app sends L absolute XYZ poses (one per
// cell visit) plus per-group rates (stepMs on X/Y, zStepMs on Z; 0 keeps Z
// matched to X/Y). Pen up, hover over the first cell, tap down, draw through
// the remaining cells (Z follows each cell's saved value), lift, and park at
// rest only if this is the last word of the set.
void playWordHuman(const uint8_t* poses, uint8_t count, uint16_t stepMs,
                   uint16_t zStepMs, bool park) {
  uint16_t savedStepMs = moveStepMs;
  uint16_t savedZStepMs = zMoveStepMs;
  moveStepMs = clampMoveStepMs(stepMs);
  zMoveStepMs = zStepMs ? clampMoveStepMs(zStepMs) : moveStepMs; // 0 = follow X/Y
  for (uint8_t i = 0; i < count && !restLocked; i++) {
    const uint8_t* pose = poses + (uint16_t)i * SERVO_COUNT;
    if (i == 0) hoverAndTap(pose);
    else moveToAbsolute(pose);
  }
  if (count) {
    if (restLocked || park) {
      goToRest();
    }
    else {
      // Pen up to hover height (not the full rest Z crawl), stay over the board.
      moveZ(penUpZ(poses[(uint16_t)(count - 1) * SERVO_COUNT + AXIS_Z]));
      hoverSince = millis();
    }
  }
  moveStepMs = savedStepMs;
  zMoveStepMs = savedZStepMs;
  notifyDone();
}

// ---------------------------------------------------------------------------

// Packet RX buffer. WORD_HUMAN is opcode + 5-byte header + 3 bytes/pose,
// [opcode][L][step][park][zStep] then the poses.
// 128 bytes allows up to 40 poses in one packet (6 + 40*3 = 126).
uint8_t buf[128];
uint8_t bufLen = 0;
unsigned long lastByteMs = 0;

// Packets that arrive while the arm is mid-move can't be serviced (moves block)
// and the 64-byte UART buffer overflows, silently dropping bytes. The parser
// then mis-frames the stream and treats payload bytes (cell indices, jog
// deltas) as opcodes, firing random JOG/GOTO/SAVE commands. Drop everything
// received during a move instead; the app gets DONE when the arm is ready.
void discardIncoming() {
  while (Serial.available()) Serial.read();
  bufLen = 0;
}

// Max gap between bytes of one packet before the partial buffer is dropped.
static const uint16_t PACKET_TIMEOUT_MS = 200;

// Total packet length for the opcode in buf[0], or 0 if not yet known / invalid.
uint8_t expectedPacketLen() {
  switch (buf[0]) {
    case PKT_REST:
    case PKT_POSE:
    case PKT_LIST: return 1;
    case PKT_JOG:  return 3;
    case PKT_GOTO: return 2;
    case PKT_MOVE: return (uint8_t)(1 + SERVO_COUNT);
    case PKT_SAVE:
      // Every slot carries a single 3-angle pose.
      return (uint8_t)(2 + SERVO_COUNT);
    case PKT_SET_MIN:
    case PKT_SET_MAX: return 3;
    case PKT_CONFIG: return 8;
    case PKT_WORD_HUMAN:
      if (bufLen < 2) return 0;
      // opcode + 4-byte header (L, stepMs, park, zStepMs) + 3 bytes/pose.
      {
        uint16_t total = (uint16_t)5 + (uint16_t)buf[1] * SERVO_COUNT;
        if (total > sizeof(buf)) return 0;
        return (uint8_t)total;
      }
    default: return 0;
  }
}

void handleByte(uint8_t b) {
  // The BLE module delivers a write as a byte stream on the UART, so packets
  // arrive one byte at a time: accumulate until the opcode's full length.
  unsigned long now = millis();
  if (bufLen && now - lastByteMs > PACKET_TIMEOUT_MS) bufLen = 0;  // stale partial
  lastByteMs = now;

  if (bufLen >= sizeof(buf)) bufLen = 0;
  buf[bufLen++] = b;
  uint8_t type = buf[0];

  uint8_t need = expectedPacketLen();
  if (need == 0) {
    // Unknown opcode or oversize packet: drop. A WORD_HUMAN header still
    // waiting for its length byte keeps buffering.
    if (type == PKT_WORD_HUMAN && bufLen < 2) return;
    // Resync hard on malformed/oversize packets so payload bytes cannot be
    // re-read as fresh opcodes.
    discardIncoming();
    return;
  }
  if (bufLen < need) return;

  // REST LOCK gate: while latched, only status queries are honored. Motion
  // and calibration commands are dropped so a stray web packet can't move the
  // arm while the operator has it parked by hand.
  if (restLocked && type != PKT_POSE && type != PKT_LIST) {
    bufLen = 0;
    return;
  }

  // Any new command ends the hover wait.
  if (type != PKT_CONFIG) hoverSince = 0;

  // Reject malformed payloads outright rather than acting on garbage.
  if (type == PKT_SAVE) {
    bool ok = buf[1] <= REST_SLOT;
    for (uint8_t s = 0; s < SERVO_COUNT; s++) ok = ok && buf[2 + s] <= 180;
    if (!ok) { bufLen = 0; return; }
  }

  switch (type) {
    case PKT_WORD_HUMAN:
      playWordHuman(buf + 5, buf[1], buf[2], buf[4], buf[3] != 0);
      break;
    case PKT_REST: goToRest(); notifyDone(); break;
    case PKT_JOG: {
      uint8_t servo = buf[1];
      int8_t delta = (int8_t)buf[2];
      if (servo < SERVO_COUNT) {
        int16_t next = (int16_t)currentPose[servo] + delta;
        if (next < (int16_t)servoMin[servo]) next = servoMin[servo];
        if (next > (int16_t)servoMax[servo]) next = servoMax[servo];
        // Do NOT pre-write currentPose here: moveToAbsolute eases FROM
        // currentPose TO the target, so writing the target first would zero
        // the delta and the jog would do nothing (the v0.7.3 jog-dead bug).
        jogServoTo(servo, (uint8_t)next);
      }
      break;
    }
    case PKT_POSE: notifyPose(); break;
    case PKT_CONFIG:
      easePercent = min(buf[1], (uint8_t)100);
      moveStepMs = clampMoveStepMs(buf[2]);
      zSettleMs = (uint16_t)buf[3] * 10;
      hoverTimeoutMs = (unsigned long)max(buf[4], (uint8_t)1) * 1000UL;
      zMoveStepMs = clampMoveStepMs(buf[5]);
      zEasePercent = min(buf[6], (uint8_t)100);
      zHoverDeg = min(buf[7], (uint8_t)180);
      break;
    case PKT_GOTO: goToCell(buf[1]); notifyDone(); break;
    case PKT_MOVE: {
      uint8_t pose[SERVO_COUNT];
      for (uint8_t i = 0; i < SERVO_COUNT; i++) pose[i] = min(buf[1 + i], (uint8_t)180);
      hoverAndTap(pose);
      notifyPose();
      notifyDone();
      break;
    }
    case PKT_SET_MIN:
    case PKT_SET_MAX: {
      uint8_t servo = buf[1];
      if (servo >= SERVO_COUNT) break;
      uint8_t deg = min(buf[2], (uint8_t)180);
      uint8_t lo = servoMin[servo], hi = servoMax[servo];
      if (buf[0] == PKT_SET_MIN) lo = deg; else hi = deg;
      if (lo > hi) { uint8_t tmp = lo; lo = hi; hi = tmp; }
      servoMin[servo] = lo;
      servoMax[servo] = hi;
      saveLimitToEeprom(servo);
      notifyLimits(servo);
      break;
    }
    case PKT_SAVE: {
      uint8_t cell = buf[1];
      if (cell == REST_SLOT) {
        for (uint8_t s = 0; s < SERVO_COUNT; s++) restPose[s] = buf[2 + s];
        saveRestToEeprom();
        notifyPoseEntry(cell);
      } else if (cell < CELL_COUNT) {
        for (uint8_t s = 0; s < SERVO_COUNT; s++)
          cellPoses[cell][s] = buf[2 + s];
        savePosesToEeprom();
        notifyPoseEntry(cell);
      }
      break;
    }
    case PKT_LIST:
      for (uint8_t c = 0; c <= REST_SLOT; c++) notifyPoseEntry(c);
      for (uint8_t s = 0; s < SERVO_COUNT; s++) notifyLimits(s);
      notifyRestLock();
      break;
  }
  bufLen = 0;
}

// ---------------------------------------------------------------------------

void pollRestButton() {
  uint8_t raw = digitalRead(PIN_BTN_REST);
  if (raw != btnLastRaw) {
    btnLastRaw = raw;
    btnLastChangeMs = millis();
    return;
  }
  if (raw == btnStable) return;
  if (millis() - btnLastChangeMs < BTN_DEBOUNCE_MS) return;

  // Debounced edge.
  btnStable = raw;
  if (btnStable != LOW) return;  // act on press (active low), ignore release.

  restLocked = !restLocked;
  hoverSince = 0;
  if (restLocked) {
    goToRest();
    DBG_PRINTLN(F("REST LOCK on: BLE motion commands ignored until button pressed again"));
  } else {
    DBG_PRINTLN(F("REST LOCK off: BLE commands enabled"));
  }
  notifyRestLock();
}

void beep() {
  tone(PIN_BUZZER, BEEP_FREQ_HZ, BEEP_MS);
}

// ---------------------------------------------------------------------------

void setup() {
  pinMode(PIN_BTN_REST, INPUT_PULLUP);
  pinMode(PIN_BUZZER, OUTPUT);

  Serial.begin(BLE_BAUD);
  if (USB_DEBUG) Serial.begin(USB_BAUD);  // only valid with BLE unplugged

  for (uint8_t i = 0; i < SERVO_COUNT; i++) {
    servos[i].attach(SERVO_PINS[i]);
    currentPose[i] = 90;
  }
  loadPosesFromEeprom();

  goToRest();
  delay(REST_TIMEOUT_MS);

  // Audible "BLE link is up" greeting. The module is already broadcasting by
  // the time setup() runs after reset, so a beep here means the firmware is
  // live and ready for the app's Connect.
  beep();
  DBG_PRINTLN(F("auto-words arm ready (Uno 6CH Knob Shield, BLE on hardware Serial)"));
}

void loop() {
  pollRestButton();
  while (Serial.available()) handleByte((uint8_t)Serial.read());
  // Next word never came (app closed, BLE dropped, playback stopped): park.
  if (hoverSince && !bufLen && millis() - hoverSince > hoverTimeoutMs) {
    hoverSince = 0;
    goToRest();
  }
}