const installer = "https://jatatech.github.io";

export default {
  async fetch(request, env) {
    const url = new URL(request.url);
    const match = /^\/(usb|ota)\/(s31|touch)$/.exec(url.pathname);
    if (!match || url.search) return new Response(null, { status: 404 });
    if (request.method !== "POST") return new Response(null, { status: 405 });

    const [, method, board] = match;
    const origin = method === "usb" ? installer : null;
    if (request.headers.get("Origin") !== origin) return new Response(null, { status: 403 });
    if (request.body && !(await request.body.getReader().read()).done) {
      return new Response(null, { status: 400 });
    }

    const { meta } = await env.DB.prepare(
      "UPDATE installs SET total = total + 1 WHERE board = ? AND method = ?"
    ).bind(board, method).run();
    return new Response(null, {
      status: meta.changes === 1 ? 204 : 503,
      headers: origin ? { "Access-Control-Allow-Origin": origin } : {},
    });
  },
};
