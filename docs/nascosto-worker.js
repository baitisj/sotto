// Runs nascosto.wasm off the page's thread, for nascosto-demo.html. SPDX-License-Identifier: MIT
import { loadNascosto } from "./nascosto.js";

const FILES = [
  "nascosto.wasm",
  "nascosto-words.npz",
  "nascosto-phones.npz",
];
const VOICE = [
  "nascosto-voice.bin",
  "nascosto-sounds.npz",
];

// size: bytes in all, about, for the progress
async function fetchAll(names, size) {
  let got = 0;
  return Promise.all(names.map((name) => fetchBytes(name, (n) => postMessage({ loading: Math.min(1, (got += n) / size) }))));
}

async function fetchBytes(name, tell) {
  const r = await fetch(new URL(name, import.meta.url));
  if (!r.ok) throw new Error(`${name}: ${r.status}`);
  const parts = [], reader = r.body.getReader();
  for (let p = await reader.read(); !p.done; p = await reader.read()) {
    parts.push(p.value);
    tell(p.value.length);
  }
  return new Response(new Blob(parts)).arrayBuffer();
}

const ready = fetchAll(FILES, 8.9e6).then((f) => loadNascosto(...f, (done) => postMessage({ reading: done })));
ready.then(() => postMessage({ ready: true }), (e) => postMessage({ failed: String(e.message || e) }));

let voiced = null;
async function speak({ heard, words, offset }) {
  const n = await ready;
  voiced ??= fetchAll(VOICE, 16.6e6).then((f) => n.loadVoice(...f));
  try { await voiced; } catch (e) { voiced = null; throw e; }
  const t = performance.now(), spoken = n.speak(heard, words, offset);
  postMessage({ spoken, seconds: (performance.now() - t) / 1000 });
}

onmessage = async ({ data: { voice, text, burst, channel, rebuild } }) => {
  try {
    if (rebuild) return await speak(rebuild);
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
