defineEventHandler((event) => {
  const ua = getRequestHeader(event, "user-agent") ?? "";
  return { userAgent: ua };
});
