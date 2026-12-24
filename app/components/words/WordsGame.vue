<script setup lang="ts">
import type { Point } from "~/utils/boardGeometry";
import type { ScoredWord, SuggestionMode, Tile } from "~/utils/solver";

import { readBoardAtCorners, warmupOcr } from "~/composables/useOcr";
import { CELL_COUNT, CELL_PAUSE_FIRMWARE_MAX, CELL_PAUSE_FIRMWARE_MIN, createArmBle, REST_SLOT, SERVO_COUNT } from "~/utils/armBle";
import { projectBoardPoint } from "~/utils/boardGeometry";
import { createBoardConsensus, createWordChangeMonitor, currentConfirmedBoard, hasEnoughReadableTiles } from "~/utils/consensus";
import { predictPathPosition, suggestedCombinations } from "~/utils/solver";

// Servo display labels; the atmega's servo indices 0..2 are the gantry axes
// X, Z, Y (wire order). The miniArm's base/shoulder/elbow/wrist joints are gone.
const SERVO_NAMES = ["X", "Z", "Y"];
// Calibrate panel renders rows in X, Y, Z order; wire order stays X, Z, Y.
// Each entry is the wire servo index for that row.
const SERVO_DISPLAY_ORDER: readonly number[] = [0, 2, 1];

const { trie, error: dictionaryError, load: loadWords, remove: removeWord } = useWordList();
const { videoEl, canvasEl, ready: cameraReady, error: cameraError, start: startCamera, stop: stopCamera, captureFrame } = useCamera();
const { error: ocrError, detectGrid } = useOcr();
const consensus = createBoardConsensus();
const snapshotEl = ref<HTMLCanvasElement | null>(null);
const stageEl = ref<HTMLElement | null>(null);
const frozen = ref<{ width: number; height: number } | null>(null);

const scanning = ref(false);
const processedSnapshots = ref(0);
const detection = ref<Point[] | null>(null);
const tiles = ref<Tile[][] | null>(null);
const selectedWords = ref<ScoredWord[]>([]);
const statusLine = ref("Starting…");
const lastSignature = ref("");
let scanTimer: ReturnType<typeof setInterval> | null = null;
let refreshTimer: ReturnType<typeof setTimeout> | null = null;
let playbackActive = false;
let refreshDue = false;
let revision = 0;
let working = false;
let pending: { frame: HTMLCanvasElement; revision: number } | null = null;
let monitor: ReturnType<typeof createWordChangeMonitor> | null = null;
// One scratch canvas reused across scan ticks: captureSnapshot draws the
// camera frame straight in at the scale detectGrid consumes, replacing the
// old fresh-canvas-per-tick plus detectGrid's own second downscale copy.
let scanCanvas: HTMLCanvasElement | null = null;
let scanContext: CanvasRenderingContext2D | null = null;

// ---------------------------------------------------------------------------
// Arm BLE state. The arm is the playback: instead of drawing/speaking each
// word, we send its cell sequence to the arm and wait for a "done" notify.

// Arm play speed. The Settings slider is 0..100% "motor speed"; internally
// that maps onto the per-word interpolation step delay the firmware honors:
// 100% = ARM_SPEED_FASTEST_STEP_MS (fastest safe slew), 0% =
// ARM_SPEED_SLOWEST_STEP_MS. A word in flight keeps its own rate.
const ARM_SPEED_SLOWEST_STEP_MS = 60;
const ARM_SPEED_FASTEST_STEP_MS = 10;
const ARM_SPEED_DEFAULT_PERCENT = 52; // 52% ~= the firmware's old 20 ms stock rate
const ARM_WORD_DELAY_STEP_MS = 50;

function speedPercentToStepMs(percent: number): number {
  const clamped = Math.min(100, Math.max(0, Math.round(percent)));
  return Math.round(ARM_SPEED_SLOWEST_STEP_MS + (ARM_SPEED_FASTEST_STEP_MS - ARM_SPEED_SLOWEST_STEP_MS) * (clamped / 100));
}
function stepMsToSpeedPercent(stepMs: number): number {
  return Math.round(100 * (stepMs - ARM_SPEED_SLOWEST_STEP_MS) / (ARM_SPEED_FASTEST_STEP_MS - ARM_SPEED_SLOWEST_STEP_MS));
}
const armSpeedPercent = ref(ARM_SPEED_DEFAULT_PERCENT);

// Motion shape toggle. true = firmware eases every move with the human cubic
// (default, anti-bot). false = constant-velocity linear ticks, the baseline
// debug mode for telling curve jitter from hardware deadband. Runtime-opcode
// (PKT_EASE), no reflash. Persisted; pushed to the firmware on connect.
const armMotionEased = ref(true);

const armStatus = ref<string>("unsupported");
const armError = ref<string | null>(null);
// True while the arm's physical red-button rest lock is latched. Firmware
// drops motion packets in this state, so the UI must surface it.
const armRestLocked = ref(false);

// ---------------------------------------------------------------------------
// Humanizing. The goal is that a watcher cannot tell the gantry from a person
// dragging a finger: the tapped point inside each tile is random per visit,
// every move eases in/out and bows slightly off a straight line, the pause
// between tiles and between words is a fresh random in its [min, max] band,
// and once every MISTAKE_EVERY_MIN..MAX words the app deliberately flubs one
// (a bogus random-tile swipe, or a mid-word wrong tile it has to backtrack).
// All four knobs live in Settings and persist in the settings cookie.

// Master switch. When false the arm gets straight, deterministic moves: no
// tap-point jitter, no curve bow, no random pauses (the min of each band is
// used), and no deliberate flubs. Picking randomly from the top 3 combinations is
// always on, independent of this switch.
const HUMANIZE = false;

// Inter-word delay band (ms): the pause after one word finishes and the arm
// parks at rest before the next word starts moving.
const INTER_WORD_DEFAULT_MIN = 600;
const INTER_WORD_DEFAULT_MAX = 1500;
const interWordMinMs = ref(INTER_WORD_DEFAULT_MIN);
const interWordMaxMs = ref(INTER_WORD_DEFAULT_MAX);

// Inter-tile delay band (ms): sent per word as [min, max]; the firmware draws
// a fresh uniform random in the band before moving to each next tile.
const INTER_TILE_DEFAULT_MIN = 60;
const INTER_TILE_DEFAULT_MAX = 220;
const interTileMinMs = ref(INTER_TILE_DEFAULT_MIN);
const interTileMaxMs = ref(INTER_TILE_DEFAULT_MAX);

// Deliberate flub frequency: after each clean word, the next flub lands this
// many words out, uniform in [MISTAKE_EVERY_MIN, MISTAKE_EVERY_MAX].
const MISTAKE_EVERY_MIN = 3;
const MISTAKE_EVERY_MAX = 7;
let wordsUntilMistake = 0; // initialized to a fresh roll on first send

// Slight off-straight bow added mid-segment by the firmware, signed degrees
// on the X axis. ~2 deg reads as hand tremor, not as a rig move.
const CURVE_DEG = HUMANIZE ? 2 : 0;

// Backlash deadband (deg): when an axis reverses direction the gear lash eats
// this much travel, so the commanded target is pushed this far further in the
// new direction. Each tile has about +/-10 deg of coverage, so it still lands.
const BACKLASH_DEG = 10;

function randInt(lo: number, hi: number): number {
  return lo + Math.floor(Math.random() * (hi - lo + 1));
}
function wait(ms: number): Promise<void> {
  return new Promise(resolve => setTimeout(resolve, ms));
}

/**
 * One queued arm move: either a word to PLAY (absolute XYZ poses, already
 * jittered inside each cell's calibrated range) or a PAUSE (waitMs).
 */
type ArmQueueItem
  = | { kind: "word"; stepMs: number; cellMinMs: number; cellMaxMs: number; curveDeg: number; poses: number[] }
    | { kind: "pause"; waitMs: number };
const armSendQueue: ArmQueueItem[] = [];
let armSending = false;
let armDoneTimeout: ReturnType<typeof setTimeout> | null = null;
const ARM_DONE_TIMEOUT_MIN_MS = 20000;
const ARM_DONE_TIMEOUT_MARGIN_MS = 5000;
const ARM_DONE_TIMEOUT_MAX_MS = 180000;
// Keep in sync with TAP_DWELL_MS in firmware/auto_words_arm.ino.
const ARM_FIRMWARE_TAP_DWELL_MS = 80;

const armBleSupported = ref(false);
const calibrateOpen = ref(false);
const calibrateCell = ref(0);
const jogSize = ref(1);
const calibLivePose = ref<number[] | null>(null);
const calibCapturedPose = ref<number[] | null>(null);
// Cells store a single 3-angle pose (the tap point; at play time the app
// nudges it by a few degrees per visit); the rest slot is 3 angles too.
// Populated by LIST on connect and mirrored up to /api/arm/poses for
// cross-device persistence.
const calibSavedPoses = ref<Record<number, number[]>>({});
// Hard per-axis travel limits shown in the Calibrate panel; the firmware owns
// these (EEPROM-backed) and pushes them on LIST/SET_MIN/SET_MAX.
const calibLimits = ref<Record<number, { min: number; max: number }>>({});

/**
 * The touch point for one visit of one cell: the cell's single saved pose
 * plus a fresh uniform-random nudge of ±2deg per axis (the tap is a point,
 * not an exact repeat). Returns null while no pose is saved; the rest slot
 * (16) returns null so callers only use this for real cells.
 */
