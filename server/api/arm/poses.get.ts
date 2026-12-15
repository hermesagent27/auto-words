// server/api/arm/poses.get.ts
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
    "X-GitHub-Api-Version": "2022-11-28",
    "User-Agent": "auto-words",
  };
}

const POSES_PATH = "data/arm-poses.json";

/**
 * Load the persisted arm poses from GitHub. Returns an empty map when the file
 * doesn't exist yet, the token isn't configured, or the read fails — the UI
 * can always fall back to a fresh LIST against the arm.
 */
export default defineEventHandler(async () => {
  const config = useRuntimeConfig();
  if (!config.githubToken || !config.githubRepo)
    return { poses: {}, persisted: "local" };

  const api = `https://api.github.com/repos/${config.githubRepo}/contents/${POSES_PATH}`;
  try {
    const remote = await $fetch<GithubFile>(api, { headers: headers(config.githubToken) });
    const text = Buffer.from(remote.content, "base64").toString("utf-8");
    const parsed = JSON.parse(text) as { poses?: Record<string, number[]> };
    const poses: Record<number, number[]> = {};
    for (const [key, value] of Object.entries(parsed.poses ?? {})) {
      const cell = Number.parseInt(key, 10);
      if (Number.isFinite(cell) && Array.isArray(value))
        poses[cell] = value;
    }
    return { poses, persisted: "github" };
  }
  catch (e: unknown) {
    const err = e as { statusCode?: number };
    if (err?.statusCode === 404)
      return { poses: {}, persisted: "github" };
    return { poses: {}, persisted: "local" };
  }
});
