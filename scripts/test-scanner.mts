import assert from "node:assert/strict";
import { test } from "node:test";

import { projectBoardPoint } from "../app/utils/boardGeometry.ts";
import { isBoardObstructed } from "../app/utils/boardObstruction.ts";
import { createBoardConsensus, createWordChangeMonitor, currentConfirmedBoard, hasEnoughReadableTiles } from "../app/utils/consensus.ts";
import { isNarrowI } from "../app/utils/ocrGlyph.ts";
import { solveBoard, suggestedWords, Trie } from "../app/utils/solver.ts";

function board(rows: string[]) {
  return rows.map((letters, row) =>
    [...letters].map((letter, col) => ({ row, col, letter: letter === "." ? "" : letter })));
}

function dictionary(...words: string[]) {
  const trie = new Trie();
  for (const word of words)
    trie.insert(word);
  return trie;
}

test("narrow I detection rejects short, off-center and irregular marks", () => {
  const glyph = { width: 4, height: 33, area: 132, centerX: 34 };
  assert.equal(isNarrowI(glyph, 70), true);
  assert.equal(isNarrowI({ ...glyph, height: 12, area: 48 }, 70), false);
  assert.equal(isNarrowI({ ...glyph, centerX: 20 }, 70), false);
  assert.equal(isNarrowI({ ...glyph, area: 60 }, 70), false);
});

test("Q consumes one tile but scores the spelled letters QU", () => {
  const tiles = board(["QIT.", "....", "....", "...."]);
  const result = solveBoard(tiles, dictionary("quit", "qit"));
  assert.deepEqual(result.map(word => [word.word, word.score, word.path.length]), [["quit", 4, 3]]);
});

test("QU tile values count both spelled letters when ranking words", () => {
  const tiles = board([".IT.", "ABC.", "....", "...."]);
  tiles[0]![0]!.letter = "QU";
  assert.deepEqual(suggestedWords(tiles, dictionary("quit", "abc")).map(word => [word.word, word.score]), [["quit", 4], ["abc", 3]]);
});

test("alternate paths leave room for non-overlapping words of the same length", () => {
  const tiles = board(["CAT.", "CA..", "R...", "...."]);
  const result = suggestedWords(tiles, dictionary("cat", "car"));
  assert.deepEqual(result.map(word => word.word), ["cat", "car"]);
  const cells = result.flatMap(word => word.path.map(step => `${step.row},${step.col}`));
  assert.equal(new Set(cells).size, cells.length);
});

test("four-letter boards show multiple words instead of one maximum word", () => {
  const tiles = board(["TONE", "CAT.", "....", "...."]);
  const result = suggestedWords(tiles, dictionary("tone", "to", "ne", "cat"));
  assert.deepEqual(result.map(word => [word.word, word.score]), [["tone", 4], ["cat", 3]]);
  const cells = result.flatMap(word => word.path.map(step => `${step.row},${step.col}`));
  assert.equal(new Set(cells).size, cells.length);
});

test("five-letter boards show non-overlapping words", () => {
  const tiles = board(["ABCD", "EFGH", "IJKL", "...."]);
  const result = suggestedWords(tiles, dictionary("abcdh", "efgji", "abef", "cdg"));
  assert.deepEqual(result.map(word => [word.word, word.score]), [["abcdh", 5], ["efgji", 5]]);
  const cells = result.flatMap(word => word.path.map(step => `${step.row},${step.col}`));
  assert.equal(new Set(cells).size, cells.length);
});

test("longest words are shown with other long non-overlapping words", () => {
  const tiles = board(["ABCD", "EFGH", "IJKL", "...."]);
  const result = suggestedWords(tiles, dictionary("abcdhl", "efgji", "ef", "gji"));
  assert.deepEqual(result.map(word => [word.word, word.score]), [["abcdhl", 6], ["efgji", 5]]);
});

test("partial boards only use confirmed letters", () => {
  const tiles = board(["CAT.", "....", "....", "...."]);
  assert.deepEqual(suggestedWords(tiles, dictionary("cat")).map(word => word.word), ["cat"]);
});