function randomPoseInCellRange(cell: number): number[] | null {
  const pose = calibSavedPoses.value[cell];
  if (!pose || pose.length < SERVO_COUNT)
    return null;
  return [0, 1, 2].map(s => pose[s]! + (HUMANIZE ? randInt(-2, 2) : 0));
}
let capturePosePending = false;
let posesLoaded = false;
// GitHub is the source of truth for poses; the arm is pushed to match on connect.
const persistedPoses: Record<number, number[]> = {};
const armReportedPoses: Record<number, number[]> = {};
let posesLoadPromise: Promise<void> | null = null;
let posesSyncTimer: ReturnType<typeof setTimeout> | null = null;
let posesSyncInFlight = false;
let posesSyncPending = false;

function loadPersistedArmPoses(): Promise<void> {
  posesLoadPromise ??= (async () => {
    try {
      const res = await $fetch<{ poses?: Record<number, number[]> }>("/api/arm/poses");
      if (res?.poses && Object.keys(res.poses).length) {
        Object.assign(persistedPoses, res.poses);
        calibSavedPoses.value = { ...calibSavedPoses.value, ...res.poses };
      }
    }
    catch {
      // Offline/local mode is fine; the next firmware LIST will re-seed us.
    }
    posesLoaded = true;
  })();
  return posesLoadPromise;
}

const arm = createArmBle({
  onStatus: (status) => {
    armStatus.value = status;
    // Pulled the plug mid-lock? Without the arm there is no DONE to rescan
    // on, so fall back to the no-arm time-based refresh.
    if (status !== "connected" && frozen.value && !playbackActive && scanning.value)
      scheduleBoardRefresh();
  },
  onDone: () => {
    if (armDoneTimeout !== null)
      clearTimeout(armDoneTimeout);
    armDoneTimeout = null;
    void armSendNext();
  },
  onRestLock: (locked) => {
    armRestLocked.value = locked;
    if (locked) {
      stopJogHold();
      armError.value = "Rest lock is ON (red button on the arm). Press it again to re-enable commands.";
    }
    else {
      armError.value = null;
    }
  },
  onPose: (pose) => {
    // Live readout always tracks the arm. The Captured row only updates on an
    // explicit "Capture current pose" tap (see capturePose()); auto-overwriting
    // it on every POSE notify fought the user mid-jog and clobbered unsaved
    // poses back to the current values.
    calibLivePose.value = pose;
    if (capturePosePending) {
      capturePosePending = false;
      calibCapturedPose.value = [...pose];
    }
  },
  onPoseEntry: (cell, pose) => {
    armReportedPoses[cell] = pose;
    // Persisted poses win over whatever the arm reports until we've pushed them.
    if (persistedPoses[cell])
      return;
    calibSavedPoses.value = { ...calibSavedPoses.value, [cell]: pose };
    schedulePosesSync();
  },
  onLimits: (servo, min, max) => {
    calibLimits.value = { ...calibLimits.value, [servo]: { min, max } };
  },
  onError: message => (armError.value = message),
});

async function armSendNext(): Promise<void> {
  if (!armSending)
    return;
  const next = armSendQueue.shift();
  if (!next) {
    armSending = false;
    finishPlayback();
    return;
  }
  // Inter-word pause: the arm is parked at rest after the previous word; hold
  // for a fresh random in the [min, max] band, then move on to the next word.
  if (next.kind === "pause") {
    await wait(next.waitMs);
    void armSendNext();
    return;
  }
  try {
    await arm.send.wordHuman(next.stepMs, next.cellMinMs, next.cellMaxMs, next.curveDeg, next.poses);
    if (armDoneTimeout !== null)
      clearTimeout(armDoneTimeout);
    const timeoutMs = estimateWordTimeoutMs(next);
    armDoneTimeout = setTimeout(() => {
      armError.value = "Arm didn't acknowledge the last word in time — stopping playback to avoid desync";
      stopPlayback();
    }, timeoutMs);
  }
  catch (error: unknown) {
    armError.value = error instanceof Error ? error.message : String(error);
    armSending = false;
    finishPlayback();
  }
}

function currentCellIndices(word: ScoredWord, previous: ScoredWord[]): number[] {
  return predictPathPosition(word.path, previous.map(p => p.path))
    .map(step => step.row * 4 + step.col);
}

/**
 * Insert intermediate cell stops between far-apart cells so the miniArm's
 * stylus doesn't arc upward and lift off the screen during long joint-space
 * moves. The firmware plays every cell it's handed, so these via-points act
 * as low-altitude waypoints without any firmware change.
 *
 * Threshold: a Manhattan distance of 3 or more steps on the 4x4 grid gets a
 * midpoint. (Rows and cols are both 0..3, so max possible distance is 6.)
 */
function withViaPoints(cells: number[]): number[] {
  if (cells.length < 2)
    return [...cells];
  const result: number[] = [];
  for (let i = 0; i < cells.length; i++) {
    if (i > 0) {
      const prev = cells[i - 1]!;
      const curr = cells[i]!;
      const prevRow = Math.floor(prev / 4);
      const prevCol = prev % 4;
      const currRow = Math.floor(curr / 4);
      const currCol = curr % 4;
      const manhattan = Math.abs(prevRow - currRow) + Math.abs(prevCol - currCol);
      if (manhattan > 2) {
        const midRow = Math.round((prevRow + currRow) / 2);
        const midCol = Math.round((prevCol + currCol) / 2);
        result.push(midRow * 4 + midCol);
      }
    }
    result.push(cells[i]!);
  }
  return result;
}

// Write any GitHub-persisted pose the arm doesn't already hold into its EEPROM.
async function pushPersistedPosesToArm() {
  for (const [key, pose] of Object.entries(persistedPoses)) {
    const cell = Number(key);
    const reported = armReportedPoses[cell];
    if (reported && reported.length === pose.length && reported.every((v, i) => v === pose[i]))
      continue;
    await arm.send.savePose(cell, pose);
    await new Promise(resolve => setTimeout(resolve, 60));
  }
}

function schedulePosesSync() {
  if (!posesLoaded)
    return;
  if (posesSyncTimer !== null)
    clearTimeout(posesSyncTimer);
  posesSyncTimer = setTimeout(() => {
    posesSyncTimer = null;
    void syncArmPoses();
  }, 1500);
}

async function syncArmPoses() {
  if (posesSyncInFlight) {
    posesSyncPending = true;
    return;
  }
  posesSyncInFlight = true;
  try {
    await $fetch("/api/arm/poses", { method: "POST", body: { poses: calibSavedPoses.value } });
  }
  catch (error: unknown) {
    armError.value = error instanceof Error ? error.message : String(error);
  }
  finally {
    posesSyncInFlight = false;
    if (posesSyncPending) {
      posesSyncPending = false;
      schedulePosesSync();
    }
  }
}

const armConnected = computed(() => armStatus.value === "connected");

const armStatusLabel = computed(() => {
  if (armRestLocked.value && armStatus.value === "connected")
    return "Arm rest-locked (red button)";
  switch (armStatus.value) {
    case "connected": return "Arm connected";
    case "connecting": return "Connecting to arm…";
    case "disconnected": return "Arm not connected";
    default: return "No Web Bluetooth";
  }
});

const armStatusClass = computed(() => {
  if (armRestLocked.value && armStatus.value === "connected")
    return "badge-error";
  switch (armStatus.value) {
    case "connected": return "badge-success";
    case "connecting": return "badge-warning";
    default: return "badge-ghost";
  }
});

async function connectArm() {
  armError.value = null;
  await arm.connect();
  if (arm.connected) {
    await loadPersistedArmPoses();
    await arm.send.listPoses();
    await new Promise(resolve => setTimeout(resolve, 1000)); // let the LIST replies land
    try {
      await pushPersistedPosesToArm();
    }
    catch (error: unknown) {
      armError.value = error instanceof Error ? error.message : String(error);
    }
    // Populate the live readout on connect so the Calibrate panel shows angles
    // before any jog. LIST only fills the saved table, not calibLivePose.
    await arm.send.readPose();
    // Firmware resets to eased on every boot; re-assert the persisted choice
    // so a linear baseline survives an arm power cycle / reconnect.
    try {
      await arm.send.setEasing(armMotionEased.value);
    }
    catch (error: unknown) {
      armError.value = error instanceof Error ? error.message : String(error);
    }
  }
}

async function armRest() {
  armError.value = null;
  try {
    await arm.send.rest();
  }
  catch (error: unknown) {
    armError.value = error instanceof Error ? error.message : String(error);
  }
}

// Press-and-hold jogging: first jog fires on pointerdown, repeats while held
// (initial delay then fixed interval), and stops on release/leave/cancel.
// The firmware now emits a POSE report after EVERY jog (tap or hold-tick) the
// instant the eased move lands, so the live readout tracks the arm with no
// release-time readPose and no BLE round-trip guessing at the move duration.
const JOG_HOLD_DELAY_MS = 350;
const JOG_REPEAT_MS = 150;

let jogDelayTimer: ReturnType<typeof setTimeout> | null = null;
let jogRepeatTimer: ReturnType<typeof setInterval> | null = null;

async function jogServo(servo: number, delta: number, quiet = false) {
  try {
    await arm.send.jog(servo, delta, quiet);
    // The firmware reports POSE when each eased jog lands, so taps need no
    // explicit readPose to keep the live readout honest (see onPose).
  }
  catch (error: unknown) {
    armError.value = error instanceof Error ? error.message : String(error);
  }
}

