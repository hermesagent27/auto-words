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
 *   shield ch3/D5 -> Z axis, stylus up/down    (a new MG90S)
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
 *   [0x01][L][i0..iN]           WORD       play a word path at MOVE_STEP_MS
 *   [0x08][L][stepMs][i0..iN]   WORD_TIMED play a word path with a per-degree
 *                                          interpolation delay of stepMs ms
 *                                          (uint8, clamped 5..200 below)
 *   [0x02]             REST   move to rest pose
 *   [0x03][servo][delta] JOG  jog one servo by int8 degrees
 *   [0x04]             POSE   report the current commanded servo pose
 *   [0x05][cell]       GOTO   move to the saved pose for one cell (0..15)
 *   [0x06][cell][s0..s2] SAVE persist the single 3-angle pose (tap point) of
 *                              one cell (0..15); the rest slot (16) keeps its
 *                              three-angle rest pose
 *   [0x07]             LIST   report all 16 saved poses plus the rest pose,
 *                              all per-axis limits, and current rest-lock state
 *   [0x0B][L][step][cMin][cMax][arc][x,y,z x L] WORD_HUMAN humanized play:
 *                              L ABSOLUTE poses (the app picks each one at the
 *                              cell's saved pose plus a small per-visit
 *                              nudge), every move eased with a
 *                              cubic in/out curve, a slight perpendicular
 *                              bow of `arc` degrees (uint8 signed) added
 *                              mid-move so no swipe is a straight line, and
 *                              a fresh random inter-tile pause drawn from
 *                              [cMin, cMax] ms per tile (wire values are
 *                              uint8, so the max on-wire pause is 255 ms).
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

// Motion timing. MOVE_STEP_MS is the default interpolation tick (ms per
// eased tick); WORD_TIMED/WORD_HUMAN can override it per word within
// MOVE_STEP_MS_MIN..MAX so the app's speed slider can't demand a rate the
// mechanics or the HM-10 link can't take.
static const uint16_t MOVE_STEP_MS      = 20;  // interpolation tick, default
static const uint16_t MOVE_STEP_MS_MIN  = 5;   // WORD_TIMED clamp floor
static const uint16_t MOVE_STEP_MS_MAX  = 200; // WORD_TIMED clamp ceiling
// Legacy constant-rate fallback (the old WORD / WORD_TIMED packets, and the
// pause used by GOTO); human play uses the per-word random band below.
static const uint16_t INTER_CELL_MS     = 120;
// Humanized per-tile pause band, clamp limits for the app-sent [cMin,cMax].
static const uint16_t CELL_PAUSE_MS_MIN = 20;
static const uint16_t CELL_PAUSE_MS_MAX = 255;
static const uint16_t TAP_DWELL_MS      = 80;  // dwell at final touch of a cell
static const uint16_t REST_TIMEOUT_MS   = 1500;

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

// Jog "kick": a 1-degree step is ~10 us of pulse width, which is inside the
// deadband / static friction of these servos, so single-degree jogs often
// don't move until later moves stack up. Each jog briefly overshoots past the
// target in the jog direction, then settles on the exact angle. Tune or set
// JOG_KICK_US to 0 to disable.
static const uint8_t  JOG_KICK_US = 25;
static const uint16_t JOG_KICK_MS = 50;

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

// Active interpolation tick: MOVE_STEP_MS unless the current WORD_TIMED play
// overrode it. Setup/jog/rest moves always use the default.
uint16_t moveStepMs = MOVE_STEP_MS;