test("longest mode leads with the bigger word over a higher-scoring small word", () => {
  const tiles = board(["ED..", "A...", "L...", "ZJXK"]);
  const dict = dictionary("deal", "jxk", "zjx", "xk", "jx");
  const scoring = suggestedWords(tiles, dict, "score");
  const longest = suggestedWords(tiles, dict, "longest");
  // 420pt 3-tile JXK outranks 300pt 4-tile DEAL on points, not on length.
  assert.equal(scoring[0]!.word, "jxk");
  assert.equal(longest[0]!.word, "deal");
  for (const result of [scoring, longest]) {
    const cells = result.flatMap(word => word.path.map(step => `${step.row},${step.col}`));
    assert.equal(new Set(cells).size, cells.length);
  }
});

test("suggestedWords defaults to score mode", () => {
  const tiles = board(["ED..", "A...", "L...", "ZJXK"]);
  const dict = dictionary("deal", "jxk", "zjx", "xk", "jx");
  assert.deepEqual(
    suggestedWords(tiles, dict).map(word => word.word),
    suggestedWords(tiles, dict, "score").map(word => word.word),
  );
});

test("longest mode prefers higher points between overlapping equal-length words", () => {
  // ZEAL (z+e+a+l = 8) and DEAL (d+e+a+l = 6) share the E,A,L cells so only
  // one can be picked. Both 4 tiles; longest mode must fall through to the
  // score tiebreak and pick ZEAL. Regression guard for "two 5 letter words"
  // (same length, different points) in Tristan's request.
  const tiles = board(["ZEAL", "DXK.", "....", "...."]);
  const longest = suggestedWords(tiles, dictionary("zeal", "deal"), "longest");
  assert.equal(longest[0]!.word, "zeal");
});

test("longest mode plays higher-point equal-length word first when both fit", () => {
  // Two disjoint 5-letter snakes: ZXVJK (sum 19 = 1235) and ABCDE (sum 8 = 520).
  // Both fit on the board non-overlapping. Same length -> score breaks the tie
  // in both selection AND playback order.
  const tiles = board(["ABE.", ".CD.", ".VJK", "ZX.."]);
  const longest = suggestedWords(tiles, dictionary("abcde", "zxvjk"), "longest");
  assert.deepEqual(longest.map(word => word.word), ["zxvjk", "abcde"]);
});

test("consensus requires consecutive matching reads and retains transient misses", () => {
  const consensus = createBoardConsensus();
  const a = board(["A...", "....", "....", "...."]);
  const b = board(["B...", "....", "....", "...."]);
  const blank = board(["....", "....", "....", "...."]);
  assert.equal(consensus.update(a)[0]![0]!.letter, "");
  assert.equal(consensus.update(blank)[0]![0]!.letter, "");
  assert.equal(consensus.update(a)[0]![0]!.letter, "");
  assert.equal(consensus.update(a)[0]![0]!.letter, "A");
  assert.equal(consensus.update(b)[0]![0]!.letter, "A");
  assert.equal(consensus.update(b)[0]![0]!.letter, "B");
  assert.equal(consensus.update(blank)[0]![0]!.letter, "B");
  assert.equal(consensus.update(blank)[0]![0]!.letter, "B");
  assert.equal(consensus.update(blank)[0]![0]!.letter, "");
});

test("an interrupted scan preserves confirmed letters but breaks consecutive votes", () => {
  const consensus = createBoardConsensus();
  const a = board(["A...", "....", "....", "...."]);
  const b = board(["B...", "....", "....", "...."]);
  consensus.update(a);
  consensus.update(a);
  assert.equal(consensus.update(b)[0]![0]!.letter, "A");
  consensus.interrupt();
  assert.equal(consensus.update(b)[0]![0]!.letter, "A");
  assert.equal(consensus.update(b)[0]![0]!.letter, "B");
});

test("a snapshot needs 13 confirmed tiles that match the current reads", () => {
  const confirmed = board(["ABCD", "EFGH", "IJKL", "M..."]);
  assert.equal(hasEnoughReadableTiles(confirmed), true);
  assert.equal(hasEnoughReadableTiles(board(["ABCD", "EFGH", "IJKL", "...."])), false);
  assert.equal(hasEnoughReadableTiles(currentConfirmedBoard(confirmed, board(["ABCD", "EFGH", "IJKL", "X..."]))), false);
});