async function capturePose() {
  // Ask for the current pose and capture it into the Captured row when the
  // POSE notify lands (onPose checks the pending flag). This is the ONLY
  // place Captured updates, so it can't be clobbered by hold-release reads.
  capturePosePending = true;
  try {
    await arm.send.readPose();
  }
  catch (error: unknown) {
    capturePosePending = false;
    armError.value = error instanceof Error ? error.message : String(error);
  }
}

// Send an app-set hard limit for one axis. value comes straight from the
// number input; the firmware swaps min/max out of order anyway, but we clamp
// to the 0..180 servo range here so a stray keystroke can't send garbage.
async function applyLimit(servo: number, kind: "min" | "max", value: number) {
  if (!armConnected.value || armRestLocked.value)
    return;
  armError.value = null;
  const deg = Math.max(0, Math.min(180, Math.round(Number(value))));
  if (!Number.isFinite(deg))
    return;
  try {
    if (kind === "min")
      await arm.send.setMin(servo, deg);
    else
      await arm.send.setMax(servo, deg);
  }
  catch (error: unknown) {
    armError.value = error instanceof Error ? error.message : String(error);
  }
}

function startJogHold(servo: number, delta: number) {
  if (!armConnected.value || armRestLocked.value)
    return;
  stopJogHold();
  void jogServo(servo, delta);
  jogDelayTimer = setTimeout(() => {
    jogDelayTimer = null;
    jogRepeatTimer = setInterval(() => {
      void jogServo(servo, delta, true);
    }, JOG_REPEAT_MS);
  }, JOG_HOLD_DELAY_MS);
}

function stopJogHold() {
  if (jogDelayTimer !== null)
    clearTimeout(jogDelayTimer);
  jogDelayTimer = null;
  if (jogRepeatTimer !== null)
    clearInterval(jogRepeatTimer);
  jogRepeatTimer = null;
}

function endJogHold() {
  // No release-time readPose: each jog tick already pushed its own POSE, so
  // the readout is current the moment the last eased tick lands.
  stopJogHold();
}

async function testGoToCell() {
  armError.value = null;
  try {
    await arm.send.goToPose(calibrateCell.value);
  }
  catch (error: unknown) {
    armError.value = error instanceof Error ? error.message : String(error);
  }
}

async function saveCellPose() {
  if (!calibCapturedPose.value) {
    armError.value = "Nothing captured yet. Jog the arm onto the cell, then Capture.";
    return;
  }
  const cell = calibrateCell.value;
  // One point per tile now: every slot (cells and the rest slot) saves the
  // plain 3-angle captured pose.
  const pose = calibCapturedPose.value.slice(0, SERVO_COUNT);
  if (pose.length < SERVO_COUNT)
    return;
  try {
    await arm.send.savePose(cell, pose);
    calibSavedPoses.value = { ...calibSavedPoses.value, [cell]: pose };
    persistedPoses[cell] = pose;
    armReportedPoses[cell] = pose;
    schedulePosesSync();
  }
  catch (error: unknown) {
    armError.value = error instanceof Error ? error.message : String(error);
  }
}

/**
 * Build the absolute XYZ pose list for one word's cell visit: every visited
 * cell becomes one [x,y,z] triple, the cell's single saved pose plus a small
 * per-visit nudge. Returns null if any cell has no saved pose yet.
 *
 * Inter-word pauses are inserted as { kind: "pause" } queue entries; the
 * firmware parks at rest between every pair of words, so a pause entry is
 * only emitted between two words, never before the first or after the last.
 */
function wordToPoseList(cells: number[]): number[] | null {
  const poses: number[] = [];
  // Each word starts from the rest pose, so travel direction is measured from it.
  const rest = calibSavedPoses.value[REST_SLOT];
  let prev: number[] | null = rest && rest.length >= SERVO_COUNT ? rest.slice(0, SERVO_COUNT).map(clampServoDeg) : null;
  const dirs = [0, 0, 0];
  for (const cell of cells) {
    const pose = randomPoseInCellRange(cell);
    if (!pose)
      return null;
    const basePose = pose.slice(0, SERVO_COUNT).map(clampServoDeg);
    const target = [...basePose];
    // Only X (0) and Y (2) have lash; Z (1, stylus up/down) is left alone.
    for (const s of [0, 2]) {
      const dir = prev ? Math.sign(basePose[s]! - prev[s]!) : 0;
      if (dir === 0)
        continue;
      // Compensate only on a reversal; same-direction moves are already engaged.
      if (dirs[s] !== 0 && dir !== dirs[s])
        target[s] = clampServoDeg(basePose[s]! + dir * BACKLASH_DEG);
      dirs[s] = dir;
    }
    prev = [...target];
    poses.push(...target);
  }
  return poses;
}

function clampServoDeg(value: number): number {
  return Math.max(0, Math.min(180, Math.round(value)));
}

function estimateWordTimeoutMs(item: Extract<ArmQueueItem, { kind: "word" }>): number {
  const poseCount = Math.floor(item.poses.length / SERVO_COUNT);
  if (!poseCount)
    return ARM_DONE_TIMEOUT_MIN_MS;
  const savedRest = calibSavedPoses.value[REST_SLOT];
  const rest = savedRest && savedRest.length >= SERVO_COUNT
    ? savedRest.slice(0, SERVO_COUNT).map(clampServoDeg)
    : [90, 90, 90];
  let totalMs = 0;
  let previous = [...rest];
  for (let i = 0; i < poseCount; i++) {
    const pose = [0, 1, 2].map(s => clampServoDeg(item.poses[i * SERVO_COUNT + s] ?? previous[s]!));
    const maxDelta = Math.max(...[0, 1, 2].map(s => Math.abs(pose[s]! - previous[s]!)));
    totalMs += maxDelta * item.stepMs;
    if (i + 1 < poseCount)
      totalMs += item.cellMaxMs;
    previous = pose;
  }
  const restDelta = Math.max(...[0, 1, 2].map(s => Math.abs(rest[s]! - previous[s]!)));
  totalMs += restDelta * item.stepMs + ARM_FIRMWARE_TAP_DWELL_MS;
  const predicted = Math.round(totalMs * 1.6) + ARM_DONE_TIMEOUT_MARGIN_MS;
  return Math.max(ARM_DONE_TIMEOUT_MIN_MS, Math.min(ARM_DONE_TIMEOUT_MAX_MS, predicted));
}

/**
 * Deliberate flub style A: swipe a bogus "word" of unrelated random tiles
 * (2..4 cells short, no repeats). It must not contain the real word and is
 * played as its own move so the game reads it as a mistyped try.
 */
function randomBogusSwipe(exclude: Set<number>): number[] | null {
  const len = randInt(2, 4);
  const cells: number[] = [];
  const used = new Set<number>(exclude);
  while (cells.length < len) {
    const cell = randInt(0, CELL_COUNT - 1);
    if (used.has(cell))
      continue;
    used.add(cell);
    cells.push(cell);
  }
  return cells;
}

/**
 * Deliberate flub style B: play the real word but, after a random early
 * letter, insert one wrong adjacent tile (a fat-finger), immediately swipe
 * back to unselect it, then resume the real word. Returns the full cell list
 * for the flubbed attempt; pairs in/out of the wrong tile cancel out.
 */
function withFatFingerBacktrack(cells: number[]): number[] {
  if (cells.length < 3)
    return [...cells];
  // Flub after letter 1..len-2 so the word visibly starts right, goes wrong,
  // and still completes.
  const flubAfter = randInt(1, cells.length - 2);
  const rightCell = cells[flubAfter]!;
  const prevRow = Math.floor(rightCell / 4);
  const prevCol = rightCell % 4;
  // Any adjacent tile that isn't already used in the word works as the wrong
  // pick; it must be adjacent to the letter just played (a believable slip).
  const candidates: number[] = [];
  const used = new Set(cells);
  for (let dr = -1; dr <= 1; dr++) {
    for (let dc = -1; dc <= 1; dc++) {
      if (!dr && !dc)
        continue;
      const r = prevRow + dr;
      const c = prevCol + dc;
      if (r < 0 || r > 3 || c < 0 || c > 3)
        continue;
      const cell = r * 4 + c;
      if (!used.has(cell))
        candidates.push(cell);
    }
  }
  const wrong = candidates.length ? candidates[randInt(0, candidates.length - 1)]! : null;
  if (wrong === null)
    return [...cells];
  // ...real prefix, wrong tile in, wrong tile back out, real word resumes.
  return [...cells.slice(0, flubAfter + 1), wrong, rightCell, ...cells.slice(flubAfter + 1)];
}

