<script setup lang="ts">
import type { Point } from "~/utils/boardGeometry";
import type { ScoredWord, SuggestionMode, Tile } from "~/utils/solver";

import { readBoardAtCorners, warmupOcr } from "~/composables/useOcr";
import { CELL_COUNT, createArmBle, REST_SLOT, SERVO_COUNT } from "~/utils/armBle";
import { projectBoardPoint } from "~/utils/boardGeometry";
import { createBoardConsensus, createWordChangeMonitor, currentConfirmedBoard, hasEnoughReadableTiles } from "~/utils/consensus";
import { predictPathPosition, suggestedCombinations } from "~/utils/solver";

// Servo display labels; the atmega's servo indices 0..2 are the gantry axes
// X, Z, Y (wire order). The miniArm's base/shoulder/elbow/wrist joints are gone.
// Z (stylus up/down) is a Hiwonder LFD-01M micro servo, rated 0.12 s/60° at
// 4.8 V and 0.10 s/60° at 6 V (no load).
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
// True from sending the arm to rest until the rescan timer ends.
let holdScan = false;
// True from sending a motion command until the arm reports it has stopped.
let armMoving = false;
let armMovingUntil = 0;
let armMovingTimer: ReturnType<typeof setTimeout> | null = null;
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

// Arm play speed. Two Settings sliders (0..100% "motor speed"): X/Y for the
// gantry plane, Z for the stylus up/down; internally each maps onto the
// per-word interpolation step delay the firmware honors:
// 100% = the "Speed 100%" tuning value, 0% =
// the "Speed 0%" tuning value. A word in flight keeps its own rate.
// Everything adjustable from Settings. Saved to GitHub (data/settings.json),
// with the settings cookie as this device's fallback copy.
const TUNING = [
  { group: "Arm motion", key: "easePct", label: "Easing % (0 = off)", desc: "How gently X/Y moves start and stop. 0 is one constant speed.", def: 100, min: 0, max: 100, step: 5, firmware: "0–100%" },
  { group: "Arm motion", key: "zEasePct", label: "Z easing % (0 = off)", desc: "How gently the stylus (Z) axis starts and stops. 0 is one constant speed.", def: 100, min: 0, max: 100, step: 5, firmware: "0–100%" },
  { group: "Arm motion", key: "slowStepMs", label: "Speed 0% (ms/°)", desc: "Delay per degree with Arm speed at 0%. Higher is slower.", def: 60, min: 5, max: 200, step: 1, firmware: "5–200 ms/°" },
  { group: "Arm motion", key: "fastStepMs", label: "Speed 100% (ms/°)", desc: "Delay per degree with Arm speed at 100%. Lower is faster.", def: 10, min: 5, max: 200, step: 1, firmware: "5–200 ms/°" },
  { group: "Arm motion", key: "parkStepMs", label: "Rest/jog speed (ms/°)", desc: "Delay per degree for X/Y while resting, jogging and Go to. Higher is slower.", def: 20, min: 5, max: 200, step: 1, firmware: "5–200 ms/°" },
  { group: "Arm motion", key: "zParkStepMs", label: "Z rest/jog speed (ms/°)", desc: "Delay per degree for the stylus (Z) axis while resting, jogging and Go to. Higher is slower.", def: 20, min: 5, max: 200, step: 1, firmware: "5–200 ms/°" },
  { group: "Arm motion", key: "zHoverDeg", label: "Pen-up lift (°)", desc: "How far the stylus lifts between words and before travel. Smaller is faster; must still clear the tiles.", def: 180, min: 10, max: 180, step: 5, firmware: "10–180 °" },
  { group: "Arm motion", key: "zSettleMs", label: "Z settle (ms)", desc: "Pause before and after the stylus moves up or down.", def: 100, min: 0, max: 2550, step: 10, firmware: "0–2550 ms" },
  { group: "Arm motion", key: "hoverS", label: "Idle auto-park (s)", desc: "How long the arm waits over the board for a next word before resting.", def: 3, min: 1, max: 60, step: 1, firmware: "1–255 s" },
  { group: "Words", key: "wordsPerSet", label: "Words per set", desc: "Most words played from one board.", def: 4, min: 1, max: 10, step: 1 },
  { group: "Words", key: "topCombos", label: "Random pick from top", desc: "Picks randomly from this many best word sets. 1 always picks the best.", def: 3, min: 1, max: 10, step: 1 },
  { group: "Words", key: "manualTurnS", label: "Your turn (s)", desc: "Two-handed mode: how long the arm waits while you enter your word.", def: 4, min: 1, max: 60, step: 1 },
  { group: "Scanning", key: "rescanMs", label: "Rescan after set (ms)", desc: "Wait after the arm reaches rest before scanning the board again.", def: 500, min: 0, max: 10000, step: 100 },
  { group: "Scanning", key: "refreshMs", label: "No-arm refresh (ms)", desc: "Without an arm, how long a locked board stays before rescanning.", def: 2500, min: 500, max: 20000, step: 100 },
  { group: "Scanning", key: "scanMs", label: "Scan interval (ms)", desc: "How often the camera image is checked. Lower is faster but uses more battery.", def: 250, min: 100, max: 2000, step: 50 },
  { group: "Jog", key: "jogDelayMs", label: "Hold delay (ms)", desc: "How long to hold − or + before it starts repeating.", def: 350, min: 100, max: 2000, step: 50 },
  { group: "Jog", key: "jogRepeatMs", label: "Repeat every (ms)", desc: "Time between jogs while holding. Lower repeats faster.", def: 150, min: 50, max: 1000, step: 10 },
  { group: "Timeouts", key: "doneMinS", label: "Arm reply min (s)", desc: "Shortest time to wait for the arm to reply before giving up.", def: 20, min: 5, max: 120, step: 1 },
  { group: "Timeouts", key: "doneMarginS", label: "Arm reply margin (s)", desc: "Extra time added to the estimated time for each word.", def: 5, min: 0, max: 60, step: 1 },
  { group: "Timeouts", key: "doneMaxS", label: "Arm reply max (s)", desc: "Longest time to wait for the arm to reply.", def: 180, min: 20, max: 600, step: 5 },
  { group: "View", key: "zoomMargin", label: "Zoom margin", desc: "Space around the board when zoomed in. 1 is a tight fit.", def: 1.08, min: 1, max: 2, step: 0.01 },
  { group: "View", key: "zoomMax", label: "Max zoom", desc: "The furthest the view can zoom in.", def: 4, min: 1, max: 8, step: 0.5 },
  { group: "View", key: "zoomEaseMs", label: "Zoom easing (ms)", desc: "How long the zoom animation takes.", def: 260, min: 0, max: 2000, step: 10 },
] as const;
type TuneKey = typeof TUNING[number]["key"];
const tune = reactive(Object.fromEntries(TUNING.map(t => [t.key, t.def])) as Record<TuneKey, number>);
const ARM_SPEED_DEFAULT_PERCENT = 52; // 52% ~= the firmware's old 20 ms stock rate

