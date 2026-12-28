// server/api/settings.post.ts
import { Buffer } from "node:buffer";

const SETTINGS_PATH = "data/settings.json";

type SettingsBody = {
  settings?: {
    suggestion?: string;
    armSpeedPercent?: number;
    zSpeedPercent?: number;
    tune?: Record<string, number>;
    twoHanded?: boolean;
    manualSlots?: number[];
  };
};

/**
 * Persist app settings to data/settings.json in the GitHub repo.
 * Body: { settings: { suggestion, armSpeedPercent, zSpeedPercent, tune, twoHanded, manualSlots } }
 */
export default defineEventHandler(async (event) => {
  const input = (await readBody<SettingsBody>(event))?.settings;
  if (!input?.tune)
    throw createError({ statusCode: 400, statusMessage: "Missing settings" });

  const settings = {
    suggestion: input.suggestion === "longest" ? "longest" : "score",
    armSpeedPercent: Number.isFinite(input.armSpeedPercent) ? input.armSpeedPercent : undefined,
    zSpeedPercent: Number.isFinite(input.zSpeedPercent) ? input.zSpeedPercent : undefined,
    tune: Object.fromEntries(Object.entries(input.tune).filter(([, v]) => Number.isFinite(v))),
    twoHanded: input.twoHanded === true,
    manualSlots: Array.isArray(input.manualSlots)
      ? input.manualSlots.filter(n => Number.isInteger(n) && n >= 1 && n <= 10)
      : undefined,
  };

  const config = useRuntimeConfig();
  if (!config.githubToken || !config.githubRepo)
    return { saved: false, message: "GitHub token not configured on the server" };

  const api = `https://api.github.com/repos/${config.githubRepo}/contents/${SETTINGS_PATH}`;
  const headers = {
    "Authorization": `Bearer ${config.githubToken}`,
    "Accept": "application/vnd.github+json",
    "X-GitHub-Api-Version": "2022-11-28",
    "User-Agent": "auto-words",
  };
  const fail = (e: unknown, fallback: string) => {
    const err = e as { statusCode?: number; data?: { message?: string } };
    return createError({
      statusCode: 502,
      statusMessage: `${fallback} (HTTP ${err?.statusCode ?? "unknown"}${err?.data?.message ? `: ${err.data.message}` : ""})`,
    });
  };

  let sha: string | undefined;
  try {
    sha = (await $fetch<{ sha: string }>(api, { headers })).sha;
  }
  catch (e: unknown) {
    if ((e as { statusCode?: number })?.statusCode !== 404)
      throw fail(e, "GitHub read failed");
  }

  const payload = JSON.stringify({ settings, updatedAt: new Date().toISOString() }, null, 2);
  try {
    await $fetch(api, {
      method: "PUT",
      headers,
      body: {
        message: "Update app settings",
        content: Buffer.from(payload, "utf-8").toString("base64"),
        ...(sha ? { sha } : {}),
      },
    });
  }
  catch (e: unknown) {
    throw fail(e, "GitHub commit failed");
  }

  return { saved: true };
});