function sendWordsToArm() {
  if (!armConnected.value || !frozen.value || !selectedWords.value.length || armSending)
    return;
  if (armRestLocked.value) {
    armError.value = "Rest lock is ON (red button on the arm). Press it again to re-enable commands.";
    return;
  }
  armError.value = null;
  stopPlayback();

  // Every suggested word becomes one PLAY item; inter-word PAUSE items sit
  // between them. Deliberate flubs are extra PLAY items inserted before the
  // word they belong to, on the cadence rolled below.
  const stepMs = speedPercentToStepMs(armSpeedPercent.value);
  const cellMin = interTileMinMs.value;
  const cellMax = HUMANIZE ? interTileMaxMs.value : interTileMinMs.value;
  if (HUMANIZE && !wordsUntilMistake)
    wordsUntilMistake = randInt(MISTAKE_EVERY_MIN, MISTAKE_EVERY_MAX);

  const items: ArmQueueItem[] = [];
  const plannedWordCount = selectedWords.value.length;

  for (let index = 0; index < selectedWords.value.length; index++) {
    const word = selectedWords.value[index]!;
    const cells = withViaPoints(currentCellIndices(word, selectedWords.value.slice(0, index)));

    // Is THIS the word that gets flubbed? wordsUntilMistake counts REAL
    // words, not flub items, so a flub doesn't push the counter around.
    const flubThis = HUMANIZE && wordsUntilMistake <= 1;
    let playCells = cells;
    if (flubThis) {
      const style = randInt(0, 1); // style A (bogus swipe) or B (fat-finger)
      if (style === 0) {
        const used = new Set(cells);
        const bogus = randomBogusSwipe(used);
        if (bogus) {
          const poses = wordToPoseList(bogus);
          if (poses) {
            items.push({ kind: "word", stepMs, cellMinMs: cellMin, cellMaxMs: cellMax, curveDeg: CURVE_DEG, poses });
            // The bogus swipe is its own attempt, then the pause a person
            // takes after a mistyped try before starting the real word.
            items.push({ kind: "pause", waitMs: HUMANIZE ? randInt(interWordMinMs.value, interWordMaxMs.value) : interWordMinMs.value });
          }
        }
      }
      else {
        playCells = withFatFingerBacktrack(cells);
      }
      wordsUntilMistake = randInt(MISTAKE_EVERY_MIN, MISTAKE_EVERY_MAX);
    }
    else if (HUMANIZE) {
      wordsUntilMistake--;
    }

    const poses = wordToPoseList(playCells);
    if (!poses) {
      armError.value = "Uncalibrated cells in this word — save a pose for each cell first";
      stopPlayback();
      return;
    }
    items.push({ kind: "word", stepMs, cellMinMs: cellMin, cellMaxMs: cellMax, curveDeg: CURVE_DEG, poses });
    if (index < plannedWordCount - 1)
      items.push({ kind: "pause", waitMs: HUMANIZE ? randInt(interWordMinMs.value, interWordMaxMs.value) : interWordMinMs.value });
  }

  armSendQueue.push(...items);
  armSending = true;
  playbackActive = true;
  statusLine.value = `Sending ${plannedWordCount} word${plannedWordCount === 1 ? "" : "s"} to the arm…`;
  void armSendNext();
}

// ---------------------------------------------------------------------------

function finishPlayback() {
  playbackActive = false;
  if (refreshDue && frozen.value && scanning.value) {
    resetBoard();
    captureSnapshot();
  }
}

function stopPlayback() {
  armSendQueue.length = 0;
  armSending = false;
  if (armDoneTimeout !== null)
    clearTimeout(armDoneTimeout);
  armDoneTimeout = null;
  playbackActive = false;
}

function resetBoard() {
  clearRefreshTimer();
  stopPlayback();
  refreshDue = false;
  revision++;
  pending = null;
  consensus.reset();
  frozen.value = null;
  monitor = null;
  detection.value = null;
  tiles.value = null;
  selectedWords.value = [];
  lastSignature.value = "";
  statusLine.value = "Looking for board…";
}

function clearRefreshTimer() {
  if (refreshTimer !== null)
    clearTimeout(refreshTimer);
  refreshTimer = null;
}

function scheduleBoardRefresh() {
  clearRefreshTimer();
  refreshTimer = setTimeout(() => {
    refreshTimer = null;
    if (playbackActive) {
      refreshDue = true;
    }
    else {
      resetBoard();
      captureSnapshot();
    }
  }, 2500);
}

const settingsOpen = ref(false);

const SETTINGS_COOKIE = "words-settings-v1";
const COOKIE_MAX_AGE = "path=/; max-age=31536000; samesite=strict";

type PersistedSettings = {
  suggestion: SuggestionMode;
  camera: boolean;
  armSpeedPercent?: number;
  armMotionEased?: boolean;
  interWordMinMs?: number;
  interWordMaxMs?: number;
  interTileMinMs?: number;
  interTileMaxMs?: number;
  // Legacy (v0.5.x): the raw ms/deg slider value. Migrated to a percent on
  // read, then dropped on the next persist.
  armMoveStepMs?: number;
};

const suggestionMode = ref<SuggestionMode>("score");
const cameraWanted = ref(false);
let cameraStarted = false;

function readSettingsCookie(): PersistedSettings | null {
  try {
    const raw = document.cookie
      .split("; ")
      .find(row => row.startsWith(`${SETTINGS_COOKIE}=`))
      ?.split("=")[1];
    if (!raw)
      return null;
    const parsed = JSON.parse(decodeURIComponent(raw));
    const suggestion = parsed.suggestion === "longest" ? "longest" : "score";
    return {
      suggestion,
      camera: parsed.camera === true,
      armSpeedPercent: Number.isFinite(Number(parsed.armSpeedPercent))
        ? Math.min(100, Math.max(0, Math.round(Number(parsed.armSpeedPercent))))
        : undefined,
      armMotionEased: parsed.armMotionEased === false ? false : undefined,
      interWordMinMs: Number.isFinite(Number(parsed.interWordMinMs)) ? Math.max(ARM_WORD_DELAY_STEP_MS, Math.round(Number(parsed.interWordMinMs))) : undefined,
      interWordMaxMs: Number.isFinite(Number(parsed.interWordMaxMs)) ? Math.max(ARM_WORD_DELAY_STEP_MS, Math.round(Number(parsed.interWordMaxMs))) : undefined,
      interTileMinMs: Number.isFinite(Number(parsed.interTileMinMs))
        ? Math.min(CELL_PAUSE_FIRMWARE_MAX, Math.max(CELL_PAUSE_FIRMWARE_MIN, Math.round(Number(parsed.interTileMinMs))))
        : undefined,
      interTileMaxMs: Number.isFinite(Number(parsed.interTileMaxMs))
        ? Math.min(CELL_PAUSE_FIRMWARE_MAX, Math.max(CELL_PAUSE_FIRMWARE_MIN, Math.round(Number(parsed.interTileMaxMs))))
        : undefined,
      armMoveStepMs: Number.isFinite(Number(parsed.armMoveStepMs)) ? Math.round(Number(parsed.armMoveStepMs)) : undefined,
    };
  }
  catch {
    return null;
  }
}

function persistSettings() {
  const value = encodeURIComponent(JSON.stringify({
    suggestion: suggestionMode.value,
    camera: cameraWanted.value,
    armSpeedPercent: armSpeedPercent.value,
    armMotionEased: armMotionEased.value,
    interWordMinMs: interWordMinMs.value,
    interWordMaxMs: interWordMaxMs.value,
    interTileMinMs: interTileMinMs.value,
    interTileMaxMs: interTileMaxMs.value,
  } satisfies Record<string, number | string | boolean>));
  document.cookie = `${SETTINGS_COOKIE}=${value}; ${COOKIE_MAX_AGE}`;
}

const wordToRemove = ref("");

// Arm play-speed slider (0..100%). Every change persists so the next word
// queue goes out at this rate; the in-flight word (if any) keeps its own
// speed since the firmware snapshots it per packet.
function applyArmSpeedPercent(value: number) {
  armSpeedPercent.value = Math.min(100, Math.max(0, Math.round(value)));
  persistSettings();
}

// Motion easing toggle. Persists immediately; pushes to the firmware live
// when connected so the very next move uses the new curve (or linear).
async function applyArmMotionEased(eased: boolean) {
  armMotionEased.value = eased;
  persistSettings();
  if (!arm.connected)
    return;
  try {
    await arm.send.setEasing(eased);
  }
  catch (error: unknown) {
    armError.value = error instanceof Error ? error.message : String(error);
  }
}

// Humanizing timing bands. Each clamps min <= max so a stale slider pair
// can't send an inverted band to the firmware.
function applyInterWordMin(value: number) {
  interWordMinMs.value = Math.max(ARM_WORD_DELAY_STEP_MS, Math.round(value));
  if (interWordMaxMs.value < interWordMinMs.value)
    interWordMaxMs.value = interWordMinMs.value;
  persistSettings();
}
function applyInterWordMax(value: number) {
  interWordMaxMs.value = Math.max(ARM_WORD_DELAY_STEP_MS, Math.round(value));
  if (interWordMinMs.value > interWordMaxMs.value)
    interWordMinMs.value = interWordMaxMs.value;
  persistSettings();
}
function applyInterTileMin(value: number) {
  interTileMinMs.value = Math.min(CELL_PAUSE_FIRMWARE_MAX, Math.max(CELL_PAUSE_FIRMWARE_MIN, Math.round(value)));
  if (interTileMaxMs.value < interTileMinMs.value)
    interTileMaxMs.value = interTileMinMs.value;
  persistSettings();
}
function applyInterTileMax(value: number) {
  interTileMaxMs.value = Math.min(CELL_PAUSE_FIRMWARE_MAX, Math.max(CELL_PAUSE_FIRMWARE_MIN, Math.round(value)));
  if (interTileMinMs.value > interTileMaxMs.value)
    interTileMinMs.value = interTileMaxMs.value;
  persistSettings();
}

const removingWord = ref(false);
const removeWordMessage = ref<string | null>(null);

