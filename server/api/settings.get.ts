// server/api/settings.get.ts
import { Buffer } from "node:buffer";

const SETTINGS_PATH = "data/settings.json";

/**
 * Load app settings from GitHub. persisted: "local" means the read failed, so
 * the client must not save over the file.
 */
export default defineEventHandler(async () => {
  const config = useRuntimeConfig();
  if (!config.githubToken || !config.githubRepo)
    return { settings: {}, persisted: "local" };

  try {
    const remote = await $fetch<{ content: string }>(
      `https://api.github.com/repos/${config.githubRepo}/contents/${SETTINGS_PATH}`,
      {
        headers: {
          "Authorization": `Bearer ${config.githubToken}`,
          "Accept": "application/vnd.github+json",
          "X-GitHub-Api-Version": "2022-11-28",
          "User-Agent": "auto-words",
        },
      },
    );
    const parsed = JSON.parse(Buffer.from(remote.content, "base64").toString("utf-8"));
    return { settings: parsed.settings ?? {}, persisted: "github" };
  }
  catch (e: unknown) {
    const err = e as { statusCode?: number };
    // No file yet: the first save creates it.
    return { settings: {}, persisted: err?.statusCode === 404 ? "github" : "local" };
  }
});