function speedPercentToStepMs(percent: number): number {
  const clamped = Math.min(100, Math.max(0, Math.round(percent)));
  return Math.round(tune.slowStepMs + (tune.fastStepMs - tune.slowStepMs) * (clamped / 100));
}
function stepMsToSpeedPercent(stepMs: number): number {
  return Math.round(100 * (stepMs - tune.slowStepMs) / (tune.fastStepMs - tune.slowStepMs));
}
const armSpeedPercent = ref(ARM_SPEED_DEFAULT_PERCENT);
// Z (stylus) play speed, same 0..100% scale as X/Y. Defaults match so a
// board plays exactly like before until the Z slider is touched.
const zSpeedPercent = ref(ARM_SPEED_DEFAULT_PERCENT);

// Approach degrees: exact servo angles per cell, used instead of the saved
// pose's X (arriving from left/right) or Y (from top/bottom). null = use the
// saved pose. Persisted to GitHub via /api/arm/approach.
const APPROACH_SIDES = ["left", "right", "top", "bottom"] as const;
type ApproachSide = typeof APPROACH_SIDES[number];
type ApproachDeg = Record<ApproachSide, number | null>;
const APPROACH_KEY = "words-approach-abs-v1"; // old on-device copy, migrated once
// Editing stays off until GitHub has been read, so blanks can't overwrite it.
const approachLoaded = ref(false);
let approachSaveTimer: ReturnType<typeof setTimeout> | null = null;
let approachSaving = false;
let approachDirty = false;
const approachDeg = ref<ApproachDeg[]>(
  Array.from({ length: CELL_COUNT }, () => ({ left: null, right: null, top: null, bottom: null })),
);

const armStatus = ref<string>("unsupported");
const armError = ref<string | null>(null);
// True while the arm's physical red-button rest lock is latched. Firmware
// drops motion packets in this state, so the UI must surface it.
const armRestLocked = ref(false);

/**
 * One queued arm word to play: absolute XYZ poses. X/Y run at stepMs per
 * degree, Z taps/lifts at zStepMs. Words run back-to-back; the app sends
 * REST after the last.
 */
type ArmQueueItem
  = | { kind: "word"; stepMs: number; zStepMs: number; poses: number[] }
    | { kind: "turn"; word: string };

// Two-handed mode: the arm plays some words of a set and you play the rest.
const twoHanded = ref(false);
const manualSlots = ref<number[]>([2, 4]); // 1-based positions you play
let turnTimer: ReturnType<typeof setTimeout> | null = null;

function isManual(index: number): boolean {
  return twoHanded.value && manualSlots.value.includes(index + 1);
}
const armSendQueue: ArmQueueItem[] = [];
let armSending = false;
// True while the end-of-set REST is in flight; new words wait for its DONE.
let armResting = false;
let armRestTimer: ReturnType<typeof setTimeout> | null = null;
let armDoneTimeout: ReturnType<typeof setTimeout> | null = null;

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
 * The touch point for one cell visit: the cell's exact saved pose. Returns
 * null while no pose is saved; the rest slot (16) returns null so callers
 * only use this for real cells. Core mode: no per-visit nudge, no jitter.
 */
function cellTapPose(cell: number): number[] | null {
  const pose = calibSavedPoses.value[cell];
  if (!pose || pose.length < SERVO_COUNT)
    return null;
  return pose.slice(0, SERVO_COUNT);
}
let capturePosePending = false;
// Where the arm last went, so Go to knows its approach direction. null = rest.
let lastGoToCell: number | null = null;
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

// Block scanning and drop any frame already being read. maxMs is the fallback
// if the arm never replies (e.g. a jog at its limit).
function armStarted(maxMs = tune.doneMinS * 1000) {
  armMoving = true;
  revision++;
  pending = null;
  consensus.interrupt();
  armMovingUntil = Math.max(armMovingUntil, Date.now() + maxMs);
  if (armMovingTimer !== null)
    clearTimeout(armMovingTimer);
  armMovingTimer = setTimeout(armStopped, armMovingUntil - Date.now());
}

function armStopped() {
  armMoving = false;
  armMovingUntil = 0;
  if (armMovingTimer !== null)
    clearTimeout(armMovingTimer);
  armMovingTimer = null;
}