async function submitRemoveWord() {
  const word = wordToRemove.value.trim().toLowerCase();
  if (!word || removingWord.value)
    return;
  removingWord.value = true;
  removeWordMessage.value = null;
  try {
    const result = await removeWord(word);
    removeWordMessage.value = result.persisted === "github"
      ? `Removed "${word}" from the dictionary.`
      : (result.message ?? `Removed "${word}" for this session.`);
    if (result.removed) {
      wordToRemove.value = "";
      lastSignature.value = "";
      if (tiles.value) {
        solveCurrent(tiles.value);
        if (frozen.value && selectedWords.value.length) {
          monitor = createWordChangeMonitor(tiles.value, selectedWords.value);
        }
        else if (frozen.value) {
          resetBoard();
          captureSnapshot();
        }
      }
    }
  }
  finally {
    removingWord.value = false;
  }
}

function solveCurrent(board: Tile[][]) {
  tiles.value = board;
  if (!trie.value)
    return;
  const signature = board.flat().map(tile => tile.letter).join("|");
  if (signature === lastSignature.value)
    return;
  lastSignature.value = signature;
  selectedWords.value = pickRandomTopCombination(board, suggestionMode.value);
}

/**
 * Humanized word selection: instead of always playing the single best
 * scoring combination, ask the solver for its top 3 DISTINCT playable
 * combinations and pick one uniformly at random per board lock. A person
 * does not find the optimal play every game; cycling the top few keeps the
 * play pattern from being a fingerprint.
 */
function pickRandomTopCombination(board: Tile[][], mode: SuggestionMode): ScoredWord[] {
  if (!trie.value)
    return [];
  const combos = suggestedCombinations(board, trie.value, mode, 3);
  if (!combos.length)
    return [];
  return combos[randInt(0, combos.length - 1)]!.slice(0, 4);
}

function applySuggestionMode(mode: SuggestionMode) {
  suggestionMode.value = mode;
  persistSettings();
  if (!tiles.value || !trie.value)
    return;
  selectedWords.value = pickRandomTopCombination(tiles.value, mode);
  if (frozen.value && selectedWords.value.length) {
    monitor = createWordChangeMonitor(tiles.value, selectedWords.value);
  }
}

/**
 * Draw every suggested word over the locked snapshot, projected through the
 * same detection corners and gravity the solver used. Display-only in
 * auto-words: the arm is the real playback, these are just a visual check
 * that the solved paths look right before sending.
 */
const paths = computed(() => {
  if (!detection.value || !tiles.value)
    return [];
  const corners = detection.value;
  return selectedWords.value.map((word, index) =>
    predictPathPosition(word.path, selectedWords.value.slice(0, index).map(previous => previous.path))
      .map(step => projectBoardPoint(corners, (step.col + 0.5) / 4, (step.row + 0.5) / 4)));
});

const colors = ["#ef4444", "#facc15", "#16a34a", "#3b82f6"];
const fallbackColor = "#000000";

function colorAt(index: number): string {
  return colors[index] ?? fallbackColor;
}

/**
 * Zoom the stage so the detected board's bounding box fills the view while
 * the board stays fully visible (contain). The same style is applied to the
 * video, the locked snapshot, and the SVG overlay (all absolute inset-0 with
 * "meet"), so a shared centered scale keeps lines pixel-perfect on the board.
 * Translation is rounded to whole CSS pixels so video/canvas/SVG can't drift
 * apart by fractional anti-aliasing. Changes are smoothed with a deadband and
 * eased transitions to keep the live feed from jittering during scanning.
 */
const ZOOM_MARGIN = 1.08;
const ZOOM_MAX_SCALE = 4;

type ZoomTarget = { scale: number; ratioX: number; ratioY: number };
const zoomCurrent = ref<ZoomTarget | null>(null);
const zoomStyle = ref("scale(1)");
let zoomAnimation: number | null = null;
let zoomFrom: { target: ZoomTarget; started: number } | null = null;

const zoomEaseMs = 260;

function clamp(value: number, min: number, max: number): number {
  return Math.min(max, Math.max(min, value));
}

function cancelZoomAnimation() {
  if (zoomAnimation !== null)
    cancelAnimationFrame(zoomAnimation);
  zoomAnimation = null;
  zoomFrom = null;
}

function renderZoom(target: ZoomTarget) {
  const container = stageEl.value;
  const frame = canvasEl.value;
  if (!container || !frame || !frame.width || !frame.height) {
    zoomStyle.value = "scale(1)";
    return;
  }
  const fit = Math.min(container.clientWidth / frame.width, container.clientHeight / frame.height);
  if (!fit) {
    zoomStyle.value = "scale(1)";
    return;
  }
  const viewW = container.clientWidth / fit;
  const viewH = container.clientHeight / fit;
  const scale = target.scale;
  const maxOffsetX = Math.max(0, (frame.width * scale - viewW) / 2);
  const maxOffsetY = Math.max(0, (frame.height * scale - viewH) / 2);
  const offsetX = clamp(target.ratioX * frame.width * scale - (frame.width * scale) / 2, -maxOffsetX, maxOffsetX);
  const offsetY = clamp(target.ratioY * frame.height * scale - (frame.height * scale) / 2, -maxOffsetY, maxOffsetY);
  const tx = Math.round((-offsetX) * fit);
  const ty = Math.round((-offsetY) * fit);
  const s = Math.round(scale * 1000) / 1000;
  zoomStyle.value = tx === 0 && ty === 0 && s === 1 ? "scale(1)" : `translate(${tx}px, ${ty}px) scale(${s})`;
}

function computeZoomTarget(): ZoomTarget | null {
  const frame = canvasEl.value;
  if (!detection.value || !frame || !frame.width || !frame.height)
    return null;
  const xs = detection.value.map(p => p.x);
  const ys = detection.value.map(p => p.y);
  const boxW = Math.max(...xs) - Math.min(...xs);
  const boxH = Math.max(...ys) - Math.min(...ys);
  if (boxW <= 0 || boxH <= 0)
    return null;
  const container = stageEl.value;
  if (!container || !container.clientWidth || !container.clientHeight)
    return null;
  const fit = Math.min(container.clientWidth / frame.width, container.clientHeight / frame.height);
  if (!fit)
    return null;
  const viewW = container.clientWidth / fit;
  const viewH = container.clientHeight / fit;
  const scale = clamp(Math.min(viewW / (boxW * ZOOM_MARGIN), viewH / (boxH * ZOOM_MARGIN)), 1, ZOOM_MAX_SCALE);
  return {
    scale,
    ratioX: (Math.min(...xs) + boxW / 2) / frame.width,
    ratioY: (Math.min(...ys) + boxH / 2) / frame.height,
  };
}

function easeInOut(t: number): number {
  return t < 0.5 ? 2 * t * t : -1 + (4 - 2 * t) * t;
}

function animateZoom(from: ZoomTarget, to: ZoomTarget) {
  cancelZoomAnimation();
  const started = performance.now();
  zoomFrom = { target: from, started };
  const step = (now: number) => {
    const progress = clamp((now - started) / zoomEaseMs, 0, 1);
    const eased = easeInOut(progress);
    zoomCurrent.value = {
      scale: from.scale + (to.scale - from.scale) * eased,
      ratioX: from.ratioX + (to.ratioX - from.ratioX) * eased,
      ratioY: from.ratioY + (to.ratioY - from.ratioY) * eased,
    };
    renderZoom(zoomCurrent.value);
    if (progress < 1) {
      zoomAnimation = requestAnimationFrame(step);
    }
    else {
      zoomAnimation = null;
      zoomFrom = null;
    }
  };
  zoomAnimation = requestAnimationFrame(step);
}

watch([detection, frozen], () => {
  const target = computeZoomTarget();
  if (!target) {
    cancelZoomAnimation();
    zoomCurrent.value = null;
    renderZoom({ scale: 1, ratioX: 0.5, ratioY: 0.5 });
    return;
  }
  const current = zoomCurrent.value;
  if (!current) {
    zoomCurrent.value = target;
    renderZoom(target);
    return;
  }
  // Deadband: ignore sub-percent jitter once settled; ease toward real moves.
  if (Math.abs(target.scale - current.scale) / current.scale < 0.01
    && Math.abs(target.ratioX - current.ratioX) < 0.005
    && Math.abs(target.ratioY - current.ratioY) < 0.005
    && !zoomFrom) {
    return;
  }
  if (frozen.value) {
    // Snap instantly on lock so the frozen frame never drifts.
    cancelZoomAnimation();
    zoomCurrent.value = target;
    renderZoom(target);
    return;
  }
  animateZoom({ ...current }, target);
}, { deep: true });

let zoomResizeObserver: ResizeObserver | null = null;

onMounted(() => {
  if (stageEl.value) {
    zoomResizeObserver = new ResizeObserver(() => renderZoom(zoomCurrent.value ?? { scale: 1, ratioX: 0.5, ratioY: 0.5 }));
    zoomResizeObserver.observe(stageEl.value);
  }
});

onUnmounted(() => {
  cancelZoomAnimation();
  zoomResizeObserver?.disconnect();
  zoomResizeObserver = null;
});

