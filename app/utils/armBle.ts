/**
 * Web Bluetooth client for the auto-words arm.
 *
 * Talks to the HM-10-class BLE-UART bridge on the arm's Atmega328 board.
 * The app is the BLE central; the arm advertises one service with one
 * read/write/notify characteristic carrying our packet protocol.
 *
 * Packet bytes (one packet per write, app -> arm):
 *   [0x01][L][i0..iN]           WORD       play a word path at the firmware's default rate
 *   [0x08][L][stepMs][i0..iN]   WORD_TIMED play a word path, per-degree interpolation delay
 *                                          stepMs (uint8, 10..100ms by app slider; clamped there)
 *   [0x0B][L][step][cMin][cMax][arc][x,y,z x L]  WORD_HUMAN
 *                                          humanized play: L ABSOLUTE XYZ poses
 *                                          (already jittered inside each cell's calibrated
 *                                          range by the app), per-tick cubic ease, slight
 *                                          perpendicular bow (arc uint8 signed degrees),
 *                                          random inter-tile pause in [cMin, cMax] each tile.
 *   [0x02]             REST   move to rest pose
 *   [0x03][servo][delta] JOG   jog one servo, delta is int8 degrees
 *   [0x04]             POSE   request the current servo pose report
 *   [0x05][cell]       GOTO   move to the saved pose for one cell (0..15) or the rest spot (16)
 *   [0x06][cell][s0..s2] SAVE  persist the single 3-angle pose (XYZ) of one cell (0..15), or
 *                              the 3 rest angles for the rest slot (16)
 *   [0x07]             LIST   request all 16 saved poses plus the rest spot (slot 16),
 *                             then per-axis limits and current rest-lock state
 *   [0x09][servo][deg] SET_MIN set the hard lower limit (deg) for one servo
 *   [0x0A][servo][deg] SET_MAX set the hard upper limit (deg) for one servo
 *   Servo index order: 0=X, 1=Z, 2=Y (the gantry axes; the miniArm joints are gone).
 *
 * Arm -> app (notifications), each starts with 0xAA then a type byte:
 *   [0xAA][0x01]          DONE  firmware finished the queued move
 *   [0xAA][0x02][locked]  REST LOCK  red-button rest latch (locked: 1, unlocked: 0)
 *   [0xAA][0x04][s0..s2]  POSE  current commanded servo angles
 *   [0xAA][0x06][cell][s0..s2] POSE entry for one slot: each slot (cells 0..15 and the rest
 *                              spot, 16) reports its plain 3-angle pose
 *   [0xAA][0x08][servo][min][max]  LIMITS hard angle limits for one servo
 *
 * While the red-button REST LOCK is latched on the arm, the firmware ignores
 * all motion/calibration packets (WORD, REST, JOG, GOTO, SAVE); POSE and LIST
 * still answer. The lock state arrives here via the REST LOCK notification.
 */

export const ARM_SERVICE_UUID = "0000ffe0-0000-1000-8000-00805f9b34fb";
export const ARM_CHARACTERISTIC_UUID = "0000ffe1-0000-1000-8000-00805f9b34fb";

export const PACKET = {
  WORD: 0x01,
  WORD_TIMED: 0x08,
  WORD_HUMAN: 0x0B,
  REST: 0x02,
  JOG: 0x03,
  POSE: 0x04,
  GOTO: 0x05,
  SAVE: 0x06,
  LIST: 0x07,
  SET_MIN: 0x09,
  SET_MAX: 0x0A,
  EASE: 0x0C,
} as const;

export const NOTIFY_MAGIC = 0xAA;
export const NOTIFY = {
  DONE: 0x01,
  REST_LOCK: 0x02,
  POSE: 0x04,
  POSE_ENTRY: 0x06,
  LIMITS: 0x08,
} as const;

// Interpolation step-delay bounds the firmware honors on WORD_TIMED. Kept in
// sync with clampMoveStepMs() in auto_words_arm.ino.
export const ARM_STEP_MS_FIRMWARE_MIN = 5;
export const ARM_STEP_MS_FIRMWARE_MAX = 200;

export const SERVO_COUNT = 3; // gantry: X (ch1/D7), Z (ch3/D5), Y (ch5/D3)
export const CELL_COUNT = 16;
export const REST_SLOT = CELL_COUNT;
// Firmware clamps the per-tile random pause band into this range.
export const CELL_PAUSE_FIRMWARE_MIN = 20;
// WORD_HUMAN encodes cMin/cMax as uint8, so on-wire max is 255 ms.
export const CELL_PAUSE_FIRMWARE_MAX = 255;
// Firmware RX buffer is 128 bytes and WORD_HUMAN uses:
// [opcode][L][step][cMin][cMax][curve][x,y,z x L] -> 6 + 3L bytes.
export const WORD_HUMAN_FIRMWARE_MAX_POSES = 40;