const arm = createArmBle({
  onStatus: (status) => {
    armStatus.value = status;
    if (status !== "connected") {
      armStopped();
      endRest();
    }
    // Pulled the plug mid-lock? Without the arm there is no DONE to rescan
    // on, so fall back to the no-arm time-based refresh.
    if (status !== "connected" && frozen.value && !playbackActive && scanning.value)
      scheduleBoardRefresh();
  },
  onDone: () => {
    armStopped();
    // A stray DONE (e.g. Rest arm) must not cut your turn short.
    if (turnTimer !== null)
      return;
    if (armResting) {
      endRest();
      return;
    }
    if (armDoneTimeout !== null)
      clearTimeout(armDoneTimeout);
    armDoneTimeout = null;
    void armSendNext();
  },
  onRestLock: (locked) => {
    armRestLocked.value = locked;
    armStopped();
    if (locked) {
      lastGoToCell = null;
      stopJogHold();
      endRest();
      armError.value = "Rest lock is ON (red button on the arm). Press it again to re-enable commands.";
    }
    else {
      armError.value = null;
    }
  },
  onPose: (pose) => {
    // The firmware only sends this when it isn't moving.
    armStopped();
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

function endRest() {
  if (!armResting)
    return;
  armResting = false;
  if (armRestTimer !== null)
    clearTimeout(armRestTimer);
  armRestTimer = null;
  if (armSending)
    void armSendNext();
  // The rescan wait starts once the arm is back at rest.
  else if (holdScan && scanning.value)
    scheduleBoardRefresh(tune.rescanMs);
}

function restAfterSet() {
  armResting = true;
  armStarted();
  armRestTimer = setTimeout(endRest, tune.doneMinS * 1000);
  arm.send.rest().catch((error: unknown) => {
    armError.value = error instanceof Error ? error.message : String(error);
    endRest();
  });
}

async function armSendNext(): Promise<void> {
  if (!armSending)
    return;
  const next = armSendQueue.shift();
  if (!next) {
    armSending = false;
    restAfterSet();
    // The rescan timer below replaces any refresh that came due mid-set.
    refreshDue = false;
    finishPlayback();
    // Every word is done: hold scanning while the arm heads back to rest,
    // then rescan. (Only here, so a failed send doesn't loop.)
    if (frozen.value && scanning.value) {
      holdScan = true;
      // Cancel any older refresh; endRest() schedules the next one.
      clearRefreshTimer();
    }
    return;
  }
  if (next.kind === "turn") {
    // No button: after the wait, assume the word was entered.
    statusLine.value = `Your turn: ${next.word.toUpperCase()}`;
    turnTimer = setTimeout(() => {
      turnTimer = null;
      void armSendNext();
    }, tune.manualTurnS * 1000);
    return;
  }
  try {
    await sendArmConfig();
    statusLine.value = "Arm is playing…";
    armStarted(estimateWordTimeoutMs(next));
    await arm.send.wordHuman(next.stepMs, next.zStepMs, false, next.poses);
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
    await sendArmConfig();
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
  }
}

async function armRest() {
  armError.value = null;
  try {
    armStarted();
    await arm.send.rest();
    lastGoToCell = null;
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

let jogDelayTimer: ReturnType<typeof setTimeout> | null = null;
let jogRepeatTimer: ReturnType<typeof setInterval> | null = null;

async function jogServo(servo: number, delta: number, quiet = false) {
  try {
    armStarted(Math.abs(delta) * Math.max(tune.parkStepMs, tune.zParkStepMs) + 500);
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
    }, tune.jogRepeatMs);
  }, tune.jogDelayMs);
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
  const cell = calibrateCell.value;
  try {
    if (cell === REST_SLOT) {
      armStarted();
      await arm.send.goToPose(cell);
      lastGoToCell = null;
      return;
    }
    const pose = approachPose(cell, lastGoToCell);
    if (!pose) {
      armError.value = "No saved pose for this cell yet";
      return;
    }
    armStarted();
    await arm.send.moveTo(pose);
    lastGoToCell = cell;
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

// Bulk axis edit: shift or set one axis on every saved cell pose. X and Y
// also shift the matching per-side approach degrees, because the approach
// value REPLACES the pose's axis value at play time when set. Cells with
// overrides would otherwise ignore the shift, and a Set all would leave the
// old override in charge. Blank overrides stay blank and Z, having no
// approach override, only touches poses. The rest slot is never touched.
const BULK_AXES = [
  { key: "x", label: "X", servoIdx: 0, sides: ["left", "right"] },
  { key: "y", label: "Y", servoIdx: 2, sides: ["top", "bottom"] },
  { key: "z", label: "Z", servoIdx: 1, sides: [] },
] as const;
type BulkAxis = typeof BULK_AXES[number];
const bulkStep = ref(10);
const bulkDeg = reactive<Record<BulkAxis["key"], number | null>>({ x: null, y: null, z: null });
const bulkBusy = ref(false);

async function applyAxisToAllCells(axis: BulkAxis, next: (deg: number) => number) {
  if (!armConnected.value || armRestLocked.value || armSending || bulkBusy.value)
    return;
  if (axis.sides.length && !approachLoaded.value)
    return;
  bulkBusy.value = true;
  armError.value = null;
  try {
    for (let cell = 0; cell < CELL_COUNT; cell++) {
      const pose = cellTapPose(cell);
      if (!pose)
        continue;
      pose[axis.servoIdx] = clampServoDeg(next(pose[axis.servoIdx]!));
      persistedPoses[cell] = pose;
      await arm.send.savePose(cell, pose);
      armReportedPoses[cell] = pose;
      calibSavedPoses.value = { ...calibSavedPoses.value, [cell]: pose };
      await new Promise(resolve => setTimeout(resolve, 100));
    }
    let approachTouched = false;
    for (const side of axis.sides) {
      for (const tile of approachDeg.value) {
        if (tile[side] === null)
          continue;
        tile[side] = clampServoDeg(next(tile[side]));
        approachTouched = true;
      }
    }
    if (approachTouched)
      scheduleApproachSave();
  }
  catch (error: unknown) {
    armError.value = error instanceof Error ? error.message : String(error);
  }
  finally {
    bulkBusy.value = false;
    schedulePosesSync();
  }
}

function setAllOnAxis(axis: BulkAxis) {
  const deg = bulkDeg[axis.key];
  if (typeof deg !== "number")
    return;
  void applyAxisToAllCells(axis, () => deg);
}

/**
 * The one place a cell becomes servo angles, shared by words and Go to.
 * X uses the cell's left/right approach value and Y its top/bottom value,
 * based on where the arm is coming from. Blank values, and axes that don't
 * change, use the saved pose. Z always comes from the pose. `from` is null
 * when the arm is at rest, which sits above and left of the whole board
 * (virtual row -1, col -1).
 */
function approachPose(cell: number, from: number | null): number[] | null {
  const pose = cellTapPose(cell);
  if (!pose)
    return null;
  const row = Math.floor(cell / 4);
  const col = cell % 4;
  const prevRow = from === null ? -1 : Math.floor(from / 4);
  const prevCol = from === null ? -1 : from % 4;
  const approach = approachDeg.value[cell]!;
  let x = pose[0]!;
  let y = pose[2]!;
  if (col > prevCol)
    x = approach.left ?? x; // stepped right, so the arm came from the left
  else if (col < prevCol)
    x = approach.right ?? x;
  if (row > prevRow)
    y = approach.top ?? y; // stepped down, so the arm came from above
  else if (row < prevRow)
    y = approach.bottom ?? y;
  return [clampServoDeg(x), clampServoDeg(pose[1]!), clampServoDeg(y)];
}

/**
 * Build the XYZ pose list for one word. Returns null if any cell has no saved
 * pose yet. `from` is where the arm starts (null = rest).
 */
function wordToPoseList(cells: number[], from: number | null): number[] | null {
  const poses: number[] = [];
  for (let i = 0; i < cells.length; i++) {
    const pose = approachPose(cells[i]!, i > 0 ? cells[i - 1]! : from);
    if (!pose)
      return null;
    poses.push(...pose);
  }
  return poses;
}

function clampServoDeg(value: number): number {
  return Math.max(0, Math.min(180, Math.round(value)));
}

function randInt(lo: number, hi: number): number {
  return lo + Math.floor(Math.random() * (hi - lo + 1));
}

function estimateWordTimeoutMs(item: Extract<ArmQueueItem, { kind: "word" }>): number {
  const poseCount = Math.floor(item.poses.length / SERVO_COUNT);
  if (!poseCount)
    return tune.doneMinS * 1000;
  const savedRest = calibSavedPoses.value[REST_SLOT];
  const rest = savedRest && savedRest.length >= SERVO_COUNT
    ? savedRest.slice(0, SERVO_COUNT).map(clampServoDeg)
    : [90, 90, 90];
  const path = Array.from({ length: poseCount }, (_, i) =>
    [0, 1, 2].map(s => clampServoDeg(item.poses[i * SERVO_COUNT + s] ?? rest[s]!)));
  const first = path[0]!;
  const last = path.at(-1)!;
  // Firmware lifts Z only zHoverDeg above the tap between words and before
  // travel (v0.13.0), not all the way to the rest Z.
  const penUpZ = (tapZ: number): number => {
    const restZ = rest[1]!;
    const dirn = restZ >= tapZ ? 1 : -1;
    return clampServoDeg(tapZ + dirn * Math.min(tune.zHoverDeg, Math.abs(restZ - tapZ)));
  };
  // Hover over the first cell, tap, draw, lift, return to rest. X/Y and Z run
  // at independent rates, so each stop costs the slower of its two groups.
  const stops = [rest, [first[0]!, penUpZ(first[1]!), first[2]!], ...path, [last[0]!, penUpZ(last[1]!), last[2]!], rest];
  let totalMs = 0;
  for (let i = 1; i < stops.length; i++) {
    const prev = stops[i - 1]!;
    const curr = stops[i]!;
    const xyMs = Math.max(Math.abs(curr[0]! - prev[0]!), Math.abs(curr[2]! - prev[2]!)) * item.stepMs;
    const zMs = Math.abs(curr[1]! - prev[1]!) * item.zStepMs;
    totalMs += Math.max(xyMs, zMs);
  }
  const predicted = Math.round(totalMs * 1.6 + tune.zSettleMs * 4) + tune.doneMarginS * 1000;
  return Math.max(tune.doneMinS * 1000, Math.min(tune.doneMaxS * 1000, predicted));
}

function sendWordsToArm() {
  if (!armConnected.value || !frozen.value || !selectedWords.value.length || armSending || bulkBusy.value)
    return;
  if (armRestLocked.value) {
    armError.value = "Rest lock is ON (red button on the arm). Press it again to re-enable commands.";
    return;
  }
  armError.value = null;
  stopPlayback();

  // Core mode: each suggested word is one PLAY item at the current speeds.
  // Words run back-to-back; the arm parks after the whole set.
  const stepMs = speedPercentToStepMs(armSpeedPercent.value);
  const zStepMs = speedPercentToStepMs(zSpeedPercent.value);

  const items: ArmQueueItem[] = [];
  let from: number | null = null;
  for (let index = 0; index < selectedWords.value.length; index++) {
    const word = selectedWords.value[index]!;
    // Your words don't move the arm, so "from" stays where it last was.
    if (isManual(index)) {
      items.push({ kind: "turn", word: word.word });
      continue;
    }
    const cells = currentCellIndices(word, selectedWords.value.slice(0, index));
    const poses = wordToPoseList(cells, from);
    if (!poses) {
      armError.value = "Uncalibrated cells in this word — save a pose for each cell first";
      stopPlayback();
      return;
    }
    items.push({ kind: "word", stepMs, zStepMs, poses });
    from = cells.at(-1) ?? from;
  }

  armSendQueue.push(...items);
  armSending = true;
  playbackActive = true;
  lastGoToCell = null; // the set ends parked at rest
  statusLine.value = "Starting the set…";
  if (!armResting)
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
  if (turnTimer !== null)
    clearTimeout(turnTimer);
  turnTimer = null;
  if (armDoneTimeout !== null)
    clearTimeout(armDoneTimeout);
  armDoneTimeout = null;
  playbackActive = false;
}

function resetBoard() {
  clearRefreshTimer();
  stopPlayback();
  refreshDue = false;
  holdScan = false;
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

function scheduleBoardRefresh(delayMs = tune.refreshMs) {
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
  }, delayMs);
}

const settingsOpen = ref(false);
// Which setting's description is showing (one at a time).
const openHelp = ref<string | null>(null);

function toggleHelp(key: string) {
  openHelp.value = openHelp.value === key ? null : key;
}

const SETTINGS_COOKIE = "words-settings-v1";
const COOKIE_MAX_AGE = "path=/; max-age=31536000; samesite=strict";

type PersistedSettings = {
  suggestion: SuggestionMode;
  camera: boolean;
  armSpeedPercent?: number;
  // Z-axis play speed on the same 0..100 scale. Absent on older saves: Z then
  // defaults to match X/Y, i.e. pre-split behavior.
  zSpeedPercent?: number;
  tune?: Partial<Record<TuneKey, number>>;
  // Legacy (v0.5.x): the raw ms/deg slider value. Migrated to a percent on
  // read, then dropped on the next persist.
  armMoveStepMs?: number;
  twoHanded?: boolean;
  manualSlots?: number[];
  // Per device (like `camera`): whether the phone mount sits upside down and
  // each frame must be rotated 180 degrees before detection.
  cameraRotate180?: boolean;
};

const suggestionMode = ref<SuggestionMode>("score");
const cameraWanted = ref(false);
const cameraRotate180 = ref(false);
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
      tune: parsed.tune,
      twoHanded: parsed.twoHanded === true,
      manualSlots: Array.isArray(parsed.manualSlots) ? parsed.manualSlots : undefined,
      cameraRotate180: parsed.cameraRotate180 === true,
      armSpeedPercent: Number.isFinite(Number(parsed.armSpeedPercent))
        ? Math.min(100, Math.max(0, Math.round(Number(parsed.armSpeedPercent))))
        : undefined,
      zSpeedPercent: Number.isFinite(Number(parsed.zSpeedPercent))
        ? Math.min(100, Math.max(0, Math.round(Number(parsed.zSpeedPercent))))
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
    zSpeedPercent: zSpeedPercent.value,
    tune: { ...tune },
    twoHanded: twoHanded.value,
    manualSlots: [...manualSlots.value],
    cameraRotate180: cameraRotate180.value,
  } satisfies PersistedSettings));
  document.cookie = `${SETTINGS_COOKIE}=${value}; ${COOKIE_MAX_AGE}`;
}