function lockSnapshot(frame: HTMLCanvasElement, board: Tile[][]) {
  const canvas = snapshotEl.value;
  if (!canvas) {
    statusLine.value = "Unable to display snapshot";
    return;
  }
  canvas.width = frame.width;
  canvas.height = frame.height;
  const context = canvas.getContext("2d");
  if (!context) {
    statusLine.value = "Unable to display snapshot";
    return;
  }
  context.drawImage(frame, 0, 0);
  frozen.value = { width: frame.width, height: frame.height };
  monitor = createWordChangeMonitor(board, selectedWords.value);
  if (armConnected.value) {
    // Arm connected: the board stays locked until the gantry plays every word
    // and parks at rest off the phone; finishPlayback() re-scans then, so the
    // stylus never blocks the camera mid-word. No time-based refresh in this
    // mode — the arm's DONE is the refresh signal.
    statusLine.value = "Board locked — playing on the arm, will rescan when it parks";
    sendWordsToArm();
  }
  else {
    statusLine.value = selectedWords.value.length > 2
      ? "Board locked — refreshing shortly or when a suggested word changes"
      : `Board locked — refreshing shortly (0/${selectedWords.value.length} suggested words changed)`;
    scheduleBoardRefresh();
  }
}

function startScanning() {
  if (scanTimer)
    return;
  scanning.value = true;
  scanTimer = setInterval(captureSnapshot, 250);
  if (frozen.value && !armConnected.value)
    scheduleBoardRefresh();
}

function stopScanning() {
  if (scanTimer)
    clearInterval(scanTimer);
  scanTimer = null;
  clearRefreshTimer();
  refreshDue = false;
  scanning.value = false;
  revision++;
  pending = null;
}

function captureSnapshot() {
  if (!cameraReady.value)
    return;
  // Nothing to do while the arm is being sent words: the board is a frozen
  // snapshot on screen anyway and scanning resumes once the queue drains.
  if (playbackActive)
    return;
  const source = captureFrame();
  if (!source)
    return;
  // Downscale straight into the reused scan canvas — detectGrid only ever
  // works at <=1600px, and processSnapshots+lockSnapshot run synchronously
  // after each tick, before the next tick can overwrite the buffer.
  const scale = Math.min(1, 1600 / Math.max(source.width, source.height));
  const width = Math.round(source.width * scale);
  const height = Math.round(source.height * scale);
  if (!width || !height)
    return;
  if (!scanCanvas)
    scanCanvas = document.createElement("canvas");
  if (scanCanvas.width !== width || scanCanvas.height !== height) {
    scanCanvas.width = width;
    scanCanvas.height = height;
    scanContext = null;
  }
  scanContext ??= scanCanvas.getContext("2d");
  if (!scanContext) {
    statusLine.value = "Unable to capture snapshot";
    return;
  }
  scanContext.drawImage(source, 0, 0, width, height);
  pending = { frame: scanCanvas, revision };
  void processSnapshots();
}

async function processSnapshots() {
  if (working)
    return;
  working = true;
  try {
    while (pending) {
      const snapshot: { frame: HTMLCanvasElement; revision: number } = pending;
      pending = null;
      // Locked fast path: warp straight through the trusted corners from the
      // current lock instead of re-running the ~300-500ms contour pass every
      // tick. Falls back to full detection when the locked read comes back
      // obstructed or disagrees with the committed board (i.e. the board
      // moved or the user's hand is in the way).
      let result: Awaited<ReturnType<typeof detectGrid>> = null;
      if (frozen.value && detection.value) {
        const fast = await readBoardAtCorners(snapshot.frame, detection.value);
        if (fast && !fast.obstructed) {
          const lockedFlat = tiles.value?.flat().map(tile => tile.letter) ?? [];
          const agreed = fast.tiles.flat().every((tile, index) =>
            !lockedFlat[index] || tile.letter === lockedFlat[index]);
          if (agreed)
            result = fast;
        }
        // Contour re-verify every ~2s while locked so a board nudged JUST far
        // enough to keep letters readable (but shifted off the overlay) still
        // refreshes the corners instead of drifting forever.
        if (!result && processedSnapshots.value % 8 !== 0) {
          consensus.interrupt();
          statusLine.value = "Re-finding board…";
          continue;
        }
      }
      result ??= await detectGrid(snapshot.frame);
      if (snapshot.revision !== revision)
        continue;
      processedSnapshots.value++;
      if (!result) {
        consensus.reset();
        if (frozen.value) {
          statusLine.value = ocrError.value ? "Scan failed — keeping snapshot" : "Board not visible — keeping snapshot";
          continue;
        }
        tiles.value = null;
        selectedWords.value = [];
        lastSignature.value = "";
        detection.value = null;
        statusLine.value = ocrError.value ? "Scan failed" : "Board not visible";
        continue;
      }
      if (result.obstructed) {
        consensus.interrupt();
        statusLine.value = frozen.value ? "Board obstructed — keeping snapshot" : "Board obstructed — waiting for a clear view";
        continue;
      }
      if (frozen.value && !hasEnoughReadableTiles(result.tiles)) {
        consensus.interrupt();
        statusLine.value = "Waiting for a clear, readable board — keeping snapshot";
        continue;
      }
      let board = consensus.update(result.tiles);
      if (monitor) {
        const progress = monitor.update(board, result.tiles);
        if (!progress.complete) {
          statusLine.value = armConnected.value
            ? "Board locked — playing on the arm, will rescan when it parks"
            : (progress.total > 2
                ? "Board locked — refreshing shortly or when a suggested word changes"
                : `Board locked — refreshing shortly (${progress.count}/${progress.total} suggested words changed)`);
          continue;
        }
        clearRefreshTimer();
        refreshDue = false;
        stopPlayback();
        monitor = null;
        frozen.value = null;
        consensus.reset();
        board = consensus.update(result.tiles);
      }
      detection.value = result.corners;
      const currentBoard = currentConfirmedBoard(board, result.tiles);
      solveCurrent(currentBoard);
      const count = currentBoard.flat().filter(tile => tile.letter).length;
      statusLine.value = `Reading board: ${count}/16 confirmed`;
      if (hasEnoughReadableTiles(currentBoard) && selectedWords.value.length)
        lockSnapshot(snapshot.frame, currentBoard);
    }
  }
  finally {
    working = false;
  }
}

function visibilityChanged() {
  if (document.hidden)
    stopScanning();
  else
    startScanning();
}

onMounted(async () => {
  // Warm the OpenCV WASM and Tesseract pool while the user deals with the
  // camera permission prompt, then pin one worker's canvas in memory.
  warmupOcr();
  scanCanvas = document.createElement("canvas");
  armBleSupported.value = arm.isSupported();
  if (armBleSupported.value)
    armStatus.value = "disconnected";
  void loadPersistedArmPoses();
  // Migrate from the legacy single-purpose suggestion cookie.
  if (document.cookie.includes("words-suggestion-mode="))
    document.cookie = "words-suggestion-mode=; path=/; max-age=0";
  const saved = readSettingsCookie();
  suggestionMode.value = saved?.suggestion ?? "score";
  cameraWanted.value = saved?.camera === true;
  // Speed: prefer the new 0..100% setting; fall back to migrating the legacy
  // raw ms/deg value once, else the default.
  if (saved?.armSpeedPercent !== undefined) {
    armSpeedPercent.value = saved.armSpeedPercent;
  }
  else if (saved?.armMoveStepMs !== undefined) {
    armSpeedPercent.value = stepMsToSpeedPercent(
      Math.min(ARM_SPEED_SLOWEST_STEP_MS, Math.max(ARM_SPEED_FASTEST_STEP_MS, saved.armMoveStepMs)),
    );
  }
  else {
    armSpeedPercent.value = ARM_SPEED_DEFAULT_PERCENT;
  }
  interWordMinMs.value = saved?.interWordMinMs ?? INTER_WORD_DEFAULT_MIN;
  interWordMaxMs.value = saved?.interWordMaxMs ?? INTER_WORD_DEFAULT_MAX;
  interTileMinMs.value = saved?.interTileMinMs ?? INTER_TILE_DEFAULT_MIN;
  interTileMaxMs.value = saved?.interTileMaxMs ?? INTER_TILE_DEFAULT_MAX;
  // Easing defaults ON (human motion); only an explicit false in the cookie
  // switches to linear baseline.
  armMotionEased.value = saved?.armMotionEased !== false;
  if (!cameraWanted.value) {
    statusLine.value = "Tap the camera button to start the camera";
  }
  else if (typeof navigator.permissions?.query === "function") {
    try {
      const result = await navigator.permissions.query({ name: "camera" as PermissionName });
      if (result.state !== "granted")
        statusLine.value = "Tap anywhere once to restart the camera";
    }
    catch {
      // Permissions API unavailable; camera start is attempted on first tap.
    }
  }
  document.addEventListener("visibilitychange", visibilityChanged);
  await loadWords();
  if (cameraWanted.value)
    void startCameraOnce();
  else
    startScanning();
});

async function startCameraOnce(): Promise<boolean> {
  if (cameraStarted)
    return cameraReady.value;
  cameraStarted = true;
  await startCamera();
  if (cameraReady.value) {
    cameraWanted.value = true;
    persistSettings();
    startScanning();
    return true;
  }
  cameraStarted = false;
  statusLine.value = "Camera blocked — tap anywhere to retry";
  return false;
}

function handleStagePointerDown() {
  if (cameraWanted.value && !cameraReady.value)
    void startCameraOnce();
}

function toggleCamera() {
  if (cameraWanted.value) {
    cameraWanted.value = false;
    persistSettings();
    stopPlayback();
    stopScanning();
    stopCamera();
    resetBoard();
    statusLine.value = "Camera off — tap the camera button to start the camera";
  }
  else {
    cameraWanted.value = true;
    persistSettings();
    void startCameraOnce();
  }
}

