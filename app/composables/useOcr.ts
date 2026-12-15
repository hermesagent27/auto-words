import type { Worker } from "tesseract.js";

import type { Point } from "~/utils/boardGeometry";
import type { Tile } from "~/utils/solver";

import { isBoardObstructed } from "~/utils/boardObstruction";
import { detectBoardCorners } from "~/utils/detectBoard";
import { isNarrowI } from "~/utils/ocrGlyph";

/**
 * OCR worker pool and OpenCV runtime are module-level singletons so the whole
 * app shares them (and so warmupOcr can boot them ahead of the first frame).
 * Each worker is used by at most one recognize() at a time — Tesseract's WASM
 * heap corrupts when recognizes interleave — so parallel cell OCR takes one
 * worker per in-flight cell.
 */
let cvLoading: Promise<unknown> | null = null;
let workerPool: Promise<Worker>[] | null = null;

const OCR_WORKER_COUNT = 4;
const WORKER_IDLE_TIMEOUT_MS = 2 * 60 * 1000;

const idleWorkers: Worker[] = [];
const waiterQueue: ((worker: Worker) => void)[] = [];
/** Distinct live workers in the pool array — NEVER conflate with waiterQueue.length, which is a different resource. */
let liveWorkerCount = 0;
let idleTimer: ReturnType<typeof setTimeout> | null = null;

async function getCv() {
  if (!cvLoading) {
    cvLoading = import("@techstark/opencv-js").then(mod => mod.default ?? mod).catch((error: unknown) => {
      cvLoading = null;
      throw error;
    });
  }
  return await cvLoading;
}

function getWorkerPool(): Promise<Worker>[] {
  if (!workerPool) {
    workerPool = Array.from({ length: OCR_WORKER_COUNT }, () =>
      import("tesseract.js").then(async ({ createWorker, PSM }) => {
        const worker = await createWorker("eng");
        await worker.setParameters({
          tessedit_pageseg_mode: PSM.SINGLE_BLOCK,
          tessedit_char_whitelist: "ABCDEFGHIJKLMNOPQRSTUVWXYZ",
        });
        return worker;
      }).catch((error: unknown) => {
        workerPool = null;
        throw error;
      }));
  }
  return workerPool;
}

async function terminateIdleWorkers() {
  if (idleWorkers.length !== liveWorkerCount)
    return; // busy — skip this pass rather than rebuild around live workers
  const workers = idleWorkers.splice(0);
  if (workers.length) {
    workerPool = null;
    liveWorkerCount = 0;
  }
  await Promise.allSettled(workers.map(worker => worker.terminate()));
}

function resetIdleTimer() {
  if (idleTimer !== null)
    clearTimeout(idleTimer);
  idleTimer = setTimeout(() => {
    idleTimer = null;
    void terminateIdleWorkers();
  }, WORKER_IDLE_TIMEOUT_MS);
}

export async function acquireOcrWorker(): Promise<Worker> {
  const idle = idleWorkers.pop();
  if (idle)
    return idle;
  // Only spawn while under the cap. A FULL pool queues regardless of queue
  // length — comparing against waiterQueue.length here silently double-spawned
  // and over-subscribed the pool (the bug behind "scratch canvases exceeded").
  if (liveWorkerCount >= OCR_WORKER_COUNT) {
    return await new Promise<Worker>((resolve) => {
      waiterQueue.push(resolve);
    });
  }
  liveWorkerCount++;
  return await getWorkerPool()[liveWorkerCount - 1]!;
}

export function releaseOcrWorker(worker: Worker) {
  const waiter = waiterQueue.shift();
  if (waiter) {
    waiter(worker);
    return;
  }
  idleWorkers.push(worker);
  resetIdleTimer();
}

/**
 * Scratch canvases for cv.imshow → worker.recognize handoffs. Cell OCR runs
 * 16-way parallel, so the canvas must outlive recognize(): a single shared
 * canvas gets overwritten by the next cell's cv.imshow while the previous
 * worker is still reading its pixels, and every concurrent cell then OCRs
 * whichever cell wrote last. Pool size matches the worker pool so no cell
 * ever waits on a canvas its acquireOcrWorker call already serialized.
 */
const scratchCanvases: HTMLCanvasElement[] = [];

function acquireScratchCanvas(): HTMLCanvasElement | null {
  if (scratchCanvases.length < OCR_WORKER_COUNT) {
    const canvas = document.createElement("canvas");
    scratchCanvases.push(canvas);
    return canvas;
  }
  return null;
}

