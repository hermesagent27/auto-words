import { getRequestHeader } from "h3";

export default defineEventHandler((event) => {
  const ua = getRequestHeader(event, "user-agent") ?? "";
  return { userAgent: ua };
});
