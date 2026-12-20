// Run after installer/build.py. Exercise the packaged page without making requests.
import assert from "node:assert/strict";
import { createHash } from "node:crypto";
import { readFileSync, readdirSync } from "node:fs";
import { runInNewContext } from "node:vm";

const site = process.argv[2] || ".pio/pages";
const read = path => readFileSync(`${site}/${path}`);
const boards = ["s31", "touch"];
for (const board of boards) {
  const manifest = JSON.parse(read(`${board}/manifest.json`));
  assert.deepEqual(manifest.builds[0].parts, [
    { path: "bootloader.bin", offset: 0x2000 },
    { path: "partitions.bin", offset: 0x8000 },
    { path: "otadata.bin", offset: 0x1a000 },
    { path: "firmware.bin", offset: 0x20000 },
  ]);
  assert.deepEqual(read(`${board}/otadata.bin`), Buffer.alloc(8192, 0xff));
  const firmware = read(`${board}/firmware.bin`);
  if (process.env.INSTALL_COUNTER_HOST) {
    assert(firmware.includes(`https://${process.env.INSTALL_COUNTER_HOST}/ota/${board}`));
    assert(read("stats.js").includes(process.env.INSTALL_COUNTER_HOST));
  }
  if (process.env.CF_WEB_ANALYTICS_TOKEN) assert(read("stats.js").includes(process.env.CF_WEB_ANALYTICS_TOKEN));
  assert.deepEqual(JSON.parse(read(`${board}/update.json`)), {
    board, version: manifest.version, size: firmware.length,
    sha256: createHash("sha256").update(firmware).digest("hex"),
  });
}

const dialog = readdirSync(`${site}/esp-web-tools`).find(name => name.startsWith("install-dialog-"));
const bundle = read(`esp-web-tools/${dialog}`).toString();
assert.match(bundle, /baudrate:921600,enableTracing:/);

// Exercise the bundled USB-UART transport and reset routines on the same port.
// DTR selects download mode when RTS releases reset.
const signals = [];
const port = { setSignals({ dataTerminalReady, requestToSend }) {
  const [dtr, rts] = signals.at(-1) ?? [false, false];
  signals.push([dataTerminalReady ?? dtr, requestToSend ?? rts]);
}};
const serial = bundle.slice(bundle.indexOf("class Zs{"), bundle.indexOf("class tr{"));
const reset = bundle.slice(bundle.indexOf("const rn=async"), bundle.indexOf("class an{"));
await runInNewContext(`${serial};${reset};(async () => {
  const transport = new Zs(port);
  await new js(transport, 50).reset();
  await rn(transport, {after: () => new Qs(transport).reset()});
})()`, { port, setTimeout: done => done(), wt: async () => {} });
const releases = signals.filter(([, rts], i) => !rts && signals[i - 1]?.[1]);
assert.deepEqual(releases, [[true, false], [false, false]], "Enter download mode, then boot firmware");
assert.deepEqual(signals.at(-1), [false, false]);

// Leave the serial reconnect pending while checking the install callback.
const callback = bundle.match(/this\._installState=t,.*?(?=\}\),this\.port,this\.manifestPath,)/)[0];
const stats = read("stats.js").toString()
  .replace(/const counter = .*?;/, 'const counter = "counter.example";')
  .replace(/const token = .*?;/, 'const token = "test";');
const origin = "https://jatatech.github.io";
const pathname = "/bluetooth-bridge-for-sendspin/";
for (const location of [{ origin, pathname }, { origin: "http://localhost", pathname }, { origin, pathname: "/" }]) {
  const active = location.origin === origin && location.pathname === pathname;
  const posts = [], scripts = [];
  const context = {
    location, window: new EventTarget(), CustomEvent, wt: () => new Promise(() => {}),
    document: { createElement: () => ({ dataset: {} }), head: { append: script => scripts.push(script) } },
    fetch: async (url, options) => {
      posts.push({ url, ...options });
      throw new Error("Blocked");
    },
  };
  runInNewContext(stats, context);
  assert.equal(scripts.length, active ? 1 : 0);
  const receive = runInNewContext(`(function(t) { ${callback} })`, context);
  for (const board of [...boards, "unknown"]) {
    const count = posts.length;
    for (const state of ["preparing", "writing", "error"]) {
      receive.call({ manifestPath: `${board}/manifest.json` }, { state });
      assert.equal(posts.length, count);
    }
    receive.call({ manifestPath: `${board}/manifest.json` }, { state: "finished" });
  }
  assert.deepEqual(posts, active ? boards.map(board => ({
    url: `https://counter.example/usb/${board}`, method: "POST",
    credentials: "omit", referrerPolicy: "no-referrer", keepalive: true,
  })) : []);
}