const wordToRemove = ref("");

// What's being typed into a number box. The template re-renders on every scan
// tick, which would otherwise overwrite the box with the old value mid-typing.
const draft = reactive<Record<string, string>>({});

function typeDraft(key: string, event: Event) {
  draft[key] = (event.target as HTMLInputElement).value;
}

// Returns what was typed and lets the box show the real value again.
function takeDraft(key: string, event: Event): string {
  const raw = (event.target as HTMLInputElement).value;
  delete draft[key];
  return raw;
}

// Settings synced through GitHub. The camera toggle stays per device.
const settingsSaveStatus = ref("");
let settingsLoaded = false;
let settingsSaveTimer: ReturnType<typeof setTimeout> | null = null;
let settingsSaving = false;
let settingsDirty = false;
// Changed on this device before GitHub answered; the load must not undo them.
const settingsTouched = new Set<string>();

function scheduleSettingsSave(key: string) {
  settingsTouched.add(key);
  settingsDirty = true;
  if (!settingsLoaded)
    return;
  settingsSaveStatus.value = "Saving…";
  if (settingsSaveTimer !== null)
    clearTimeout(settingsSaveTimer);
  settingsSaveTimer = setTimeout(() => {
    settingsSaveTimer = null;
    void saveSettings();
  }, 1500);
}

