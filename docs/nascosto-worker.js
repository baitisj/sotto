// Runs nascosto.wasm off the page's thread, for nascosto-demo.html. SPDX-License-Identifier: MIT
import { loadNascosto } from "./nascosto.js";

const FILES = [
  "nascosto.wasm",
  "nascosto-words.npz",
  "nascosto-phones.npz",
];
const SIZE = 8.9e6;                      // bytes, about, for the progress
let got = 0;

async function fetchBytes(name) {
  const r = await fetch(new URL(name, import.meta.url));
  if (!r.ok) throw new Error(`${name}: ${r.status}`);
  const parts = [], reader = r.body.getReader();
  for (let p = await reader.read(); !p.done; p = await reader.read()) {
    parts.push(p.value);
    got += p.value.length;
    postMessage({ loading: Math.min(1, got / SIZE) });
  }
  return new Response(new Blob(parts)).arrayBuffer();
}

const ready = Promise.all(FILES.map(fetchBytes)).then((f) => loadNascosto(...f, (done) => postMessage({ reading: done })));
ready.then(() => postMessage({ ready: true }), (e) => postMessage({ failed: String(e.message || e) }));

onmessage = async ({ data: { voice, text, burst, channel } }) => {
  try {
    const n = await ready, { msg, skipped } = n.pack(text), sent = n.unpack(msg);
    const air = n.send(voice, msg, { burst });
    if (!air) return postMessage({ done: true, tooLong: true, bytes: msg.length });
    const heard = n.channel(air, { ...channel, level: voice.length });
    postMessage({ heard, air, bytes: msg.length, sent, skipped });
    const t = performance.now(), r = n.receive(heard);
    postMessage({ done: true, ...r, words: r.whole ? n.unpack(r.msg) : null, seconds: (performance.now() - t) / 1000, sent });
  } catch (e) {
    postMessage({ failed: String(e.message || e) });
  }
};
