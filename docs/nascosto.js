// Nascosto's hiss link in the browser (or node 22): nascosto.wasm, built from nascosto/c, and its word tables.
// Audio is a Float32Array, 16 kHz mono. SPDX-License-Identifier: MIT
export const FS = 16000;

// The .npy arrays of a .npz file, by name, as raw bytes
async function unzip(buf) {
  const b = new Uint8Array(buf), v = new DataView(b.buffer, b.byteOffset, b.length), out = {};
  let e = b.length - 22;
  while (e >= 0 && v.getUint32(e, true) !== 0x06054b50) e--;
  if (e < 0) throw new Error("not a .npz file");
  for (let at = v.getUint32(e + 16, true), left = v.getUint16(e + 10, true); left; left--) {
    const how = v.getUint16(at + 10, true), size = v.getUint32(at + 20, true), nameLen = v.getUint16(at + 28, true);
    const name = new TextDecoder().decode(b.subarray(at + 46, at + 46 + nameLen)), local = v.getUint32(at + 42, true);
    const from = local + 30 + v.getUint16(local + 26, true) + v.getUint16(local + 28, true);
    let data = b.slice(from, from + size);
    if (how === 8)
      data = new Uint8Array(await new Response(new Blob([data]).stream().pipeThrough(new DecompressionStream("deflate-raw"))).arrayBuffer());
    const head = data[6] === 1 ? 10 + data[8] + 256 * data[9] : 12 + new DataView(data.buffer).getUint32(8, true);
    out[name.replace(/\.npy$/, "")] = data.subarray(head);
    at += 46 + nameLen + v.getUint16(at + 30, true) + v.getUint16(at + 32, true);
  }
  return out;
}

// wasm, words, phones: the bytes of nascosto.wasm, nascosto-words.npz and nascosto-phones.npz
export async function loadNascosto(wasm, words, phones, onProgress = () => {}) {
  const none = new Proxy({}, { get: () => () => 52 });          // the C library's system calls: none is needed
  const { instance } = await WebAssembly.instantiate(wasm, { env: { progress: onProgress }, wasi_snapshot_preview1: none });
  const x = instance.exports, mem = () => new Uint8Array(x.memory.buffer);
  x._initialize?.();
  const alloc = (bytes) => {
    const p = x.alloc(bytes);
    if (!p) throw new Error("out of memory");
    return p;
  };
  const put = (bytes, room = bytes.length) => { const p = alloc(room); mem().set(bytes, p); return p; };
  const str = (s) => put(new TextEncoder().encode(s + "\0"));
  const cstr = (p) => { const m = mem(); return new TextDecoder().decode(m.slice(p, m.indexOf(0, p))); };
  const putAudio = (a) => { const p = alloc(8 * a.length); new Float64Array(x.memory.buffer, p, a.length).set(a); return p; };
  const audio = (p, n) => Float32Array.from(new Float64Array(x.memory.buffer, p, n));
  for (const file of [words, phones])
    for (const [name, data] of Object.entries(await unzip(file))) x.words_set(str(name), put(data), data.length);
  if (x.words_ready() !== 1) throw new Error("the word tables are incomplete");

  // Runs f with its allocations freed after
  const using = (f) => {
    const kept = [], keep = (p) => (kept.push(p), p);
    try { return f(keep); } finally { kept.forEach((p) => x.release(p)); }
  };
  return {
    // text -> { msg, skipped }: what was not sent, if anything
    pack: (text, startMs = 0) => using((keep) => {
      const out = keep(alloc(4096)), skipped = keep(alloc(1000));
      const n = x.pack_text(keep(str(text)), startMs, out, 4096, skipped, 1000);
      if (n < 0) throw new Error("this text does not fit in a message");
      return { msg: mem().slice(out, out + n), skipped: cstr(skipped) };
    }),
    // null when the bytes are not a message
    unpack: (msg) => using((keep) => {
      const out = keep(alloc(16384));
      return x.unpack_text(keep(put(msg)), msg.length, out, 16384) < 0 ? null : cstr(out);
    }),
    // voice + message -> what goes on the air; null when the voice is too short for it
    send: (voice, msg, { burst = 1, prep = true } = {}) => using((keep) => {
      const out = keep(alloc(8 * x.send_len(voice.length, msg.length, burst)));
      const n = x.send(keep(putAudio(voice)), voice.length, keep(put(msg)), msg.length, burst, prep ? 1 : 0, out);
      if (n === -2) return null;
      if (n <= 0) throw new Error("sending failed");
      return audio(out, n);
    }),
    // level: snr counts from the first so many samples. fading: 0 none, 1 good, 2 moderate, 3 poor
    channel: (pcm, { snr = 0, offset = 0, filter = true, fading = 0, level = 0, seed = 1 } = {}) => using((keep) => {
      const p = keep(putAudio(pcm));
      if (x.channel(p, pcm.length, snr, offset, filter ? 1 : 0, fading, level, seed) < 0) throw new Error("the channel failed");
      return audio(p, pcm.length);
    }),
    // The neural voice: the bytes of nascosto-voice.bin and nascosto-sounds.npz, once
    loadVoice: async (voice, sounds) => {
      const s = (await unzip(sounds)).sounds;
      x.words_set(str("sounds"), put(s), s.length);
      const bytes = new Uint8Array(voice), p = put(bytes), ok = x.voice_set(p, bytes.length);
      x.release(p);
      if (ok !== 1) throw new Error("the voice file is damaged");
    },
    // the received audio up to voiceEnd, and the words read from it -> the voice again
    speak: (pcm, words, offset = 0) => using((keep) => {
      const out = keep(alloc(8 * pcm.length));
      if (x.speak(keep(putAudio(pcm)), pcm.length, offset, keep(str(words)), out) < 0) throw new Error("the voice failed");
      return audio(out, pcm.length);
    }),
    receive: (pcm) => using((keep) => {
      if (x.receive(keep(putAudio(pcm)), pcm.length) < 0) throw new Error("receiving failed");
      const at = x.got_msg();
      return {
        locked: !!x.got_locked(),
        whole: !!x.got_whole(),
        packets: x.got_packets(),
        burst: x.got_burst(),
        rereads: x.got_rereads(),
        offset: x.got_df(),
        evidence: x.got_evidence(),
        voiceEnd: x.got_voice_end(),     // where the burst starts, if there is one
        msg: mem().slice(at, at + x.got_len()),
      };
    }),
  };
}
