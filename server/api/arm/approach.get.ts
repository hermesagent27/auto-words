// server/api/arm/approach.get.ts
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

const APPROACH_PATH = "data/arm-approach.json";
const CELL_COUNT = 16;
const SIDES = ["left", "right", "top", "bottom"];

/**
 * Load the per-cell approach degrees from GitHub. persisted: "local" means the
 * read failed, so the client must not save over the file.
 */
export default defineEventHandler(async () => {
  const config = useRuntimeConfig();
  if (!config.githubToken || !config.githubRepo)
    return { approach: {}, persisted: "local" };

  const api = `https://api.github.com/repos/${config.githubRepo}/contents/${APPROACH_PATH}`;
  try {
    const remote = await $fetch<GithubFile>(api, { headers: headers(config.githubToken) });
    const text = Buffer.from(remote.content, "base64").toString("utf-8");
    const parsed = JSON.parse(text) as { approach?: Record<string, Record<string, number>> };
    const approach: Record<string, Record<string, number>> = {};
    for (const [key, value] of Object.entries(parsed.approach ?? {})) {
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
    return { approach, persisted: "github" };
  }
  catch (e: unknown) {
    const err = e as { statusCode?: number };
    if (err?.statusCode === 404)
      return { approach: {}, persisted: "github" };
    return { approach: {}, persisted: "local" };
  }
});