function releaseScratchCanvas(canvas: HTMLCanvasElement) {
  if (!scratchCanvases.includes(canvas))
    scratchCanvases.push(canvas);
}

const MIN_CONFIDENCE = 55;
const WARP_SIZE = 400;

export type GridDetectionResult
  = | { corners: Point[]; obstructed: true }
    | { corners: Point[]; obstructed: false; tiles: Tile[][] };

type CvLike = Record<string, any>;

async function extractCellLetter(cv: CvLike, warped: any, row: number, col: number): Promise<string> {
  const cellSize = WARP_SIZE / 4;
  const inset = Math.floor(cellSize * 0.15);
  const inner = cellSize - inset * 2;
  const cell = warped.roi(new cv.Rect(col * cellSize + inset, row * cellSize + inset, inner, inner));
  const binary = new cv.Mat();
  const labels = new cv.Mat();
  const stats = new cv.Mat();
  const centroids = new cv.Mat();
  try {
    cv.threshold(cell, binary, 0, 255, cv.THRESH_BINARY_INV | cv.THRESH_OTSU);
    const count = cv.connectedComponentsWithStats(binary, labels, stats, centroids, 8, cv.CV_32S);
    let best: { x: number; y: number; width: number; height: number; area: number; centerX: number; distance: number } | null = null;
    for (let i = 1; i < count; i++) {
      const x = stats.intPtr(i, 0)[0] as number;
      const y = stats.intPtr(i, 1)[0] as number;
      const width = stats.intPtr(i, 2)[0] as number;
      const height = stats.intPtr(i, 3)[0] as number;
      const area = stats.intPtr(i, 4)[0] as number;
      const cx = centroids.doublePtr(i, 0)[0] as number;
      const cy = centroids.doublePtr(i, 1)[0] as number;
      const distance = Math.hypot(cx - inner / 2, cy - inner / 2);
      const narrowI = isNarrowI({ width, height, area, centerX: cx }, inner);
      if ((!narrowI && area < inner * inner * 0.025) || area > inner * inner * 0.7
        || (!narrowI && width < inner * 0.12) || height < inner * 0.15
        || width > inner * 0.9 || height > inner * 0.9 || distance > inner * 0.35) {
        continue;
      }
      if (!best || distance < best.distance)
        best = { x, y, width, height, area, centerX: cx, distance };
    }
    if (!best)
      return "";

    const blob = cell.roi(new cv.Rect(best.x, best.y, best.width, best.height));
    try {
      // The [2,2] and [10,3] pair resolves the vast majority of cells; the
      // [2,1] unscaled attempt is the cheap fallback before giving up to the
      // narrow-I heuristic. Ordering and early-exit match the old 6-attempt
      // loop for the configs that survived.
      for (const [padding, factor] of [[2, 2], [10, 3], [2, 1]] as const) {
        const padded = new cv.Mat();
        const scaled = new cv.Mat();
        try {
          cv.copyMakeBorder(blob, padded, padding, padding, padding, padding, cv.BORDER_CONSTANT, new cv.Scalar(255));
          cv.resize(padded, scaled, new cv.Size(padded.cols * factor, padded.rows * factor), 0, 0, cv.INTER_CUBIC);
          cv.threshold(scaled, scaled, 0, 255, cv.THRESH_BINARY | cv.THRESH_OTSU);
          // Take the canvas after the worker: once the worker slot is held,
          // one of the OCR_WORKER_COUNT canvases is free by construction. The
          // fallback keeps an inconsistent state from ever throwing mid-scan
          // (a leaked canvas costs one extra DOM node, not a crashed tick).
          const worker = await acquireOcrWorker();
          const canvas = acquireScratchCanvas() ?? document.createElement("canvas");
          try {
            canvas.width = scaled.cols;
            canvas.height = scaled.rows;
            cv.imshow(canvas, scaled);
            const { data } = await worker.recognize(canvas);
            const text = data.text.trim().toUpperCase();
            if (data.confidence >= MIN_CONFIDENCE && /^[A-Z]$/.test(text))
              return text;
          }
          finally {
            releaseScratchCanvas(canvas);
            releaseOcrWorker(worker);
          }
        }
        finally {
          padded.delete();
          scaled.delete();
        }
      }
      return isNarrowI(best, inner) ? "I" : "";
    }
    finally {
      blob.delete();
    }
  }
  finally {
    cell.delete();
    binary.delete();
    labels.delete();
    stats.delete();
    centroids.delete();
  }
}