async function saveSettings() {
  // The in-flight save loops again if more edits land meanwhile.
  if (settingsSaving)
    return;
  settingsSaving = true;
  try {
    while (settingsDirty) {
      settingsDirty = false;
      const settings = { suggestion: suggestionMode.value, armSpeedPercent: armSpeedPercent.value, zSpeedPercent: zSpeedPercent.value, tune: { ...tune }, twoHanded: twoHanded.value, manualSlots: manualSlots.value };
      const res = await $fetch<{ saved: boolean; message?: string }>("/api/settings", { method: "POST", body: { settings } });
      if (!res.saved)
        throw new Error(res.message ?? "Settings were not saved");
    }
    settingsSaveStatus.value = "Saved to GitHub";
  }
  catch (error: unknown) {
    settingsDirty = true; // retried on the next edit
    settingsSaveStatus.value = `Not saved to GitHub: ${error instanceof Error ? error.message : String(error)}`;
  }
  finally {
    settingsSaving = false;
  }
}

async function loadSettings() {
  try {
    const res = await $fetch<{ settings: Partial<PersistedSettings>; persisted: string }>("/api/settings");
    if (res.persisted !== "github")
      throw new Error("GitHub unavailable");
    const remote = res.settings;
    for (const t of TUNING) {
      if (!settingsTouched.has(t.key) && remote.tune?.[t.key] !== undefined)
        setTune(t.key, remote.tune[t.key]);
    }
    if (!settingsTouched.has("armSpeed") && remote.armSpeedPercent !== undefined)
      armSpeedPercent.value = clamp(Math.round(remote.armSpeedPercent), 0, 100);
    if (!settingsTouched.has("zSpeed") && remote.zSpeedPercent !== undefined)
      zSpeedPercent.value = clamp(Math.round(remote.zSpeedPercent), 0, 100);
    if (!settingsTouched.has("suggestion") && remote.suggestion && remote.suggestion !== suggestionMode.value)
      applySuggestionMode(remote.suggestion, false);
    if (!settingsTouched.has("twoHanded") && remote.twoHanded !== undefined)
      twoHanded.value = remote.twoHanded;
    if (!settingsTouched.has("manualSlots") && remote.manualSlots)
      manualSlots.value = remote.manualSlots;
    settingsLoaded = true;
    persistSettings();
    if (scanTimer) {
      clearInterval(scanTimer);
      scanTimer = setInterval(captureSnapshot, tune.scanMs);
    }
    if (armConnected.value && !armSending && !armResting)
      void sendArmConfig().catch(() => {});
    // First run (no file yet) or edits made while loading: write them out.
    if (!remote.tune || settingsDirty)
      scheduleSettingsSave("initial");
  }
  catch {
    settingsSaveStatus.value = "Couldn't load from GitHub. Changes stay on this device; reload to retry.";
  }
}

function setTune(key: TuneKey, value: unknown) {
  const t = TUNING.find(item => item.key === key)!;
  const n = typeof value === "number" && Number.isFinite(value) ? value : t.def;
  tune[key] = clamp(n, t.min, t.max);
}

let configTimer: ReturnType<typeof setTimeout> | null = null;

function sendArmConfig() {
  // Keep the arm hovering through your turns instead of auto-parking.
  const hoverS = twoHanded.value
    ? Math.min(255, Math.max(tune.hoverS, tune.manualTurnS * manualSlots.value.length + 5))
    : tune.hoverS;
  return arm.send.config(tune.easePct, tune.parkStepMs, tune.zSettleMs, hoverS, tune.zParkStepMs, tune.zEasePct, tune.zHoverDeg);
}

function applyTune(key: TuneKey, raw: string) {
  setTune(key, raw === "" ? undefined : Number(raw));
  persistSettings();
  scheduleSettingsSave(key);
  if (key === "scanMs" && scanTimer) {
    clearInterval(scanTimer);
    scanTimer = setInterval(captureSnapshot, tune.scanMs);
  }
  if (configTimer !== null)
    clearTimeout(configTimer);
  configTimer = setTimeout(() => {
    // A busy arm drops packets; the next word resends the config anyway.
    if (armConnected.value && !armSending && !armResting)
      void sendArmConfig().catch(() => {});
  }, 300);
}

function resetTune() {
  for (const t of TUNING)
    applyTune(t.key, "");
}

// Arm play-speed sliders (0..100%). Every change persists so the next word
// queue goes out at this rate; the in-flight word (if any) keeps its own
// speeds since the firmware snapshots them per packet.
function applyArmSpeedPercent(value: number) {
  armSpeedPercent.value = Math.min(100, Math.max(0, Math.round(value)));
  persistSettings();
  scheduleSettingsSave("armSpeed");
}

// Z-axis twin of applyArmSpeedPercent (stylus up/down rate during word play).
function applyZSpeedPercent(value: number) {
  zSpeedPercent.value = Math.min(100, Math.max(0, Math.round(value)));
  persistSettings();
  scheduleSettingsSave("zSpeed");
}

function toggleTwoHanded(on: boolean) {
  twoHanded.value = on;
  persistSettings();
  scheduleSettingsSave("twoHanded");
}

function toggleManualSlot(slot: number) {
  manualSlots.value = manualSlots.value.includes(slot)
    ? manualSlots.value.filter(s => s !== slot)
    : [...manualSlots.value, slot].sort((a, b) => a - b);
  persistSettings();
  scheduleSettingsSave("manualSlots");
}

function onApproachChange(side: ApproachSide, raw: string) {
  applyApproachDeg(side, raw === "" ? null : Number(raw));
}

