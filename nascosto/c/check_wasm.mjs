// docs/nascosto.wasm through docs/nascosto.js under node: words -> message -> hiss under a voice -> noise -> words.
//   node nascosto/c/check_wasm.mjs [VOICE.f32 "its words" [OUT.f32]]
// VOICE.f32 is raw 16 kHz float32; without one, a synthetic voice. OUT.f32 gets what went on the air (for
// tests/test_c_port.py, which compares it with the native library's).
import { readFileSync, writeFileSync } from "node:fs";
import { fileURLToPath } from "node:url";
import { dirname, join } from "node:path";

const docs = join(dirname(fileURLToPath(import.meta.url)), "..", "..", "docs");
const { loadNascosto, FS } = await import(join(docs, "nascosto.js"));
const read = (f) => readFileSync(join(docs, f));
const t0 = Date.now();
let told = 0;
const n = await loadNascosto(read("nascosto.wasm"), read("nascosto-words.npz"), read("nascosto-phones.npz"), (p) => { told = p; });
console.log(`loaded in ${Date.now() - t0} ms`);

function vowel(seconds) {                // a gliding comb of harmonics in syllables of 1.2 s
  const x = new Float32Array(Math.round(seconds * FS));
  let phi = 0;
  for (let i = 0; i < x.length; i++) {
    const t = i / FS, f0 = 120 + 15 * Math.sin(2 * Math.PI * 0.3 * t), u = t % 1.5;
    phi += 2 * Math.PI * f0 / FS;
    const env = u > 1.2 ? 0 : Math.min(1, u / 0.05, (1.2 - u) / 0.05);
    for (let k = 1; k * f0 < 3800; k++) {
      const f = k * f0, a = Math.exp(-(((f - 700) / 500) ** 2)) + 0.5 * Math.exp(-(((f - 1500) / 400) ** 2)) + 0.05;
      x[i] += 0.02 * env * a / Math.sqrt(k) * Math.cos(k * phi + k * k);
    }
  }
  return x;
}

let ok = true;
const check = (c, what) => { console.log((c ? "ok   " : "FAIL ") + what); ok &&= !!c; };
const [file, words, out] = process.argv.slice(2);
const voice = file ? new Float32Array(new Uint8Array(readFileSync(file)).buffer) : vowel(10);
const text = words ?? "the quick brown fox jumps over the lazy dog near the radio tower at noon";

const { msg, skipped } = n.pack(text);
check(!skipped, `"${text}" is ${msg.length} bytes`);
const sent = n.unpack(msg);
for (const [burst, snr] of [[1, -10], [0, 0]]) {
  let t = Date.now();
  const air = n.send(voice, msg, { burst });
  const ms = Date.now() - t;
  if (burst && out) writeFileSync(out, new Uint8Array(air.buffer));
  const heard = n.channel(air, { snr, offset: 40, level: voice.length });
  t = Date.now();
  const r = n.receive(heard);
  check(r.whole && n.unpack(r.msg) === sent, `burst ${burst} s, ${snr} dB: "${r.whole ? n.unpack(r.msg) : ""}", ` +
    `${r.offset.toFixed(1)} Hz off, sent in ${ms} ms, read in ${Date.now() - t} ms`);
}
await n.loadVoice(read("nascosto-voice.bin"), read("nascosto-sounds.npz"));
const t1 = Date.now(), spoken = n.speak(n.channel(voice, { snr: 0, offset: 40 }), sent, 40);
const loud = spoken.reduce((a, v) => Math.max(a, Math.abs(v)), 0);
check(spoken.length === voice.length && Math.abs(loud - 0.6) < 1e-3, `the voice was rebuilt in ${Date.now() - t1} ms`);
const r = n.receive(n.channel(voice, { snr: 10 }));
check(!r.whole && !r.packets, `the voice without hiss carries nothing (locked ${r.locked})`);
check(told > 0.9, "progress was told");
console.log(ok ? "all ok" : "FAILED");
process.exit(ok ? 0 : 1);
