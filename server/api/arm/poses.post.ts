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
const SERVO_COUNT = 4; // gripper removed: fixed stylus tip on the wrist

/**
 * Persist the calibrated arm poses (16 board cells + slot 16 for the rest
 * spot) to data/arm-poses.json in the GitHub repo. Body: { poses: Record<cell,
 * [s0..s3]> }. Requires GITHUB_TOKEN (contents write) and GITHUB_REPO.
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
    if (!value.every(v => Number.isFinite(v) && v >= 0 && v <= 255))
      continue;
    sanitized[String(cell)] = value.map(v => Math.round(v));
  }

  const config = useRuntimeConfig();
  if (!config.githubToken || !config.githubRepo)
    return { saved: false, persisted: "local", message: "GitHub token not configured on the server" };

  const api = `https://api.github.com/repos/${config.githubRepo}/contents/${POSES_PATH}`;

  let sha: string | undefined;
  try {
    const remote = await $fetch<GithubFile>(api, { headers: headers(config.githubToken) });
    sha = remote.sha;
  }
  catch (e: unknown) {
    const err = e as { statusCode?: number };
    if (err?.statusCode !== 404)
      throw createError({ statusCode: 502, statusMessage: await githubError(e, "GitHub read failed") });
  }

  const payload = JSON.stringify({ poses: sanitized, updatedAt: new Date().toISOString() }, null, 2);
  try {
    await $fetch(api, {
      method: "PUT",
      headers: headers(config.githubToken),
      body: {
        message: "Update calibrated arm poses",
        content: Buffer.from(payload, "utf-8").toString("base64"),
        ...(sha ? { sha } : {}),
      },
    });
  }
  catch (e: unknown) {
    throw createError({ statusCode: 502, statusMessage: await githubError(e, "GitHub commit failed") });
  }

  return { saved: true, persisted: "github", count: Object.keys(sanitized).length };
});