/**
 * Warp + OCR a board through known-good corners. Split out of detectGrid so
 * the locked-board fast path (readBoardAtCorners) skips the expensive contour
 * pass entirely. `source` must already be downscaled consistent with the
 * corners' coordinate space (captureSnapshot and detectBoardCorners share the
 * same 1600px-cap canvas, so this holds for the whole pipeline).
 */
async function readWarpedBoard(cv: CvLike, source: HTMLCanvasElement, corners: Point[]): Promise<GridDetectionResult> {
  const src = cv.imread(source);
  const color = new cv.Mat();
  const warped = new cv.Mat();
  const from = cv.matFromArray(4, 1, cv.CV_32FC2, corners.flatMap(p => [p.x, p.y]));
  const to = cv.matFromArray(4, 1, cv.CV_32FC2, [0, 0, WARP_SIZE, 0, WARP_SIZE, WARP_SIZE, 0, WARP_SIZE]);
  const transform = cv.getPerspectiveTransform(from, to);
  try {
    cv.warpPerspective(src, color, transform, new cv.Size(WARP_SIZE, WARP_SIZE), cv.INTER_LINEAR);
    if (isBoardObstructed(color.data, WARP_SIZE))
      return { corners, obstructed: true };
    cv.cvtColor(color, warped, cv.COLOR_RGBA2GRAY);
    const letters = await Promise.all(Array.from({ length: 16 }, (_, index) =>
      extractCellLetter(cv, warped, Math.floor(index / 4), index % 4)));
    const tiles: Tile[][] = [];
    for (let row = 0; row < 4; row++) {
      const cells: Tile[] = [];
      for (let col = 0; col < 4; col++)
        cells.push({ row, col, letter: letters[row * 4 + col] ?? "" });
      tiles.push(cells);
    }
    return { tiles, corners, obstructed: false };
  }
  finally {
    src.delete();
    color.delete();
    warped.delete();
    from.delete();
    to.delete();
    transform.delete();
  }
}

/**
 * Read the board through trusted corners from the current lock, skipping the
 * full contour pass entirely (~50ms vs the ~300-500ms contour pipeline).
 */
export async function readBoardAtCorners(source: HTMLCanvasElement, corners: Point[]): Promise<GridDetectionResult | null> {
  const cv = await getCv() as CvLike;
  return readWarpedBoard(cv, source, corners);
}

/**
 * Boot the OpenCV WASM and the Tesseract worker pool ahead of the first
 * camera frame. Fire-and-forget: hides 1-2s of startup behind the camera
 * permission prompt the user is answering anyway. Safe to call repeatedly —
 * failures only clear the cache when the pool itself failed to construct, so
 * a later real detectGrid call can retry.
 */
export function warmupOcr(): void {
  void getCv().then(() => {}, () => {});
  void Promise.allSettled(getWorkerPool());
}

/** Canvas reused as the detectGrid input so capture does not allocate per tick. */
export function createOcrFrameSource(): (source: HTMLCanvasElement) => HTMLCanvasElement | null {
  const canvas = document.createElement("canvas");
  let context: CanvasRenderingContext2D | null = null;
  return (source: HTMLCanvasElement) => {
    const scale = Math.min(1, 1600 / Math.max(source.width, source.height));
    const width = Math.round(source.width * scale);
    const height = Math.round(source.height * scale);
    if (!width || !height)
      return null;
    if (canvas.width !== width || canvas.height !== height) {
      canvas.width = width;
      canvas.height = height;
      context = null;
    }
    context ??= canvas.getContext("2d");
    if (!context)
      return null;
    context.drawImage(source, 0, 0, width, height);
    return canvas;
  };
}

export function useOcr() {
  const processing = ref(false);
  const error = ref<string | null>(null);

  async function detectGrid(source: HTMLCanvasElement): Promise<GridDetectionResult | null> {
    processing.value = true;
    error.value = null;
    try {
      const cv = await getCv() as Record<string, any>;
      const corners = detectBoardCorners(cv, source);
      if (!corners)
        return null;
      return await readWarpedBoard(cv, source, corners);
    }
    catch (e: unknown) {
      error.value = e instanceof Error ? e.message : String(e);
      return null;
    }
    finally {
      processing.value = false;
    }
  }

  return { processing: readonly(processing), error: readonly(error), detectGrid };
}
