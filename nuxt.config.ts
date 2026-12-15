import tailwindcss from "@tailwindcss/vite";

import pkg from "./package.json" with { type: "json" };
// https://nuxt.com/docs/api/configuration/nuxt-config
export default defineNuxtConfig({
  compatibilityDate: "2025-07-15",
  devtools: { enabled: true },
  modules: [
    "@nuxt/eslint",
    "@nuxt/hints",
    "@nuxt/icon",
    "@nuxtjs/color-mode",
  ],
  colorMode: {
    preference: "system",
    fallback: "light",
  },
  css: ["~/assets/css/main.css"],
  eslint: {
    config: {
      standalone: false,
    },
  },
  vite: {
    plugins: [
      tailwindcss(),
    ],
  },
  nitro: {
    preset: "vercel",
    sourceMap: false,
  },
  runtimeConfig: {
    authPassword: process.env.APP_PASSWORD || process.env.AUTH_PASSWORD || "changeme",
    githubToken: process.env.GITHUB_TOKEN || "",
    githubRepo: process.env.GITHUB_REPO || "hermesagent27/auto-words",
    public: {
      appVersion: pkg.version,
    },
  },
});
