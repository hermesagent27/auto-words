// scripts/test-combos.mts
// Smoke for suggestedCombinations: the top-K playable-combination search.
// Same toy fixture family as the solver fixtures (4x4 board, tiny trie).
// Run: node --experimental-strip-types --test scripts/test-combos.mts

import assert from "node:assert/strict";
import { test } from "node:test";

import type { Tile } from "../app/utils/solver.ts";

import { suggestedCombinations, suggestedWords, Trie } from "../app/utils/solver.ts";

function boardFromRows(rows: string[]): Tile[][] {
  return rows.map((row, r) =>
    [...row].map((letter, c) => ({ letter, row: r, col: c })),
  );
}

const WORDS = [
  "deal",
  "dealt",
  "aled",
  "lead",
  "dale",
  "daleth",
  "jade",
  "jaded",
  "dj",
  "deax",
  "jx",
  "xk",
  "zjx",
  "jxk",
];

function trieWith(words: string[]): Trie {
  const trie = new Trie();
  for (const w of words)
    trie.insert(w);
  return trie;
}

test("top combo matches the legacy best play", () => {
  const board = boardFromRows(["ED..", "A...", "L...", "ZJXK"]);
  const trie = trieWith(WORDS);
  const best = suggestedWords(board, trie, "score");
  const combos = suggestedCombinations(board, trie, "score", 3);
  assert.ok(combos.length >= 1);
  assert.deepEqual(
    combos[0]!.map(word => word.word),
    best.map(word => word.word),
    "combination 0 should be the same play the legacy best search returns",
  );
});

test("distinct combos each have a unique word set", () => {
  const board = boardFromRows(["ED..", "A...", "L...", "ZJXK"]);
  const trie = trieWith(WORDS);
  const combos = suggestedCombinations(board, trie, "score", 3);
  const keys = combos.map(combo => combo.map(word => word.word).join(""));
  assert.equal(new Set(keys).size, keys.length, "combos must be distinct word sets");
});

test("combos are capped by count and never empty on a wordless board", () => {
  const board = boardFromRows(["ED..", "A...", "L...", "ZJXK"]);
  const trie = trieWith(WORDS);
  assert.ok(suggestedCombinations(board, trie, "score", 2).length <= 2);
  const empty = suggestedCombinations(boardFromRows(["....", "....", "....", "...."]), trie, "score", 3);
  assert.equal(empty.length, 0);
});
