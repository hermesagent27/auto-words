// server/api/arm/poses.post.ts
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

const POSES_PATH = "data/arm-poses.json";
const CELL_COUNT = 16;
const SERVO_COUNT = 3; // gantry: X (ch1/D7), Z (ch3/D5), Y (ch5/D3)
// Every slot (cells 0..15 and the rest spot, 16) stores a plain 3-angle pose.

/**
 * Persist the calibrated arm poses to data/arm-poses.json in the GitHub repo.
 * Body: { poses: Record<cell, angles> } where every slot (cells 0..15 and
 * slot 16, the rest spot) is a 3-angle [X,Z,Y] pose. Requires
 * GITHUB_TOKEN (contents write) and GITHUB_REPO.
 */
export default defineEventHandler(async (event) => {
  const body = await readBody<{ poses?: Record<string, number[]> }>(event);
  const input = body?.poses ?? {};

  const sanitized: Record<string, number[]> = {};
  for (const [key, value] of Object.entries(input)) {
    const cell = Number.parseInt(key, 10);
    if (!Number.isFinite(cell) || cell < 0 || cell > CELL_COUNT)
      continue;
    if (!Array.isArray(value) || value.length !== SERVO_COUNT)
      continue;
    if (!value.every(v => Number.isFinite(v) && v >= 0 && v <= 180))
      continue;
    sanitized[String(cell)] = value.map(v => Math.round(v));
  }

  const config = useRuntimeConfig();
  if (!config.githubToken || !config.githubRepo)
    return { saved: false, persisted: "local", message: "GitHub token not configured on the server" };

  const api = `https://api.github.com/repos/${config.githubRepo}/contents/${POSES_PATH}`;

  const payload = JSON.stringify({ poses: sanitized, updatedAt: new Date().toISOString() }, null, 2);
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
          message: "Update calibrated arm poses",
          content,
          ...(sha ? { sha } : {}),
        },
      });
      return { saved: true, persisted: "github", count: Object.keys(sanitized).length };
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