// Set one approach angle for the selected cell. null clears it.
function applyApproachDeg(side: ApproachSide, value: number | null) {
  const tile = approachDeg.value[calibrateCell.value];
  if (!tile || !approachLoaded.value)
    return;
  tile[side] = value === null || !Number.isFinite(value) ? null : clampServoDeg(value);
  scheduleApproachSave();
}

function scheduleApproachSave() {
  approachDirty = true;
  if (approachSaveTimer !== null)
    clearTimeout(approachSaveTimer);
  approachSaveTimer = setTimeout(() => {
    approachSaveTimer = null;
    void saveApproachDeg();
  }, 1500);
}

async function saveApproachDeg() {
  // The in-flight save loops again if more edits land meanwhile.
  if (approachSaving)
    return;
  approachSaving = true;
  try {
    while (approachDirty) {
      approachDirty = false;
      const approach = Object.fromEntries(approachDeg.value.map((tile, cell) => [
        cell,
        Object.fromEntries(Object.entries(tile).filter(([, deg]) => deg !== null)),
      ]));
      const res = await $fetch<{ saved: boolean; message?: string }>("/api/arm/approach", { method: "POST", body: { approach } });
      if (!res.saved)
        throw new Error(res.message ?? "Approach degrees were not saved");
      localStorage.removeItem(APPROACH_KEY);
    }
  }
  catch (error: unknown) {
    approachDirty = true; // retried on the next edit
    armError.value = error instanceof Error ? error.message : String(error);
  }
  finally {
    approachSaving = false;
  }
}

// Copy the arm's live X (left/right) or Y (top/bottom) angle into one field.
function useLiveApproachDeg(side: ApproachSide) {
  const live = calibLivePose.value?.[side === "left" || side === "right" ? 0 : 2];
  if (live !== undefined)
    applyApproachDeg(side, live);
}

async function loadApproachDeg() {
  try {
    const res = await $fetch<{ approach: Record<string, Partial<ApproachDeg>>; persisted: string }>("/api/arm/approach");
    if (res.persisted !== "github")
      throw new Error("GitHub unavailable");
    let source = res.approach;
    // Nothing on GitHub yet: carry over values saved on this device.
    const migrate = !Object.keys(source).length && localStorage.getItem(APPROACH_KEY) !== null;
    if (migrate)
      source = JSON.parse(localStorage.getItem(APPROACH_KEY)!);
    approachDeg.value = approachDeg.value.map((tile, cell) => ({ ...tile, ...source[cell] }));
    approachLoaded.value = true;
    if (migrate)
      scheduleApproachSave();
  }
  catch {
    armError.value = "Couldn't load approach degrees from GitHub. Reload to retry.";
  }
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
  const combos = suggestedCombinations(board, trie.value, mode, tune.topCombos);
  if (!combos.length)
    return [];
  return combos[randInt(0, combos.length - 1)]!.slice(0, tune.wordsPerSet);
}

