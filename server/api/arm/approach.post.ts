// server/api/arm/approach.post.ts
import { Buffer } from "node:buffer";

type GithubFile = {
  sha: string;
  content: string;
  encoding: string;
};

function headers(token: string) {
  return {
    "Authorization": `Bearer ${token}`,
    "Accept": "application/vnd.github+json",
    "Content-Type": "application/json",
    "X-GitHub-Api-Version": "2022-11-28",
    "User-Agent": "auto-words",
  };
}

async function githubError(e: unknown, fallback: string) {
  const err = e as { statusCode?: number; statusMessage?: string; data?: { message?: string } };
  const detail = err?.data?.message || err?.statusMessage;
  return `${fallback} (HTTP ${err?.statusCode ?? "unknown"}${detail ? `: ${detail}` : ""})`;
}

const APPROACH_PATH = "data/arm-approach.json";
const CELL_COUNT = 16;
const SIDES = ["left", "right", "top", "bottom"];

/**
 * Persist the per-cell approach degrees to data/arm-approach.json.
 * Body: { approach: Record<cell, { left?, right?, top?, bottom? }> }
 */
export default defineEventHandler(async (event) => {
  const body = await readBody<{ approach?: Record<string, Record<string, number>> }>(event);
  if (!body?.approach)
    throw createError({ statusCode: 400, statusMessage: "Missing approach" });

  const approach: Record<string, Record<string, number>> = {};
  for (const [key, value] of Object.entries(body.approach)) {
    const cell = Number(key);
    if (!Number.isInteger(cell) || cell < 0 || cell >= CELL_COUNT)
      continue;
    const tile: Record<string, number> = {};
    for (const side of SIDES) {
      const deg = value?.[side];
      if (typeof deg === "number" && deg >= 0 && deg <= 180)
        tile[side] = Math.round(deg);
    }
    if (Object.keys(tile).length)
      approach[String(cell)] = tile;
  }

  const config = useRuntimeConfig();
  if (!config.githubToken || !config.githubRepo)
    return { saved: false, persisted: "local", message: "GitHub token not configured on the server" };

  const api = `https://api.github.com/repos/${config.githubRepo}/contents/${APPROACH_PATH}`;

  const payload = JSON.stringify({ approach, updatedAt: new Date().toISOString() }, null, 2);
  const content = Buffer.from(payload, "utf-8").toString("base64");
  const reqHeaders = headers(config.githubToken);

  // The poses and approach syncs can hit this branch at the same time (bulk
  // axis edits schedule both). When the branch head moves between our sha read
  // and the PUT, GitHub answers 409 Conflict — re-read the sha and retry once
  // before surfacing a 502.
  let lastError: unknown;
  for (let attempt = 0; attempt < 2; attempt++) {
    let sha: string | undefined;
    try {
      const remote = await $fetch<GithubFile>(api, { headers: reqHeaders });
      sha = remote.sha;
    }
    catch (e: unknown) {
      const err = e as { statusCode?: number };
      if (err?.statusCode !== 404)
        throw createError({ statusCode: 502, statusMessage: await githubError(e, "GitHub read failed") });
    }

    try {
      await $fetch(api, {
        method: "PUT",
        headers: reqHeaders,
        body: {
          message: "Update arm approach degrees",
          content,
          ...(sha ? { sha } : {}),
        },
      });
      return { saved: true, persisted: "github", count: Object.keys(approach).length };
    }
    catch (e: unknown) {
      lastError = e;
      const err = e as { statusCode?: number };
      if (err?.statusCode !== 409)
        break;
    }
  }
  throw createError({ statusCode: 502, statusMessage: await githubError(lastError, "GitHub commit failed") });
});
