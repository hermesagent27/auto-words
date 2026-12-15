import { createError, getCookie } from "h3";

export default defineEventHandler((event) => {
  const path = event.path || event.node.req.url || "";

  // Skip auth endpoints, login page, and the no-auth UA echo used for
  // debugging Bluefy/Web Bluetooth support from the device itself.
  if (path.startsWith("/api/auth/") || path === "/login" || path === "/api/echo")
    return;

  const config = useRuntimeConfig();

  // Check shared marketplace cookie first, then app-specific cookie
  const sharedAuth = getCookie(event, "app-auth");
  const appAuth = getCookie(event, "words-auth");

  const validShared = sharedAuth && sharedAuth === config.authPassword;
  const validApp = appAuth && appAuth === config.authPassword;

  if (!validShared && !validApp) {
    throw createError({ statusCode: 401, statusMessage: "Unauthorized" });
  }
});
