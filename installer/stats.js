const base = "/bluetooth-bridge-for-sendspin/";
if (location.origin === "https://jatatech.github.io" &&
    [base, base + "index.html"].includes(location.pathname)) {
  const counter = "INSTALL_COUNTER_HOST";
  const token = "CF_WEB_ANALYTICS_TOKEN";

  if (counter) window.addEventListener("bridge-installed", ({ detail }) => {
    const board = ["s31", "touch"].find(id => detail === id + "/manifest.json");
    if (!board) return;
    fetch(`https://${counter}/usb/${board}`, {
      method: "POST", credentials: "omit", referrerPolicy: "no-referrer", keepalive: true
    }).catch(() => {});
  });

  if (token) {
    const beacon = document.createElement("script");
    beacon.type = "module";
    beacon.src = "https://static.cloudflareinsights.com/beacon.min.js";
    beacon.dataset.cfBeacon = JSON.stringify({ token, spa: false });
    document.head.append(beacon);
  }
}
