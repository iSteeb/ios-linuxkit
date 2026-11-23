"use strict";
// Fallback fetch() for --jitless Node.js on ios-linuxkit.
//
// Under --jitless V8 cannot compile WebAssembly, so Node's bundled undici
// (whose HTTP parser, llhttp, is a WASM module) is unusable — even with
// /lib/wasm-polyfill.js installed, undici's usage of llhttp does not parse
// responses correctly. This polyfill replaces global fetch with an
// implementation backed by Node's native http/https modules.
//
// Install condition (checked fresh before every install, including the
// deferred ones): WebAssembly is missing, or it is the JS shim from
// /lib/wasm-polyfill.js (non-native code). If a future Node gains a working
// fetch under jitless (native WASM present), this polyfill stands down.
// The check is load-order independent: whether this file is required before
// or after wasm-polyfill.js, the outcome is the same.
if (typeof globalThis.WebAssembly === "undefined" ||
    !String(globalThis.WebAssembly.Module).includes("[native code]")) {

const http = require("http"),
      https = require("https"),
      { URL: U } = require("url"),
      zlib = require("zlib");

// --- header normalization -------------------------------------------------
// fetch() accepts headers as: plain object, Map, [ [name, value], ... ],
// or a Headers instance — on either init.headers or a Request input.
// Node's http.request only handles plain objects, and Object.assign on a
// Headers instance copies nothing (no enumerable own properties), which
// silently dropped Authorization headers and caused provider 401s.
function headersToPlain(source) {
  const out = Object.create(null);
  if (!source) return out;
  if (Array.isArray(source)) {                  // [ [k, v], ... ] — check first:
    for (const pair of source) {                 // arrays also have .entries(),
      out[String(pair[0]).toLowerCase()] = String(pair[1]); // which yields indexes
    }
  } else if (typeof source.entries === "function") { // Headers, Map
    for (const [k, v] of source.entries()) out[String(k).toLowerCase()] = String(v);
  } else if (typeof source.forEach === "function") {   // Headers (older)
    source.forEach((v, k) => { out[String(k).toLowerCase()] = String(v); });
  } else {
    for (const [k, v] of Object.entries(source)) out[String(k).toLowerCase()] = String(v);
  }
  return out;
}

function collectHeaders(input, init) {
  return Object.assign(
    headersToPlain(input && typeof input.headers !== "undefined" ? input.headers : null),
    headersToPlain(init && init.headers)
  );
}

// --- body normalization ----------------------------------------------------
async function collectBody(input, init) {
  const body = init && init.body !== undefined && init.body !== null
    ? init.body
    : (input && typeof input.body !== "undefined" && input.body !== null ? input.body : null);
  if (body === null) return undefined;
  if (typeof body === "string") return Buffer.from(body);
  if (Buffer.isBuffer(body)) return body;
  if (body instanceof Uint8Array) return Buffer.from(body);
  if (typeof body === "object" && typeof body.getReader === "function") { // ReadableStream
    const chunks = [];
    const reader = body.getReader();
    for (;;) {
      const { done, value } = await reader.read();
      if (done) break;
      chunks.push(Buffer.from(value));
    }
    return Buffer.concat(chunks);
  }
  return Buffer.from(JSON.stringify(body)); // plain object fallback
}

class R {
  constructor(b, s, t, h, u) {
    this._buf = b; this.status = s; this.statusText = t;
    this.ok = s >= 200 && s < 300; this.redirected = false; this.url = u; this._h = h;
    this.headers = {
      get: k => h[k.toLowerCase()] || null,
      has: k => k.toLowerCase() in h,
      entries: () => Object.entries(h),
      forEach: fn => Object.entries(h).forEach(([k, v]) => fn(v, k)),
    };
  }
  async text() { return this._buf.toString("utf8"); }
  async json() { return JSON.parse(this._buf.toString("utf8")); }
  arrayBuffer() { return this._buf.buffer.slice(this._buf.byteOffset, this._buf.byteOffset + this._buf.byteLength); }
  // Minimal ReadableStream over the buffered body. This is NOT incremental
  // (the full response has already arrived), but it keeps streaming consumers
  // (SSE readers, response.body.getReader() users) functional.
  get body() {
    const buf = this._buf; let done = false;
    const encoder = { encode: s => Buffer.from(s, "utf8") }; // no TextEncoder dependency
    return {
      getReader() {
        return {
          read() {
            if (done) return Promise.resolve({ done: true, value: undefined });
            done = true;
            return Promise.resolve({ done: false, value: encoder.encode(buf.toString("utf8")) });
          },
          releaseLock() {},
        };
      },
      tee() { return [this.body, this.body]; },
      get locked() { return false; },
    };
  }
  clone() { return new R(this._buf, this.status, this.statusText, this._h, this.url); }
}

function shouldInstall() {
  return typeof globalThis.WebAssembly === "undefined" ||
    !String(globalThis.WebAssembly.Module).includes("[native code]");
}

async function _fetch(input, init) {
  init = init || {};
  const url = typeof input === "string" ? new U(input) : new U(input.url || input);
  const method = String(init.method || (input && input.method) || "GET").toUpperCase();
  const headers = collectHeaders(input, init);
  const mod = url.protocol === "https:" ? https : http;
  const ro = {
    hostname: url.hostname,
    port: url.port || (url.protocol === "https:" ? 443 : 80),
    path: url.pathname + url.search,
    method,
    headers,
  };
  const body = await collectBody(input, init);
  if (body !== undefined && !("content-length" in headers)) ro.headers["content-length"] = String(body.length);

  return new Promise((resolve, reject) => {
    const req = mod.request(ro, res => {
      if (res.statusCode >= 301 && res.statusCode <= 308 && res.headers.location) {
        req.destroy();
        _fetch(new U(res.headers.location, url).href, init).then(resolve, reject);
        return;
      }
      const chunks = [];
      let s = res;
      const enc = res.headers["content-encoding"];
      if (enc === "gzip") s = res.pipe(zlib.createGunzip());
      else if (enc === "deflate") s = res.pipe(zlib.createInflate());
      else if (enc === "br") s = res.pipe(zlib.createBrotliDecompress());
      s.on("data", c => chunks.push(c));
      s.on("end", () => {
        const body = Buffer.concat(chunks);
        resolve(new R(body, res.statusCode, res.statusMessage, res.headers, url.href));
      });
      s.on("error", reject);
    });
    req.on("error", reject);
    const signal = init.signal || (input && input.signal);
    if (signal) {
      const onAbort = () => { req.destroy(new Error("This operation was aborted")); };
      if (signal.aborted) { onAbort(); return; }
      signal.addEventListener("abort", onAbort, { once: true });
      req.on("close", () => signal.removeEventListener("abort", onAbort));
    }
    if (body !== undefined) req.write(body);
    req.end();
  });
}

function install() {
  if (!shouldInstall()) return false;
  globalThis.fetch = _fetch;
  return true;
}
// Replace globalThis.fetch immediately and also on next tick (to catch
// bootstrap override). Each attempt re-checks the install condition, so a
// working native fetch (or a later-loaded real WASM runtime) is never
// clobbered.
install();
process.nextTick(install);
setImmediate(install);
}