onUnmounted(() => {
  stopPlayback();
  stopJogHold();
  document.removeEventListener("visibilitychange", visibilityChanged);
  stopScanning();
  stopCamera();
});

const servoNames = SERVO_NAMES;
const servoDisplayOrder = SERVO_DISPLAY_ORDER;
const cellCount = CELL_COUNT;

// Saved pose for the currently selected calibration cell, shown in the
// readout line in display order (X, Y, Z rows). Null until LIST or a save
// lands real data.
const calibSelectedCellPoses = computed(() => {
  const cell = calibrateCell.value;
  if (cell === REST_SLOT)
    return null;
  const pose = calibSavedPoses.value[cell];
  if (!pose || pose.length < SERVO_COUNT)
    return null;
  return pose;
});

function formatPose(pose: number[] | null): string {
  if (!pose)
    return "—";
  return servoDisplayOrder
    .map(servo => pose[servo] ?? "—")
    .join(", ");
}

const calibrateLabel = computed(() =>
  calibrateCell.value === cellCount
    ? "rest spot"
    : `cell ${calibrateCell.value + 1}`);
</script>

<template>
  <div class="flex h-full w-full min-h-0 flex-col">
    <div class="flex shrink-0 items-center justify-between px-2 pt-1">
      <h1 class="text-xl font-bold">
        Auto Words
      </h1>
      <div class="flex gap-2 items-center">
        <span v-if="scanning" class="loading loading-spinner loading-sm text-primary" />
        <button
          class="btn btn-sm"
          :class="armConnected ? 'btn-success' : 'btn-ghost'"
          :title="armConnected ? 'Arm connected' : 'Connect to the robot arm over BLE'"
          aria-label="Connect arm"
          :disabled="armStatus === 'unsupported' || armStatus === 'connecting'"
          @click="connectArm"
        >
          <Icon :name="armConnected ? 'tabler:plug-connected' : 'tabler:plug-x'" />
          <span class="hidden sm:inline">{{ armConnected ? 'Arm' : 'Connect arm' }}</span>
        </button>
        <button
          class="btn btn-sm btn-ghost"
          :title="cameraWanted ? 'Turn camera off' : 'Turn camera on'"
          aria-label="Toggle camera"
          :aria-pressed="cameraWanted"
          @click="toggleCamera"
        >
          <Icon :name="cameraWanted ? 'tabler:camera' : 'tabler:camera-off'" />
        </button>
        <div class="relative">
          <button
            class="btn btn-sm btn-ghost"
            title="Settings"
            aria-label="Settings"
            :aria-expanded="settingsOpen"
            @click.stop="settingsOpen = !settingsOpen"
          >
            <Icon name="tabler:settings" />
          </button>
          <button
            v-if="settingsOpen"
            class="fixed inset-0 z-40 cursor-default bg-transparent"
            aria-label="Close settings"
            @click="settingsOpen = false"
          />
          <div
            v-if="settingsOpen"
            class="absolute right-0 top-full z-50 mt-1 w-64 rounded-lg border-2 border-base-300 bg-base-200 p-2 shadow-lg"
          >
            <p class="text-sm font-semibold">
              Suggest
            </p>
            <div class="mt-1 grid grid-cols-2 gap-1">
              <button
                type="button"
                class="btn btn-sm"
                :class="suggestionMode === 'score' ? 'btn-primary' : 'btn-ghost'"
                :aria-pressed="suggestionMode === 'score'"
                @click="applySuggestionMode('score')"
              >
                Best scoring
              </button>
              <button
                type="button"
                class="btn btn-sm"
                :class="suggestionMode === 'longest' ? 'btn-primary' : 'btn-ghost'"
                :aria-pressed="suggestionMode === 'longest'"
                @click="applySuggestionMode('longest')"
              >
                Longest words
              </button>
            </div>
            <div class="divider my-2" />
            <p class="text-sm font-semibold">
              Arm speed
            </p>
            <p class="mt-0.5 text-xs text-base-content/70">
              Motor speed as a percent. Right is faster; a word in flight keeps its own
              rate since the firmware snapshots it per word.
            </p>
            <div class="mt-1 flex items-center gap-2">
              <input
                type="range"
                class="range range-sm range-primary min-w-0 flex-1"
                min="0"
                max="100"
                step="1"
                :value="armSpeedPercent"
                aria-label="Arm move speed"
                @input="applyArmSpeedPercent(Number(($event.target as HTMLInputElement).value))"
              >
              <span class="w-12 shrink-0 text-right font-mono text-xs">{{ armSpeedPercent }}%</span>
            </div>
            <div class="divider my-2" />
            <p class="text-sm font-semibold">
              Motion easing
            </p>
            <p class="mt-0.5 text-xs text-base-content/70">
              Eased accelerates in/out of each move (human, default). Linear is the
              baseline debug: constant-velocity straight ticks, for telling a curve
              bug from hardware jitter.
            </p>
            <div class="mt-1 grid grid-cols-2 gap-1">
              <button
                type="button"
                class="btn btn-sm"
                :class="armMotionEased ? 'btn-primary' : 'btn-ghost'"
                :aria-pressed="armMotionEased"
                @click="applyArmMotionEased(true)"
              >
                Eased
              </button>
              <button
                type="button"
                class="btn btn-sm"
                :class="!armMotionEased ? 'btn-primary' : 'btn-ghost'"
                :aria-pressed="!armMotionEased"
                @click="applyArmMotionEased(false)"
              >
                Linear
              </button>
            </div>
            <div class="divider my-2" />
            <p class="text-sm font-semibold">
              Human timing
            </p>
            <p class="mt-0.5 text-xs text-base-content/70">
              Random delay between successive words, and between letter tiles inside a word.
              Each pause is a fresh uniform random inside its [min, max] band.
            </p>
            <div class="mt-1 space-y-1">
              <div class="flex items-center gap-2">
                <span class="w-24 shrink-0 text-xs">Word gap (ms)</span>
                <input
                  type="number"
                  class="input input-xs w-16"
                  :min="ARM_WORD_DELAY_STEP_MS"
                  max="10000"
                  step="50"
                  :value="interWordMinMs"
                  aria-label="Word gap min"
                  @change="applyInterWordMin(Number(($event.target as HTMLInputElement).value))"
                >
                <span class="text-xs text-base-content/60">to</span>
                <input
                  type="number"
                  class="input input-xs w-16"
                  :min="ARM_WORD_DELAY_STEP_MS"
                  max="10000"
                  step="50"
                  :value="interWordMaxMs"
                  aria-label="Word gap max"
                  @change="applyInterWordMax(Number(($event.target as HTMLInputElement).value))"
                >
              </div>
              <div class="flex items-center gap-2">
                <span class="w-24 shrink-0 text-xs">Tile gap (ms)</span>
                <input
                  type="number"
                  class="input input-xs w-16"
                  :min="CELL_PAUSE_FIRMWARE_MIN"
                  :max="CELL_PAUSE_FIRMWARE_MAX"
                  step="10"
                  :value="interTileMinMs"
                  aria-label="Tile gap min"
                  @change="applyInterTileMin(Number(($event.target as HTMLInputElement).value))"
                >
                <span class="text-xs text-base-content/60">to</span>
                <input
                  type="number"
                  class="input input-xs w-16"
                  :min="CELL_PAUSE_FIRMWARE_MIN"
                  :max="CELL_PAUSE_FIRMWARE_MAX"
                  step="10"
                  :value="interTileMaxMs"
                  aria-label="Tile gap max"
                  @change="applyInterTileMax(Number(($event.target as HTMLInputElement).value))"
                >
              </div>
            </div>
            <div class="divider my-2" />
            <p class="text-sm font-semibold">
              Remove a word
            </p>
            <form class="mt-1 flex gap-1" @submit.prevent="submitRemoveWord">
              <input
                v-model="wordToRemove"
                type="text"
                class="input input-sm min-w-0 flex-1"
                placeholder="word"
                autocapitalize="off"
                autocomplete="off"
                spellcheck="false"
                :disabled="removingWord"
              >
              <button type="submit" class="btn btn-sm btn-primary" :disabled="removingWord || !wordToRemove.trim()">
                <span v-if="removingWord" class="loading loading-spinner loading-xs" />
                Remove
              </button>
            </form>
            <p v-if="removeWordMessage" class="mt-1 text-xs text-base-content/70" role="status">
              {{ removeWordMessage }}
            </p>
          </div>
        </div>
      </div>
    </div>

    <div v-if="!armBleSupported" class="alert alert-warning mx-2 mt-1 py-2 text-sm" role="status">
      Web Bluetooth isn't available in this browser. Open this page in
      <a class="link" href="https://apps.apple.com/us/app/bluefy-web-ble-browser/id1492813488">Bluefy</a>
      on your iPhone to connect to the arm.
    </div>

    <div class="flex flex-1 min-h-0 flex-col">
      <div class="flex flex-1 min-h-0 min-w-0 flex-col">
        <div ref="stageEl" class="relative flex-1 min-h-0 overflow-hidden bg-black" @pointerdown="handleStagePointerDown">
          <video
            ref="videoEl"
            autoplay
            playsinline
            muted
            class="absolute inset-0 h-full w-full object-contain"
            :class="{ 'pointer-events-none': frozen }"
            :style="{ transform: zoomStyle, transformOrigin: 'center center' }"
          />
          <canvas
            v-show="frozen"
            ref="snapshotEl"
            class="absolute inset-0 h-full w-full bg-black object-contain"
            aria-label="Locked board snapshot"
            :style="{ transform: zoomStyle, transformOrigin: 'center center' }"
          />
          <canvas ref="canvasEl" class="hidden" />
          <svg
            v-if="detection"
            class="absolute inset-0 w-full h-full pointer-events-none"
            :viewBox="`0 0 ${frozen?.width || canvasEl?.width || 1} ${frozen?.height || canvasEl?.height || 1}`"
            preserveAspectRatio="xMidYMid meet"
            :style="{ transform: zoomStyle, transformOrigin: 'center center' }"
          >
            <polygon
              :points="detection.map(p => `${p.x},${p.y}`).join(' ')"
              fill="none"
              stroke="lime"
              stroke-width="3"
              opacity="0.7"
            />
            <template v-for="(path, index) in paths" :key="index">
              <line
                v-for="(point, i) in path.slice(1)"
                :key="i"
                :x1="path[i]!.x"
                :y1="path[i]!.y"
                :x2="point.x"
                :y2="point.y"
                :stroke="colorAt(index)"
                stroke-width="12"
                stroke-linecap="round"
              />
              <rect
                v-if="path[0]"
                :x="path[0].x - 40"
                :y="path[0].y - 40"
                width="80"
                height="80"
                rx="12"
                :fill="colorAt(index)"
                stroke="white"
                stroke-width="3"
              />
            </template>
          </svg>

          <div
            v-if="selectedWords.length"
            class="absolute inset-x-0 z-10 flex translate-y-[50px] flex-col items-center gap-1 bg-black/70 px-3 pb-2 pt-2 backdrop-blur-[2px] bottom-[19%]"
            aria-label="Suggested words"
          >
            <div class="flex w-full flex-wrap items-baseline justify-center gap-x-6 gap-y-1">
              <span
                v-for="(word, i) in selectedWords"
                :key="`${word.word}-${i}`"
                class="text-4xl font-black uppercase leading-none tracking-wide"
                :style="{ color: colorAt(i), textShadow: '0 1px 2px rgba(0,0,0,0.9), 0 0 1px rgba(0,0,0,0.9)' }"
              >{{ word.word }}</span>
            </div>
            <div class="mt-1 flex items-center gap-2">
              <button
                class="btn btn-primary btn-sm"
                :disabled="!armConnected || armRestLocked || !frozen || armSending"
                @click="sendWordsToArm"
              >
                <span v-if="armSending" class="loading loading-spinner loading-xs" />
                {{ armSending ? 'Sending to arm…' : 'Send words to arm' }}
              </button>
              <span class="badge" :class="armStatusClass">{{ armStatusLabel }}</span>
            </div>
          </div>
        </div>

        <div class="flex shrink-0 flex-wrap justify-center gap-x-3 bg-base-100 py-0.5 text-center text-xs text-base-content/70">
          <span>{{ statusLine }}</span>
          <span>Processed snapshots: {{ processedSnapshots }}</span>
          <span v-if="tiles" class="font-mono" aria-label="Confirmed board">
            {{ tiles.map(row => row.map(tile => tile.letter === "Q" ? "QU" : tile.letter || "?").join(" ")).join(" / ") }}
          </span>
        </div>
        <div v-if="cameraError || ocrError || dictionaryError || armError" class="shrink-0 max-h-[20dvh] overflow-y-auto text-sm">
          <div v-if="cameraError" class="alert alert-error py-1">
            {{ cameraError }}
          </div>
          <div v-if="ocrError" class="alert alert-error py-1">
            {{ ocrError }}
          </div>
          <div v-if="dictionaryError" class="alert alert-error py-1">
            Dictionary: {{ dictionaryError }}
          </div>
          <div v-if="armError" class="alert alert-error py-1" role="status">
            Arm: {{ armError }}
          </div>
        </div>

        <div class="shrink-0 border-t border-base-300 bg-base-100">
          <button
            class="flex w-full items-center justify-between px-3 py-1 text-sm font-semibold"
            :aria-expanded="calibrateOpen"
            @click="calibrateOpen = !calibrateOpen"
          >
            <span>Calibrate arm</span>
            <span class="badge" :class="armStatusClass">{{ armStatusLabel }}</span>
          </button>
          <div v-if="calibrateOpen" class="space-y-2 px-3 pb-2 text-sm">
            <p class="text-xs text-base-content/70">
              Each cell stores ONE saved pose at its center; at play time the app nudges it by a
              couple of degrees per visit so the stylus never taps the exact same spot twice. Pick
              a cell, jog onto its center, Capture, Save, then the next cell. Poses persist on the
              arm itself. Min/max set each axis's hard travel limits.
            </p>
            <div class="flex flex-wrap items-center gap-2">
              <label class="text-xs">Cell</label>
              <select v-model.number="calibrateCell" class="select select-sm select-bordered">
                <option v-for="i in cellCount" :key="i - 1" :value="(i - 1)">
                  {{ i }} (row {{ ((i - 1) >> 2) + 1 }}, col {{ ((i - 1) & 3) + 1 }})
                </option>
                <option :value="cellCount">
                  Rest spot
                </option>
              </select>
              <label class="text-xs">Jog step</label>
              <div class="join">
                <button
                  class="btn btn-xs join-item"
                  :class="jogSize === 1 ? 'btn-primary' : 'btn-ghost'"
                  @click="jogSize = 1"
                >
                  1°
                </button>
                <button
                  class="btn btn-xs join-item"
                  :class="jogSize === 5 ? 'btn-primary' : 'btn-ghost'"
                  @click="jogSize = 5"
                >
                  5°
                </button>
                <button
                  class="btn btn-xs join-item"
                  :class="jogSize === 15 ? 'btn-primary' : 'btn-ghost'"
                  @click="jogSize = 15"
                >
                  15°
                </button>
              </div>
            </div>
            <div v-for="servo in servoDisplayOrder" :key="servo" class="flex items-center gap-2">
              <span class="w-16 shrink-0 text-xs">{{ servoNames[servo] }}</span>
              <button
                class="btn btn-xs select-none [touch-action:none]"
                :disabled="!armConnected || armRestLocked"
                @pointerdown="startJogHold(servo, -jogSize)"
                @pointerup="endJogHold"
                @pointerleave="endJogHold"
                @pointercancel="endJogHold"
                @contextmenu.prevent
              >
                −
              </button>
              <button
                class="btn btn-xs select-none [touch-action:none]"
                :disabled="!armConnected || armRestLocked"
                @pointerdown="startJogHold(servo, jogSize)"
                @pointerup="endJogHold"
                @pointerleave="endJogHold"
                @pointercancel="endJogHold"
                @contextmenu.prevent
              >
                +
              </button>
              <span class="font-mono text-xs">
                {{ calibLivePose?.[servo] ?? '—' }}°
              </span>
              <span class="ml-2 flex items-center gap-1 text-xs text-base-content/70">
                limits
                <input
                  type="number"
                  class="input input-xs w-14"
                  :value="calibLimits[servo]?.min ?? ''"
                  placeholder="min"
                  min="0"
                  max="180"
                  aria-label="Minimum angle"
                  :disabled="!armConnected || armRestLocked"
                  @change="applyLimit(servo, 'min', Number(($event.target as HTMLInputElement).value))"
                >
                –
                <input
                  type="number"
                  class="input input-xs w-14"
                  :value="calibLimits[servo]?.max ?? ''"
                  placeholder="max"
                  min="0"
                  max="180"
                  aria-label="Maximum angle"
                  :disabled="!armConnected || armRestLocked"
                  @change="applyLimit(servo, 'max', Number(($event.target as HTMLInputElement).value))"
                >
              </span>
            </div>
            <div class="flex flex-wrap gap-2">
              <button
                class="btn btn-sm"
                :disabled="!armConnected"
                @click="capturePose"
              >
                Capture current pose
              </button>
              <button
                class="btn btn-sm btn-primary"
                :disabled="!armConnected || armRestLocked || !calibCapturedPose"
                @click="saveCellPose"
              >
                Save {{ calibrateLabel }}
              </button>
              <button
                class="btn btn-sm"
                :disabled="!armConnected || armRestLocked"
                @click="testGoToCell"
              >
                Go to {{ calibrateLabel }}
              </button>
              <button
                class="btn btn-sm btn-ghost"
                :disabled="!armConnected || armRestLocked"
                @click="armRest"
              >
                Rest arm
              </button>
            </div>
            <p v-if="armRestLocked" class="text-xs text-warning">
              Rest-locked by the red button on the arm. Jog, Go to cell, Save, and Rest are disabled until you press it again.
            </p>
            <p v-if="calibCapturedPose" class="font-mono text-xs">
              Captured: {{ calibCapturedPose.join(', ') }}
            </p>
            <div v-if="calibrateCell !== cellCount" class="font-mono text-xs">
              <p v-if="!calibSelectedCellPoses" class="text-base-content/60">
                Cell {{ calibrateCell + 1 }}: no saved pose yet (jog + Capture + Save to set one).
              </p>
              <p v-else>
                Cell {{ calibrateCell + 1 }} saved: ({{ formatPose(calibSelectedCellPoses) }})
              </p>
            </div>
            <p v-if="Object.keys(calibSavedPoses).length" class="font-mono text-xs">
              Saved cells: {{ Object.keys(calibSavedPoses).map(Number).sort((a, b) => a - b).join(', ') }}
            </p>
          </div>
        </div>
      </div>
    </div>
  </div>
</template>