function applySuggestionMode(mode: SuggestionMode, save = true) {
  suggestionMode.value = mode;
  persistSettings();
  if (save)
    scheduleSettingsSave("suggestion");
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

const botColors = ["#ef4444", "#f97316", "#000000"]; // red, orange, black
const manualColors = ["#a3e635", "#16a34a", "#3b82f6"]; // lime, green, blue

function colorAt(index: number): string {
  if (!twoHanded.value)
    return colors[index] ?? fallbackColor;
  // Count earlier words played by the same hand; repeat after three.
  const manual = isManual(index);
  let nth = 0;
  for (let i = 0; i < index; i++) {
    if (isManual(i) === manual)
      nth++;
  }
  return (manual ? manualColors : botColors)[nth % 3]!;
}

// Black needs a white outline to show on the dark word banner.
function wordShadow(index: number): string {
  return colorAt(index) === "#000000"
    ? "-1px -1px 0 #fff, 1px -1px 0 #fff, -1px 1px 0 #fff, 1px 1px 0 #fff"
    : "0 1px 2px rgba(0,0,0,0.9), 0 0 1px rgba(0,0,0,0.9)";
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

type ZoomTarget = { scale: number; ratioX: number; ratioY: number };
const zoomCurrent = ref<ZoomTarget | null>(null);
const zoomStyle = ref("scale(1)");
// With the phone mounted upside down (cameraRotate180), captureSnapshot flips
// every frame before detection, so the snapshot canvas and the SVG overlay
// live in flipped frame space while the video element still shows raw frames.
// The video therefore needs a plain 180 degree rotation around the zoom, and
// the flipped space needs the rotation on both ends (equivalent to negating
// the zoom translation), which keeps all three layers aligned and upright.
const videoTransform = computed(() =>
  cameraRotate180.value ? `rotate(180deg) ${zoomStyle.value}` : zoomStyle.value);
const overlayTransform = computed(() =>
  cameraRotate180.value ? `rotate(180deg) ${zoomStyle.value} rotate(180deg)` : zoomStyle.value);
let zoomAnimation: number | null = null;
let zoomFrom: { target: ZoomTarget; started: number } | null = null;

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
  const scale = clamp(Math.min(viewW / (boxW * tune.zoomMargin), viewH / (boxH * tune.zoomMargin)), 1, tune.zoomMax);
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
    const progress = clamp((now - started) / Math.max(1, tune.zoomEaseMs), 0, 1);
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
  scanTimer = setInterval(captureSnapshot, tune.scanMs);
  if (frozen.value && !playbackActive)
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
  if (playbackActive || holdScan || armMoving)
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
  if (cameraRotate180.value) {
    // Rotate the whole frame 180 degrees before cell numbering and OCR so the
    // board reads upright with the phone mounted upside down. The reused
    // context keeps no transform state, so save/restore wraps the flip.
    scanContext.save();
    scanContext.translate(width, height);
    scanContext.scale(-1, -1);
    scanContext.drawImage(source, 0, 0, width, height);
    scanContext.restore();
  }
  else {
    scanContext.drawImage(source, 0, 0, width, height);
  }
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
  twoHanded.value = saved?.twoHanded === true;
  manualSlots.value = saved?.manualSlots ?? [2, 4];
  cameraWanted.value = saved?.camera === true;
  cameraRotate180.value = saved?.cameraRotate180 === true;
  for (const t of TUNING)
    setTune(t.key, saved?.tune?.[t.key]);
  // Speed: prefer the new 0..100% setting; fall back to migrating the legacy
  // raw ms/deg value once, else the default.
  if (saved?.armSpeedPercent !== undefined) {
    armSpeedPercent.value = saved.armSpeedPercent;
  }
  else if (saved?.armMoveStepMs !== undefined) {
    armSpeedPercent.value = stepMsToSpeedPercent(
      Math.min(tune.slowStepMs, Math.max(tune.fastStepMs, saved.armMoveStepMs)),
    );
  }
  else {
    armSpeedPercent.value = ARM_SPEED_DEFAULT_PERCENT;
  }
  // Z speed: older cookies have no key, so it starts matched to the X/Y rate
  // (pre-split behavior) until the slider is moved once.
  zSpeedPercent.value = saved?.zSpeedPercent ?? armSpeedPercent.value;
  void loadApproachDeg();
  void loadSettings();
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

function toggleCameraRotate180(on: boolean) {
  cameraRotate180.value = on;
  persistSettings();
  // The frozen snapshot, detection corners, and word paths are pinned to the
  // old orientation; redetect so nothing stays mirrored across the frame
  // center. captureSnapshot no-ops when the camera is off.
  if (frozen.value || detection.value) {
    resetBoard();
    captureSnapshot();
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
            class="absolute right-0 top-full z-50 mt-1 max-h-[70dvh] w-72 overflow-y-auto rounded-lg border-2 border-base-300 bg-base-200 p-2 shadow-lg"
          >
            <button
              type="button"
              class="flex w-full cursor-pointer items-center gap-1 text-sm font-semibold"
              :aria-expanded="openHelp === 'suggest'"
              @click="toggleHelp('suggest')"
            >
              Suggest
              <Icon :name="openHelp === 'suggest' ? 'tabler:chevron-up' : 'tabler:chevron-down'" />
            </button>
            <p v-if="openHelp === 'suggest'" class="mt-0.5 text-xs text-base-content/70">
              Choose whether to favor the highest score or the longest words.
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
            <div class="flex items-center justify-between">
              <button
                type="button"
                class="flex cursor-pointer items-center gap-1 text-sm font-semibold"
                :aria-expanded="openHelp === 'twoHanded'"
                @click="toggleHelp('twoHanded')"
              >
                Two-handed mode
                <Icon :name="openHelp === 'twoHanded' ? 'tabler:chevron-up' : 'tabler:chevron-down'" />
              </button>
              <input
                type="checkbox"
                class="toggle toggle-sm toggle-primary"
                aria-label="Two-handed mode"
                :checked="twoHanded"
                @change="toggleTwoHanded(($event.target as HTMLInputElement).checked)"
              >
            </div>
            <p v-if="openHelp === 'twoHanded'" class="mt-0.5 text-xs text-base-content/70">
              You and the arm split each set. Check the words you'll play.
            </p>
            <div v-if="twoHanded" class="mt-1 flex flex-wrap gap-2">
              <label v-for="n in tune.wordsPerSet" :key="n" class="flex cursor-pointer items-center gap-1 text-xs">
                <input
                  type="checkbox"
                  class="checkbox checkbox-xs"
                  :checked="manualSlots.includes(n)"
                  @change="toggleManualSlot(n)"
                >
                Word {{ n }}
              </label>
            </div>
            <div class="divider my-2" />
            <button
              type="button"
              class="flex w-full cursor-pointer items-center gap-1 text-sm font-semibold"
              :aria-expanded="openHelp === 'speed'"
              @click="toggleHelp('speed')"
            >
              Arm speed
              <Icon :name="openHelp === 'speed' ? 'tabler:chevron-up' : 'tabler:chevron-down'" />
            </button>
            <p v-if="openHelp === 'speed'" class="mt-0.5 text-xs text-base-content/70">
              How fast the arm moves while playing words: X/Y is the gantry plane, Z is the stylus up/down. Changes apply to the next set sent. The arm's hard limit is 5 ms/° (fastest) to 200 ms/° (slowest).
            </p>
            <div class="mt-1 flex items-center gap-2">
              <span class="w-8 shrink-0 text-xs font-semibold">X/Y</span>
              <input
                type="range"
                class="range range-sm range-primary min-w-0 flex-1"
                min="0"
                max="100"
                step="1"
                :value="armSpeedPercent"
                aria-label="Arm X/Y move speed"
                @input="applyArmSpeedPercent(Number(($event.target as HTMLInputElement).value))"
              >
              <span class="w-12 shrink-0 text-right font-mono text-xs">{{ armSpeedPercent }}%</span>
            </div>
            <div class="mt-1 flex items-center gap-2">
              <span class="w-8 shrink-0 text-xs font-semibold">Z</span>
              <input
                type="range"
                class="range range-sm range-primary min-w-0 flex-1"
                min="0"
                max="100"
                step="1"
                :value="zSpeedPercent"
                aria-label="Arm Z move speed"
                @input="applyZSpeedPercent(Number(($event.target as HTMLInputElement).value))"
              >
              <span class="w-12 shrink-0 text-right font-mono text-xs">{{ zSpeedPercent }}%</span>
            </div>
            <div class="divider my-2" />
            <div class="flex items-center justify-between">
              <button
                type="button"
                class="flex cursor-pointer items-center gap-1 text-sm font-semibold"
                :aria-expanded="openHelp === 'cameraRotate180'"
                @click="toggleHelp('cameraRotate180')"
              >
                Rotate camera 180°
                <Icon :name="openHelp === 'cameraRotate180' ? 'tabler:chevron-up' : 'tabler:chevron-down'" />
              </button>
              <input
                type="checkbox"
                class="toggle toggle-sm toggle-primary"
                aria-label="Rotate camera 180 degrees"
                :checked="cameraRotate180"
                @change="toggleCameraRotate180(($event.target as HTMLInputElement).checked)"
              >
            </div>
            <p v-if="openHelp === 'cameraRotate180'" class="mt-0.5 text-xs text-base-content/70">
              Lets you mount the phone upside down. Each picture is flipped upright before cells are numbered and processed. Saved on this device only.
            </p>
            <div class="divider my-2" />
            <template v-for="(t, i) in TUNING" :key="t.key">
              <p v-if="t.group !== TUNING[i - 1]?.group" class="mt-2 text-sm font-semibold">
                {{ t.group }}
              </p>
              <div class="mt-1 flex items-center justify-between gap-2 text-xs">
                <button
                  type="button"
                  class="flex flex-1 cursor-pointer items-center gap-1 text-left"
                  :aria-expanded="openHelp === t.key"
                  @click="toggleHelp(t.key)"
                >
                  {{ t.label }}
                  <Icon :name="openHelp === t.key ? 'tabler:chevron-up' : 'tabler:chevron-down'" class="shrink-0 opacity-60" />
                </button>
                <input
                  type="number"
                  class="input input-xs w-20"
                  :aria-label="t.label"
                  :min="t.min"
                  :max="t.max"
                  :step="t.step"
                  :value="draft[t.key] ?? tune[t.key]"
                  @input="typeDraft(t.key, $event)"
                  @change="applyTune(t.key, takeDraft(t.key, $event))"
                >
              </div>
              <p v-if="openHelp === t.key" class="mt-0.5 rounded bg-base-300 px-2 py-1 text-xs">
                {{ t.desc }}
                <span class="mt-0.5 block text-base-content/70">
                  App range: {{ t.min }} to {{ t.max }}
                </span>
                <span v-if="'firmware' in t" class="block text-base-content/70">
                  Arm hard limit: {{ t.firmware }}
                </span>
              </p>
            </template>
            <button type="button" class="btn btn-xs btn-ghost mt-2" @click="resetTune">
              Reset to defaults
            </button>
            <p v-if="settingsSaveStatus" class="mt-1 text-xs text-base-content/70" role="status">
              {{ settingsSaveStatus }}
            </p>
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
            :style="{ transform: videoTransform, transformOrigin: 'center center' }"
          />
          <canvas
            v-show="frozen"
            ref="snapshotEl"
            class="absolute inset-0 h-full w-full bg-black object-contain"
            aria-label="Locked board snapshot"
            :style="{ transform: overlayTransform, transformOrigin: 'center center' }"
          />
          <canvas ref="canvasEl" class="hidden" />
          <svg
            v-if="detection"
            class="absolute inset-0 w-full h-full pointer-events-none"
            :viewBox="`0 0 ${frozen?.width || canvasEl?.width || 1} ${frozen?.height || canvasEl?.height || 1}`"
            preserveAspectRatio="xMidYMid meet"
            :style="{ transform: overlayTransform, transformOrigin: 'center center' }"
          >
            <polygon
              :points="detection.map(p => `${p.x},${p.y}`).join(' ')"
              fill="none"
              stroke="lime"
              stroke-width="3"
              opacity="0.7"
            />
            <template v-for="(path, index) in paths" :key="index">
              <template v-if="colorAt(index) === '#000000'">
                <line
                  v-for="(point, i) in path.slice(1)"
                  :key="`outline-${i}`"
                  :x1="path[i]!.x"
                  :y1="path[i]!.y"
                  :x2="point.x"
                  :y2="point.y"
                  stroke="white"
                  stroke-width="18"
                  stroke-linecap="round"
                />
              </template>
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
                :style="{ color: colorAt(i), textShadow: wordShadow(i) }"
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
                  :value="draft[`min-${servo}`] ?? calibLimits[servo]?.min ?? ''"
                  placeholder="min"
                  min="0"
                  max="180"
                  aria-label="Minimum angle"
                  :disabled="!armConnected || armRestLocked"
                  @input="typeDraft(`min-${servo}`, $event)"
                  @change="applyLimit(servo, 'min', Number(takeDraft(`min-${servo}`, $event)))"
                >
                –
                <input
                  type="number"
                  class="input input-xs w-14"
                  :value="draft[`max-${servo}`] ?? calibLimits[servo]?.max ?? ''"
                  placeholder="max"
                  min="0"
                  max="180"
                  aria-label="Maximum angle"
                  :disabled="!armConnected || armRestLocked"
                  @input="typeDraft(`max-${servo}`, $event)"
                  @change="applyLimit(servo, 'max', Number(takeDraft(`max-${servo}`, $event)))"
                >
              </span>
            </div>
            <div class="space-y-1">
              <p class="text-xs text-base-content/70">
                Bulk edit all cell poses.
                Step
                <input
                  v-model.number="bulkStep"
                  type="number"
                  class="input input-xs w-12 mx-1"
                  min="1"
                  max="90"
                  aria-label="Bulk shift step in degrees"
                >°
              </p>
              <div
                v-for="axis in BULK_AXES"
                :key="axis.key"
                class="flex flex-wrap items-center gap-2"
              >
                <span class="text-xs w-16 shrink-0">{{ axis.label }}, all cells</span>
                <button
                  class="btn btn-xs"
                  :disabled="!armConnected || armRestLocked || armSending || bulkBusy || (axis.sides.length > 0 && !approachLoaded)"
                  @click="applyAxisToAllCells(axis, deg => deg - bulkStep)"
                >
                  −{{ bulkStep }}°
                </button>
                <button
                  class="btn btn-xs"
                  :disabled="!armConnected || armRestLocked || armSending || bulkBusy || (axis.sides.length > 0 && !approachLoaded)"
                  @click="applyAxisToAllCells(axis, deg => deg + bulkStep)"
                >
                  +{{ bulkStep }}°
                </button>
                <input
                  v-model.number="bulkDeg[axis.key]"
                  type="number"
                  class="input input-xs w-14"
                  min="0"
                  max="180"
                  :placeholder="axis.label"
                  :aria-label="`${axis.label} angle for all cells`"
                >
                <button
                  class="btn btn-xs"
                  :disabled="!armConnected || armRestLocked || armSending || bulkBusy || (axis.sides.length > 0 && !approachLoaded) || typeof bulkDeg[axis.key] !== 'number'"
                  @click="setAllOnAxis(axis)"
                >
                  Set all
                </button>
                <span v-if="bulkBusy" class="loading loading-spinner loading-xs" />
              </div>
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
                :disabled="!armConnected || armRestLocked || armSending"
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
            <div v-if="calibrateCell !== cellCount" class="space-y-1">
              <p class="text-xs text-base-content/70">
                Approach degrees for cell {{ calibrateCell + 1 }} (X for left/right, Y for top/bottom).
                Blank uses the saved pose.
              </p>
              <div
                v-for="side in APPROACH_SIDES"
                :key="side"
                class="flex items-center gap-2 text-xs"
              >
                <span class="w-20 shrink-0">From {{ side }}</span>
                <input
                  :key="`${calibrateCell}-${side}`"
                  type="number"
                  class="input input-xs w-16"
                  min="0"
                  max="180"
                  step="1"
                  :disabled="!approachLoaded"
                  :value="draft[`${calibrateCell}-${side}`] ?? approachDeg[calibrateCell]?.[side] ?? ''"
                  :placeholder="String(calibSelectedCellPoses?.[side === 'left' || side === 'right' ? 0 : 2] ?? '—')"
                  :aria-label="`Degrees approaching from the ${side}`"
                  @input="typeDraft(`${calibrateCell}-${side}`, $event)"
                  @change="onApproachChange(side, takeDraft(`${calibrateCell}-${side}`, $event))"
                >
                <button
                  type="button"
                  class="btn btn-xs"
                  :disabled="!approachLoaded || !armConnected || !calibLivePose"
                  @click="useLiveApproachDeg(side)"
                >
                  Use current
                </button>
              </div>
            </div>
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