enum PacketType : uint8_t {
  PKT_WORD = 0x01,
  PKT_REST = 0x02,
  PKT_JOG  = 0x03,
  PKT_POSE = 0x04,
  PKT_GOTO = 0x05,
  PKT_SAVE = 0x06,
  PKT_LIST = 0x07,
  PKT_WORD_TIMED = 0x08,
  PKT_WORD_HUMAN = 0x0B,
  PKT_SET_MIN = 0x09,
  PKT_SET_MAX = 0x0A,
  PKT_EASE = 0x0C,  // [0x0C][0|1] runtime easing toggle: 1 eased, 0 linear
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

void writeServo(uint8_t idx, uint8_t deg) {
  if (deg < servoMin[idx]) deg = servoMin[idx];
  if (deg > servoMax[idx]) deg = servoMax[idx];
  servos[idx].write(deg);
}

uint16_t degToUs(uint8_t deg) {
  return 544 + (uint32_t)deg * (2400 - 544) / 180;
}

// Forward declarations: jog uses moveToAbsolute and notifyPose, both defined later.
void moveToAbsolute(const uint8_t* pose, int8_t curveDeg);
void notifyPose();

void jogServoTo(uint8_t idx, uint8_t deg, int8_t dir) {
  // Respect the same hard min/max the pose writer uses, so jogging cannot
  // drive an axis past its configured limit.
  if (deg < servoMin[idx]) deg = servoMin[idx];
  if (deg > servoMax[idx]) deg = servoMax[idx];
  if (deg == currentPose[idx]) return;

  // Jog eases through moveToAbsolute like a word move does; a direct
  // writeMicroseconds slams at full servo speed and is the "jumpy" jog
  // Tristan flagged. The 1-degree deadband the old JOG_KICK forced through
  // does not apply here: an eased ramp writes one tick per degree, so the
  // servo is already moving by the time it would matter. The old pre-kick
  // pulse (absolute target + overshoot, BEFORE the eased start) would itself
  // slam from the current pose baseline, so it is gone; JOG_KICK_US/_MS are
  // kept only as a documented tuning spot if a future move needs them.
  (void)dir;
  uint8_t pose[SERVO_COUNT];
  for (uint8_t i = 0; i < SERVO_COUNT; i++) pose[i] = currentPose[i];
  pose[idx] = deg;
  moveToAbsolute(pose, 0);
  // Report the landed angles after every jog (tap or hold-tick) so the app's
  // live readout tracks the arm without the app having to time a POSE request
  // around the eased move. A hold sends one POSE per tick; NOTIFY_PACE_MS in
  // notifyBytes() spaces them so the HM-10 TX buffer doesn't drop bytes.
  notifyPose();
}

void writePose(const uint8_t* pose) {
  for (uint8_t i = 0; i < SERVO_COUNT; i++) {
    uint8_t clamped = pose[i];
    if (clamped < servoMin[i]) clamped = servoMin[i];
    if (clamped > servoMax[i]) clamped = servoMax[i];
    currentPose[i] = clamped;
    writeServo(i, clamped);
  }
}

// Packets that arrive while the arm is mid-move can't be serviced (moves block)
// and the 64-byte UART buffer overflows, silently dropping bytes. The parser
// then mis-frames the stream and treats payload bytes (cell indices, jog
// deltas) as opcodes, firing random JOG/GOTO/SAVE commands. Drop everything
// received during a move instead; the app gets DONE when the arm is ready.
extern uint8_t bufLen;
void discardIncoming() {
  while (Serial.available()) Serial.read();
  bufLen = 0;
}

// Cubic ease-in-out on a 0..512 fixed-point t. Human motion accelerates out
// of a stop and decelerates into the next stop; a constant-velocity (linear)
// drag is the bot tell. Domain: 0..255 = first half, 256..512 = second half.
// e = 4t^2/512 low, 512-2(512-t)^2/512 high; monotone 0 -> 512.
// v0.8.x bug: the mid branch (`>= 256`) evaluated to 256 at t=256 (should be
// 512), so progress folded back ~halfway through every move and the arm
// jerked BACK ~20 deg at mid-stroke on X and Y. Keep the input branch and
// the output value on the same half.
uint16_t easeInOut512(uint16_t t) {
  uint32_t x = t;
  if (x <= 256) return (uint16_t)((4 * x * x) >> 9);
  uint32_t y = 512 - x;
  return (uint16_t)(512 - ((2 * y * y) >> 9));
}

// Runtime easing switch (PKT_EASE). true = easeInOut512 per tick (default,
// human motion), false = constant-velocity linear ticks. Linear is the
// baseline-debug mode: with easing off and the bow off, the arm draws
// straight lines so a remaining jitter is hardware (deadband/backlash),
// not the curve.
bool motionEased = true;

// Plane-joint index the bow deflects. 0 here is X on the gantry (side-to-side
// bow while dragging fore-aft reads as hand tremor, not a rail move); Y and Z
// moves keep a straight line so lift-off and drop-in stay square. Must be
// declared before moveToAbsolute uses it.
static const uint8_t PLANE_BOW_SERVO = 0;

// Coordinated eased move with an optional curve bow. Every joint still starts
// and ends on the SAME tick (a 30-deg X move and a 4-deg Z move finish
// together), but per-tick progress runs through easeInOut512 so the stylus
// eases out of each tile and into the next instead of stepping at constant
// velocity. curveDeg adds a slight perpendicular deflection (a parabola
// peaking mid-move) to the two plane joints so no swipe is a straight line.
// Inrush stays bounded because the eased slope peaks at 2 deg/tick on the
// dominant joint only for one tick near mid-move.
void moveToAbsolute(const uint8_t* pose, int8_t curveDeg) {
  uint8_t start[SERVO_COUNT];
  uint8_t maxDelta = 0;
  for (uint8_t i = 0; i < SERVO_COUNT; i++) {
    start[i] = currentPose[i];
    uint8_t d = (uint8_t)abs((int16_t)pose[i] - (int16_t)currentPose[i]);
    if (d > maxDelta) maxDelta = d;
  }
  if (!maxDelta) return;

  // tick counters are 1-based so the final tick lands exactly on pose[].
  for (uint8_t t = 1; t <= maxDelta; t++) {
    // Eased progress of the WHOLE move, 0..512 fixed point (linear ticks when
    // motionEased is false for baseline debugging).
    uint16_t eased = motionEased
      ? easeInOut512((uint16_t)(((uint32_t)t << 9) / maxDelta))
      : (uint16_t)(((uint32_t)t << 9) / maxDelta);
    // Parabolic bow peaks at 1.0 mid-move, 0 at both ends: 4t(1-t), 0..256 fp.
    uint16_t bowFp = (uint16_t)(((uint32_t)t * (maxDelta - t) * 1024UL)
                                / ((uint32_t)maxDelta * maxDelta));
    int16_t bow = (int16_t)((curveDeg * (int32_t)bowFp) >> 8);
    for (uint8_t i = 0; i < SERVO_COUNT; i++) {
      int16_t delta = (int16_t)pose[i] - (int16_t)start[i];
      // eased/512 replaces the old linear t/maxDelta fraction.
      int16_t stepped = (int16_t)(((int32_t)delta * eased) >> 9);
      int16_t next = (int16_t)start[i] + stepped + (i == PLANE_BOW_SERVO && curveDeg ? bow : 0);
      if (delta > 0 && next > (int16_t)pose[i]) next = (int16_t)pose[i];
      if (delta < 0 && next < (int16_t)pose[i]) next = (int16_t)pose[i];
      if ((uint8_t)next != currentPose[i]) {
        currentPose[i] = (uint8_t)next;
        writeServo(i, currentPose[i]);
      }
    }
    delay(moveStepMs);
    discardIncoming();
  }
}

uint16_t clampMoveStepMs(uint16_t stepMs) {
  if (stepMs < MOVE_STEP_MS_MIN) return MOVE_STEP_MS_MIN;
  if (stepMs > MOVE_STEP_MS_MAX) return MOVE_STEP_MS_MAX;
  return stepMs;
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
      EEPROM.write(EEPROM_POSE_BASE + c * EEPROM_POSE_STRIDE + s, cellPoses[c][s]);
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

void goToRest() {
  moveToAbsolute(restPose, 0);
}

void goToCell(uint8_t cell) {
  if (cell == REST_SLOT) { goToRest(); return; }
  if (cell >= CELL_COUNT) return;
  // GOTO (and legacy WORD play) targets the cell's one saved pose.
  moveToAbsolute(cellPoses[cell], 0);
}

// playWord: legacy cell-index path (WORD, WORD_TIMED). Cells play through
// their single saved pose; humanized jittered play goes through
// playWordHuman below.
void playWord(const uint8_t* cells, uint8_t count, uint16_t stepMs) {
  // Snapshot per-word timing: a slider change mid-word mustn't alter the
  // in-flight rate, and word moves run at the per-word step delay.
  uint16_t savedStepMs = moveStepMs;
  moveStepMs = clampMoveStepMs(stepMs);

  if (!count) { moveStepMs = savedStepMs; notifyDone(); return; }
  for (uint8_t i = 0; i < count; i++) {
    // Bail mid-word if the operator slams the rest lock.
    if (restLocked) { goToRest(); moveStepMs = savedStepMs; notifyDone(); return; }
    uint8_t cell = cells[i];
    if (cell >= CELL_COUNT) continue;
    goToCell(cell);
    delay(INTER_CELL_MS);
  }
  delay(TAP_DWELL_MS);
  goToRest();
  moveStepMs = savedStepMs;
  notifyDone();
}

// playWordHuman: WORD_HUMAN. The app already turned each cell visit into an
// absolute XYZ pose (the cell's saved pose plus a small per-visit nudge), so
// this plays a list of poses; the human layer the
// firmware adds on top is the eased per-tick motion, a slight perpendicular
// bow (curve, signed degrees) on every segment so no swipe is a straight
// line, and a fresh uniform-random inter-tile pause inside [cellMinMs,
// cellMaxMs] drawn per tile. Random runs off a seed the app never controls
// (ISR jitter on an unconnected analog pin).
uint16_t randRange(uint16_t lo, uint16_t hi) {
  if (lo > hi) { uint16_t t = lo; lo = hi; hi = t; }
  if (lo < CELL_PAUSE_MS_MIN) lo = CELL_PAUSE_MS_MIN;
  if (hi > CELL_PAUSE_MS_MAX) hi = CELL_PAUSE_MS_MAX;
  if (lo >= hi) return lo;
  return lo + (uint16_t)(random((long)(hi - lo + 1)));
}

void playWordHuman(const uint8_t* poses, uint8_t count, uint16_t stepMs,
                   uint16_t cellMinMs, uint16_t cellMaxMs, int8_t curveDeg) {
  uint16_t savedStepMs = moveStepMs;
  moveStepMs = clampMoveStepMs(stepMs);

  if (!count) { moveStepMs = savedStepMs; notifyDone(); return; }
  for (uint8_t i = 0; i < count; i++) {
    if (restLocked) { goToRest(); moveStepMs = savedStepMs; notifyDone(); return; }
    // Baseline-debug: bow forced to 0 so swipes are straight lines while the
    // motion is being brought up. The old alternating-sign curve is disabled
    // here; reintroduce as an app packet field once the straight path is
    // verified clean, not before.
    moveToAbsolute(poses + (uint16_t)i * SERVO_COUNT, 0);
    if (i + 1 < count)
      delay(randRange(cellMinMs, cellMaxMs));
  }
  delay(TAP_DWELL_MS);
  goToRest();
  moveStepMs = savedStepMs;
  notifyDone();
}

// ---------------------------------------------------------------------------

// Packet RX buffer. WORD_HUMAN is opcode + 5-byte header + 3 bytes/pose.
// 128 bytes allows up to 40 poses in one packet (6 + 40*3 = 126).
uint8_t buf[128];
uint8_t bufLen = 0;
unsigned long lastByteMs = 0;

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
    case PKT_SAVE:
      // Every slot carries a single 3-angle pose.
      return (uint8_t)(2 + SERVO_COUNT);
    case PKT_SET_MIN:
    case PKT_SET_MAX: return 3;
    case PKT_EASE: return 2;
    case PKT_WORD:
      if (bufLen < 2) return 0;
      return (buf[1] > sizeof(buf) - 2) ? 0 : (uint8_t)(2 + buf[1]);
    case PKT_WORD_TIMED:
      if (bufLen < 2) return 0;
      // stepMs byte + L cell indices must still fit the buffer.
      return (buf[1] > sizeof(buf) - 3) ? 0 : (uint8_t)(3 + buf[1]);
    case PKT_WORD_HUMAN:
      if (bufLen < 2) return 0;
      // opcode + 5-byte header (L, stepMs, cellMin, cellMax, curve)
      // + 3 bytes per pose.
      {
        uint16_t total = (uint16_t)6 + (uint16_t)buf[1] * SERVO_COUNT;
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
    // Unknown opcode or oversize WORD: drop. A WORD-family header still
    // waiting for its length byte keeps buffering.
    if ((type == PKT_WORD || type == PKT_WORD_TIMED || type == PKT_WORD_HUMAN) && bufLen < 2) return;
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

  // Reject malformed payloads outright rather than acting on garbage.
  if (type == PKT_SAVE) {
    bool ok = buf[1] <= REST_SLOT;
    for (uint8_t s = 0; s < SERVO_COUNT; s++) ok = ok && buf[2 + s] <= 180;
    if (!ok) { bufLen = 0; return; }
  }

  switch (type) {
    case PKT_WORD: playWord(buf + 2, buf[1], MOVE_STEP_MS); break;
    case PKT_WORD_TIMED: playWord(buf + 3, buf[1], buf[2]); break;
    case PKT_WORD_HUMAN:
      playWordHuman(buf + 6, buf[1], buf[2], buf[3], buf[4], (int8_t)buf[5]);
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
        jogServoTo(servo, (uint8_t)next, delta > 0 ? 1 : (delta < 0 ? -1 : 0));
      }
      break;
    }
    case PKT_POSE: notifyPose(); break;
    case PKT_GOTO: goToCell(buf[1]); notifyDone(); break;
    case PKT_EASE:
      // Runtime easing toggle from the app settings panel. 1 = eased
      // (human cubic), 0 = linear (baseline debug). Immediate, no EEPROM.
      motionEased = buf[1] != 0;
      notifyDone();
      break;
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

  // Seed the human-random pool off an unconnected analog pin so boot-to-boot
  // timing jitter makes the inter-tile pauses and curve signs non-repeatable.
  randomSeed(analogRead(A3));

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
}