export type ArmStatus = "unsupported" | "disconnected" | "connecting" | "connected";

export type ArmBleCallbacks = {
  onStatus?: (status: ArmStatus) => void;
  onDone?: () => void;
  /** Red-button physical rest latch on the arm: true = motion commands locked out. */
  onRestLock?: (locked: boolean) => void;
  /** Current live servo angles, after a POSE request. */
  onPose?: (pose: number[]) => void;
  /** One saved cell pose or the rest pose (3 angles each), after a LIST request. */
  onPoseEntry?: (cell: number, pose: number[]) => void;
  /** Hard angle limits for one axis, after a LIST or SET_MIN/SET_MAX. */
  onLimits?: (servo: number, min: number, max: number) => void;
  onError?: (message: string) => void;
};

async function withTimeout<T>(promise: Promise<T>, ms: number, message: string): Promise<T> {
  let timer: ReturnType<typeof setTimeout> | null = null;
  try {
    return await Promise.race([
      promise,
      new Promise<never>((_, reject) => {
        timer = setTimeout(() => reject(new Error(message)), ms);
      }),
    ]);
  }
  finally {
    if (timer !== null)
      clearTimeout(timer);
  }
}

export function createArmBle(callbacks: ArmBleCallbacks = {}) {
  let device: BluetoothDevice | null = null;
  let characteristic: BluetoothRemoteGATTCharacteristic | null = null;
  let status: ArmStatus = typeof navigator !== "undefined" && "bluetooth" in navigator
    ? "disconnected"
    : "unsupported";

  function setStatus(next: ArmStatus) {
    if (status === next)
      return;
    status = next;
    callbacks.onStatus?.(next);
  }

  function onDisconnect() {
    characteristic = null;
    setStatus("disconnected");
  }

  function handleNotification(event: Event) {
    const target = event.target as BluetoothRemoteGATTCharacteristic | null;
    const value = target?.value;
    if (!value || value.byteLength < 2)
      return;
    if (value.getUint8(0) !== NOTIFY_MAGIC)
      return; // stock firmware chatter (e.g. "OK+..."), ignore
    const type = value.getUint8(1);
    if (type === NOTIFY.DONE) {
      callbacks.onDone?.();
      return;
    }
    if (type === NOTIFY.REST_LOCK && value.byteLength >= 3) {
      callbacks.onRestLock?.(value.getUint8(2) !== 0);
      return;
    }
    if (type === NOTIFY.POSE && value.byteLength >= 2 + SERVO_COUNT) {
      callbacks.onPose?.(Array.from({ length: SERVO_COUNT }, (_, i) => value.getUint8(2 + i)));
      return;
    }
    if (type === NOTIFY.POSE_ENTRY && value.byteLength >= 3 + SERVO_COUNT) {
      const cell = value.getUint8(2);
      const count = value.byteLength - 3; // always 3: every slot carries one pose
      callbacks.onPoseEntry?.(cell, Array.from({ length: count }, (_, i) => value.getUint8(3 + i)));
      return;
    }
    if (type === NOTIFY.LIMITS && value.byteLength >= 5) {
      callbacks.onLimits?.(value.getUint8(2), value.getUint8(3), value.getUint8(4));
    }
  }

  function isSupported(): boolean {
    return typeof navigator !== "undefined" && "bluetooth" in navigator;
  }

  async function ensureConnected(): Promise<boolean> {
    if (!isSupported()) {
      setStatus("unsupported");
      callbacks.onError?.("Web Bluetooth is not available here. Open this page in Bluefy.");
      return false;
    }
    if (characteristic && device?.gatt?.connected)
      return true;
    setStatus("connecting");
    try {
      let targetDevice = device;
      if (!targetDevice) {
        // NOTE: Some HM-10 clones advertise their name but don't include the
        // FFE0 service UUID in the advertisement packet, so requestDevice with
        // a services filter never sees them. acceptAllDevices forces the picker
        // to show every nearby BLE device; we still filter to ARM_SERVICE_UUID
        // after connecting. TODO: Revert to filtered scan once the HM-10 is
        // AT-configured to advertise FFE0 in its broadcast packet.
        const nav = navigator as Navigator & { bluetooth: Bluetooth };
        targetDevice = await nav.bluetooth.requestDevice({
          acceptAllDevices: true,
          optionalServices: [ARM_SERVICE_UUID],
        });
        targetDevice.addEventListener("gattserverdisconnected", onDisconnect);
        device = targetDevice;
      }
      const server = await withTimeout(
        targetDevice.gatt!.connect(),
        10000,
        "Timed out connecting to the arm",
      );
      const service = await withTimeout(
        server.getPrimaryService(ARM_SERVICE_UUID),
        10000,
        "Arm BLE service not found — is the arm flashed with our firmware?",
      );
      characteristic = await withTimeout(
        service.getCharacteristic(ARM_CHARACTERISTIC_UUID),
        10000,
        "Arm BLE characteristic not found",
      );
      await characteristic.startNotifications();
      characteristic.addEventListener("characteristicvaluechanged", handleNotification);
      setStatus("connected");
      return true;
    }
    catch (error: unknown) {
      characteristic = null;
      setStatus("disconnected");
      if (error instanceof Error && error.name === "NotFoundError") {
        // User cancelled the chooser; not an error worth alarming about.
        return false;
      }
      callbacks.onError?.(error instanceof Error ? error.message : String(error));
      return false;
    }
  }

  async function write(bytes: number[], quiet = false): Promise<void> {
    if (!(await ensureConnected()))
      throw new Error("Arm is not connected");
    try {
      await characteristic!.writeValue(new Uint8Array(bytes));
    }
    catch (error: unknown) {
      // A dropped link shows up here when the disconnect event lagged.
      if (device && !device.gatt?.connected)
        onDisconnect();
      if (quiet)
        return; // hold-repeat ticks: a dropped packet must not spam the UI
      throw error;
    }
  }

  async function connect(): Promise<void> {
    await ensureConnected();
  }

  function disconnect(): void {
    if (device && device.gatt?.connected)
      device.gatt.disconnect();
    onDisconnect();
  }

  const send = {
    word: (indices: number[]) => write([PACKET.WORD, indices.length, ...indices]),
    // First queue element carries the per-word slew rate (ms per 1-degree step);
    // the firmware clamps it into ARM_STEP_MS_FIRMWARE_* bounds. Callers always
    // pass [stepMs, ...cells]; the guard just satisfies noUncheckedIndexedAccess.
    wordTimed: (indices: number[]) => {
      const stepMs = indices[0] ?? ARM_STEP_MS_FIRMWARE_MIN;
      return write([PACKET.WORD_TIMED, indices.length - 1, stepMs, ...indices.slice(1)]);
    },
    // Humanized play: poses is L absolute [x,y,z] triples (each already
    // jittered inside its cell's range by the caller); the firmware eases
    // every move, bows the path by `curve` degrees (uint8 signed), and picks
    // a fresh random inter-tile pause inside [cellMin, cellMax] per tile.
    wordHuman: (stepMs: number, cellMin: number, cellMax: number, curve: number, poses: number[]) => {
      const poseCount = Math.floor(poses.length / SERVO_COUNT);
      if (poseCount > WORD_HUMAN_FIRMWARE_MAX_POSES) {
        throw new Error(
          `Word path too long for firmware packet (${poseCount} poses > ${WORD_HUMAN_FIRMWARE_MAX_POSES})`,
        );
      }
      const poseBytes = poses
        .slice(0, poseCount * SERVO_COUNT)
        .map(deg => Math.max(0, Math.min(180, Math.round(deg))));
      return write([
        PACKET.WORD_HUMAN,
        poseCount,
        Math.max(ARM_STEP_MS_FIRMWARE_MIN, Math.min(ARM_STEP_MS_FIRMWARE_MAX, Math.round(stepMs))) & 0xFF,
        Math.max(CELL_PAUSE_FIRMWARE_MIN, Math.min(CELL_PAUSE_FIRMWARE_MAX, Math.round(cellMin))) & 0xFF,
        Math.max(CELL_PAUSE_FIRMWARE_MIN, Math.min(CELL_PAUSE_FIRMWARE_MAX, Math.round(cellMax))) & 0xFF,
        curve & 0xFF,
        ...poseBytes,
      ]);
    },
    rest: () => write([PACKET.REST]),
    jog: (servo: number, delta: number, quiet = false) => write([PACKET.JOG, servo, delta & 0xFF], quiet),
    readPose: (quiet = false) => write([PACKET.POSE], quiet),
    goToPose: (cell: number) => write([PACKET.GOTO, cell]),
    // Every slot saves 3 angles: the cell's single tap pose, or the rest pose.
    savePose: (cell: number, pose: number[]) =>
      write([PACKET.SAVE, cell, ...pose.slice(0, SERVO_COUNT)]),
    listPoses: () => write([PACKET.LIST]),
    setMin: (servo: number, deg: number) => write([PACKET.SET_MIN, servo, Math.max(0, Math.min(180, deg))]),
    setMax: (servo: number, deg: number) => write([PACKET.SET_MAX, servo, Math.max(0, Math.min(180, deg))]),
    // Runtime easing toggle: true = eased (human cubic), false = linear
    // (baseline debug straight-line motion). Applied immediately, no EEPROM.
    setEasing: (eased: boolean, quiet = false) => write([PACKET.EASE, eased ? 1 : 0], quiet),
  };

  return {
    connect,
    disconnect,
    isSupported,
    get connected() { return status === "connected"; },
    get status() { return status; },
    send,
  };
}

export type ArmBle = ReturnType<typeof createArmBle>;