test("dark obstructions block a board, but skin-colored tiles and small glyphs do not", () => {
  const size = 400;
  const pixels = new Uint8Array(size * size * 4).fill(240);
  function patch(width: number, height: number, color: number[]) {
    for (let y = 20; y < 20 + height; y++) {
      for (let x = 20; x < 20 + width; x++) {
        const index = (y * size + x) * 4;
        pixels[index] = color[0]!;
        pixels[index + 1] = color[1]!;
        pixels[index + 2] = color[2]!;
      }
    }
  }
  patch(15, 30, [25, 25, 25]);
  assert.equal(isBoardObstructed(pixels, size), false);
  patch(45, 50, [198, 130, 94]);
  assert.equal(isBoardObstructed(pixels, size), false);
  patch(60, 60, [28, 28, 28]);
  assert.equal(isBoardObstructed(pixels, size), true);
});

test("locked words refresh only after every path has a confirmed changed tile", () => {
  const original = board(["ABCD", "EFGH", "IJKL", "MNOP"]);
  const words = [
    { word: "abc", score: 3, path: [{ row: 0, col: 0 }, { row: 0, col: 1 }] },
    { word: "abc", score: 3, path: [{ row: 1, col: 0 }, { row: 1, col: 1 }] },
  ];
  const monitor = createWordChangeMonitor(original, words);
  const consensus = createBoardConsensus();
  consensus.update(original);
  assert.deepEqual(monitor.update(consensus.update(original)), { count: 0, total: 2, complete: false });
  const first = board(["XBCD", "EFGH", "IJKL", "MNOP"]);
  assert.equal(monitor.update(consensus.update(first)).count, 0);
  assert.deepEqual(monitor.update(consensus.update(first)), { count: 1, total: 2, complete: false });
  const blank = board(["ABCD", ".FGH", "IJKL", "MNOP"]);
  assert.equal(monitor.update(consensus.update(blank)).count, 1);
  const second = board(["ABCD", "EYGH", "IJKL", "MNOP"]);
  assert.equal(monitor.update(consensus.update(second)).complete, false);
  assert.deepEqual(monitor.update(consensus.update(second)), { count: 2, total: 2, complete: true });
  assert.equal(createWordChangeMonitor(original, []).update(original).complete, false);
});

test("locked paths require readable current tiles and matching confirmed changes", () => {
  const original = board(["ABCD", "EFGH", "IJKL", "MNOP"]);
  const words = [{ word: "abc", score: 3, path: [{ row: 0, col: 0 }, { row: 0, col: 1 }] }];
  const monitor = createWordChangeMonitor(original, words);
  const changed = board(["XBCD", "EFGH", "IJKL", "MNOP"]);
  assert.equal(monitor.update(changed, board(["X.CD", "EFGH", "IJKL", "MNOP"])).complete, false);
  assert.equal(monitor.update(changed, original).complete, false);
  assert.equal(monitor.update(changed, board(["XBCD", "EFGH", "IJKL", "M..."])).complete, true);
});

test("more than two locked words refresh after the first confirmed path change", () => {
  const original = board(["ABCD", "EFGH", "IJKL", "MNOP"]);
  const words = [
    { word: "abc", score: 3, path: [{ row: 0, col: 0 }, { row: 0, col: 1 }] },
    { word: "efg", score: 3, path: [{ row: 1, col: 0 }, { row: 1, col: 1 }] },
    { word: "ijk", score: 3, path: [{ row: 2, col: 0 }, { row: 2, col: 1 }] },
  ];
  const monitor = createWordChangeMonitor(original, words);
  const consensus = createBoardConsensus();
  consensus.update(original);
  assert.deepEqual(monitor.update(consensus.update(original)), { count: 0, total: 3, complete: false });
  const changed = board(["XBCD", "EFGH", "IJKL", "MNOP"]);
  assert.equal(monitor.update(consensus.update(changed), changed).complete, false);
  assert.deepEqual(monitor.update(consensus.update(changed), changed), { count: 1, total: 3, complete: true });
});

test("overlay projection follows perspective rather than bilinear interpolation", () => {
  const corners = [{ x: 0, y: 0 }, { x: 100, y: 0 }, { x: 80, y: 100 }, { x: 20, y: 100 }];
  assert.deepEqual(projectBoardPoint(corners, 0, 0), corners[0]);
  assert.deepEqual(projectBoardPoint(corners, 1, 1), corners[2]);
  const center = projectBoardPoint(corners, 0.5, 0.5);
  assert.ok(Math.abs(center.x - 50) < 1e-8);
  assert.ok(Math.abs(center.y - 62.5) < 1e-8);
});

