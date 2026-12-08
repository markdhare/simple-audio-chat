// simple-audio-chat — SAC-MFSK16-FD v1 Modem, Concatenated FEC & Protocol (JS)
// Bit-exact wire-compatible implementation matching the Windows C++ executable.

(function (root, factory) {
  if (typeof module === 'object' && module.exports) {
    module.exports = factory();
  } else {
    root.SAC = factory();
  }
})(typeof self !== 'undefined' ? self : this, function () {
  'use strict';

  const PROTOCOL_VERSION = 1;
  const MAX_NICK_BYTES = 24;
  const MAX_BODY_BYTES = 160;
  const MIN_FRAME_BYTES = 10;
  const MAX_FRAME_BYTES = 215;

  const NUM_TONES = 16;
  const TONE_SPACING_HZ = 100.0;
  const BASEBAND_SR = 4000.0;
  const TWO_PI = 2.0 * Math.PI;

  const PacketType = {
    Chat: 1,
    Presence: 2,
    Leave: 3,
    Ping: 4,
    Pong: 5
  };

  const FecProfile = {
    MaxReliable: 0,
    Fast: 1,
    UltraRobust: 2
  };

  const FrequencyBand = {
    NearUltrasonic: 0,
    HighUltrasonic: 1,
    CompatHigh: 2,
    AudibleTest: 3
  };

  function getFecParams(profile) {
    switch (profile) {
      case FecProfile.Fast:
        return { rsParity: 12, punctured23: true, longSymbols: false };
      case FecProfile.UltraRobust:
        return { rsParity: 32, punctured23: false, longSymbols: true };
      case FecProfile.MaxReliable:
      default:
        return { rsParity: 16, punctured23: false, longSymbols: false };
    }
  }

  function fecProfileName(profile) {
    switch (profile) {
      case FecProfile.Fast: return 'Fast (2/3 Viterbi + RS-12)';
      case FecProfile.UltraRobust: return 'Ultra Long-Range (1/2 Viterbi + RS-32, 40ms)';
      default: return 'Max FEC (1/2 Viterbi + RS-16)';
    }
  }

  function getBandSpec(band) {
    switch (band) {
      case FrequencyBand.HighUltrasonic:
        return { band, name: 'High Ultrasonic (18.7-20.2 kHz)', fStart: 18700, fCenter: 19450, fEnd: 20200 };
      case FrequencyBand.CompatHigh:
        return { band, name: 'Compat High (16.5-18.0 kHz)', fStart: 16500, fCenter: 17250, fEnd: 18000 };
      case FrequencyBand.AudibleTest:
        return { band, name: 'Audible Test (2.0-3.5 kHz)', fStart: 2000, fCenter: 2750, fEnd: 3500 };
      case FrequencyBand.NearUltrasonic:
      default:
        return { band: FrequencyBand.NearUltrasonic, name: 'Near-Ultrasonic (18.0-19.5 kHz)', fStart: 18000, fCenter: 18750, fEnd: 19500 };
    }
  }

  // ==========================================================================
  // UTF-8 helpers (works identically in Browser & Node)
  // ==========================================================================
  const textEncoder = new TextEncoder();
  const textDecoder = new TextDecoder('utf-8', { fatal: false });

  function utf8Encode(str) {
    return textEncoder.encode(str || '');
  }

  function utf8Decode(bytes) {
    return textDecoder.decode(bytes);
  }

  function truncateUtf8Bytes(str, maxBytes) {
    const raw = utf8Encode(str);
    if (raw.length <= maxBytes) return raw;
    let len = maxBytes;
    while (len > 0 && (raw[len] & 0xC0) === 0x80) len--;
    return raw.subarray(0, len);
  }

  // ==========================================================================
  // CRCs
  // ==========================================================================
  function crc8(data, len) {
    let crc = 0;
    const n = len !== undefined ? len : data.length;
    for (let i = 0; i < n; i++) {
      crc ^= data[i];
      for (let b = 0; b < 8; b++) {
        crc = (crc & 0x80) ? (((crc << 1) ^ 0x07) & 0xFF) : ((crc << 1) & 0xFF);
      }
    }
    return crc;
  }

  function crc16Ccitt(data, len) {
    let crc = 0xFFFF;
    const n = len !== undefined ? len : data.length;
    for (let i = 0; i < n; i++) {
      crc ^= (data[i] << 8);
      for (let b = 0; b < 8; b++) {
        crc = (crc & 0x8000) ? (((crc << 1) ^ 0x1021) & 0xFFFF) : ((crc << 1) & 0xFFFF);
      }
    }
    return crc;
  }

  // ==========================================================================
  // Bit helpers: popcount, Gray4, exact 64-bit SplitMix64 hop PRNG
  // ==========================================================================
  function popcount32(x) {
    x = x - ((x >>> 1) & 0x55555555);
    x = (x & 0x33333333) + ((x >>> 2) & 0x33333333);
    return (((x + (x >>> 4)) & 0x0F0F0F0F) * 0x01010101) >>> 24;
  }

  function toGray4(v) {
    return (v ^ (v >> 1)) & 0x0F;
  }

  const MASK64 = 0xFFFFFFFFFFFFFFFFn;
  const HOP_CACHE = new Uint8Array(4096);
  let hopCacheInit = false;

  function computeHopNibble(symIdx) {
    let x = (BigInt(symIdx) + 0x9E3779B97F4A7C15n) & MASK64;
    x = ((x ^ (x >> 30n)) * 0xBF58476D1CE4E5B9n) & MASK64;
    x = ((x ^ (x >> 27n)) * 0x94D049BB133111EBn) & MASK64;
    x = (x ^ (x >> 31n)) & MASK64;
    return Number(x & 0x0Fn);
  }

  function prngHopNibble(symIdx) {
    if (!hopCacheInit) {
      for (let i = 0; i < HOP_CACHE.length; i++) HOP_CACHE[i] = computeHopNibble(i);
      hopCacheInit = true;
    }
    return symIdx < HOP_CACHE.length ? HOP_CACHE[symIdx] : computeHopNibble(symIdx);
  }

  // ==========================================================================
  // Extended Binary Golay (24, 12) Code — exact Soft-ML decoder
  // ==========================================================================
  const GOLAY_TABLE = new Uint32Array(4096);
  let golayInit = false;

  function initGolay() {
    if (golayInit) return;
    const poly = 0xAE3;
    for (let d = 0; d < 4096; d++) {
      let rem = d << 11;
      for (let bit = 22; bit >= 11; bit--) {
        if (rem & (1 << bit)) rem ^= (poly << (bit - 11));
      }
      const code23 = (d << 11) | (rem & 0x7FF);
      const parity = popcount32(code23) & 1;
      GOLAY_TABLE[d] = ((code23 << 1) | parity) >>> 0;
    }
    golayInit = true;
  }

  function golayEncode(data12) {
    initGolay();
    return GOLAY_TABLE[data12 & 0x0FFF];
  }

  function golayDecodeSoft(llr24, offset) {
    initGolay();
    const off = offset || 0;
    const t0 = new Float32Array(256);
    const t1 = new Float32Array(256);
    const t2 = new Float32Array(256);
    for (let v = 0; v < 256; v++) {
      let s0 = 0, s1 = 0, s2 = 0;
      for (let b = 0; b < 8; b++) {
        const sign = ((v >> (7 - b)) & 1) ? 1.0 : -1.0;
        s0 += sign * llr24[off + b];
        s1 += sign * llr24[off + 8 + b];
        s2 += sign * llr24[off + 16 + b];
      }
      t0[v] = s0; t1[v] = s1; t2[v] = s2;
    }
    let bestScore = -Infinity;
    let bestWord = 0;
    for (let i = 0; i < 4096; i++) {
      const c = GOLAY_TABLE[i];
      const sc = t0[(c >>> 16) & 0xFF] + t1[(c >>> 8) & 0xFF] + t2[c & 0xFF];
      if (sc > bestScore) {
        bestScore = sc;
        bestWord = i;
      }
    }
    return bestWord;
  }

  // ==========================================================================
  // Reed-Solomon over GF(2^8), poly 0x11D
  // ==========================================================================
  const GF_EXP = new Uint8Array(512);
  const GF_LOG = new Uint8Array(256);
  let rsInit = false;

  function initRS() {
    if (rsInit) return;
    let x = 1;
    for (let i = 0; i < 255; i++) {
      GF_EXP[i] = x;
      GF_LOG[x] = i;
      x <<= 1;
      if (x & 0x100) x ^= 0x11D;
    }
    for (let i = 255; i < 512; i++) GF_EXP[i] = GF_EXP[i - 255];
    GF_LOG[0] = 0;
    rsInit = true;
  }

  function gfMul(a, b) {
    if (a === 0 || b === 0) return 0;
    return GF_EXP[GF_LOG[a] + GF_LOG[b]];
  }

  function gfDiv(a, b) {
    if (a === 0) return 0;
    let d = GF_LOG[a] - GF_LOG[b];
    if (d < 0) d += 255;
    return GF_EXP[d];
  }

  function rsGeneratorPoly(parityLen) {
    let g = [1];
    for (let i = 0; i < parityLen; i++) {
      const root = GF_EXP[i];
      const next = new Array(g.length + 1).fill(0);
      for (let j = 0; j < g.length; j++) {
        next[j] ^= g[j];
        next[j + 1] ^= gfMul(g[j], root);
      }
      g = next;
    }
    return g;
  }

  function rsEncode(data, parityLen) {
    initRS();
    if (parityLen === 0) return new Uint8Array(data);
    const gen = rsGeneratorPoly(parityLen);
    const parity = new Uint8Array(parityLen);
    for (let i = 0; i < data.length; i++) {
      const fb = data[i] ^ parity[0];
      for (let j = 0; j + 1 < parityLen; j++) {
        parity[j] = parity[j + 1] ^ gfMul(gen[j + 1], fb);
      }
      parity[parityLen - 1] = gfMul(gen[parityLen], fb);
    }
    const out = new Uint8Array(data.length + parityLen);
    out.set(data, 0);
    out.set(parity, data.length);
    return out;
  }

  function rsDecode(cw, parityLen) {
    initRS();
    const n = cw.length;
    if (parityLen === 0) return { ok: true, corrected: 0, data: cw };
    if (n <= parityLen || n > 255) return { ok: false, corrected: 0, data: cw };

    // 1. Syndromes
    const S = new Uint8Array(parityLen);
    let anyNz = false;
    for (let j = 0; j < parityLen; j++) {
      const alphaJ = GF_EXP[j];
      let val = 0;
      for (let i = 0; i < n; i++) val = gfMul(val, alphaJ) ^ cw[i];
      S[j] = val;
      if (val !== 0) anyNz = true;
    }
    if (!anyNz) return { ok: true, corrected: 0, data: cw };

    // 2. Berlekamp-Massey
    let C = new Uint8Array(parityLen + 1);
    let B = new Uint8Array(parityLen + 1);
    C[0] = 1; B[0] = 1;
    let L = 0, m = 1, b = 1;
    for (let step = 0; step < parityLen; step++) {
      let d = S[step];
      for (let i = 1; i <= L; i++) d ^= gfMul(C[i], S[step - i]);
      if (d === 0) {
        m++;
      } else {
        const T = new Uint8Array(C);
        const coef = gfDiv(d, b);
        for (let i = 0; i + m <= parityLen; i++) {
          C[i + m] ^= gfMul(coef, B[i]);
        }
        if (2 * L <= step) {
          L = step + 1 - L;
          B = T;
          b = d;
          m = 1;
        } else {
          m++;
        }
      }
    }
    if (L === 0 || L > Math.floor(parityLen / 2)) return { ok: false, corrected: 0, data: cw };

    // 3. Chien search
    const errIdx = [], errX = [], errXinv = [];
    for (let idx = 0; idx < n; idx++) {
      const p = n - 1 - idx;
      const xInv = GF_EXP[(255 - p) % 255];
      let sum = C[0], xpow = 1;
      for (let i = 1; i <= L; i++) {
        xpow = gfMul(xpow, xInv);
        sum ^= gfMul(C[i], xpow);
      }
      if (sum === 0) {
        errIdx.push(idx);
        errX.push(GF_EXP[p]);
        errXinv.push(xInv);
      }
    }
    if (errIdx.length !== L) return { ok: false, corrected: 0, data: cw };

    // 4. Omega(x)
    const omega = new Uint8Array(parityLen);
    for (let i = 0; i < parityLen; i++) {
      let acc = 0;
      for (let j = 0; j <= L && j <= i; j++) acc ^= gfMul(C[j], S[i - j]);
      omega[i] = acc;
    }

    // 5. Forney
    const cand = new Uint8Array(cw);
    for (let k = 0; k < L; k++) {
      const xInv = errXinv[k];
      let num = 0, xpow = 1;
      for (let i = 0; i < parityLen; i++) {
        num ^= gfMul(omega[i], xpow);
        xpow = gfMul(xpow, xInv);
      }
      let den = 0, xpow2 = 1;
      const xInv2 = gfMul(xInv, xInv);
      for (let i = 1; i <= L; i += 2) {
        den ^= gfMul(C[i], xpow2);
        xpow2 = gfMul(xpow2, xInv2);
      }
      if (den === 0) return { ok: false, corrected: 0, data: cw };
      const errVal = gfDiv(gfMul(errX[k], num), den);
      cand[errIdx[k]] ^= errVal;
    }

    // 6. Verify syndromes
    for (let j = 0; j < parityLen; j++) {
      const alphaJ = GF_EXP[j];
      let val = 0;
      for (let i = 0; i < n; i++) val = gfMul(val, alphaJ) ^ cand[i];
      if (val !== 0) return { ok: false, corrected: 0, data: cw };
    }
    return { ok: true, corrected: L, data: cand };
  }

  // ==========================================================================
  // Convolutional Code K=7 (G0=0x79, G1=0x5B) + Soft-Decision 64-State Viterbi
  // ==========================================================================
  const CONV_G0 = 0x79;
  const CONV_G1 = 0x5B;
  const CONV_STATES = 64;
  const CONV_OUT_C0 = new Uint8Array(CONV_STATES * 2);
  const CONV_OUT_C1 = new Uint8Array(CONV_STATES * 2);
  for (let s = 0; s < CONV_STATES; s++) {
    for (let b = 0; b < 2; b++) {
      const reg = ((s << 1) | b) & 0x7F;
      CONV_OUT_C0[s * 2 + b] = popcount32(reg & CONV_G0) & 1;
      CONV_OUT_C1[s * 2 + b] = popcount32(reg & CONV_G1) & 1;
    }
  }

  function convCodedBitCount(byteLen, punctured23) {
    const infoBits = byteLen * 8 + 6;
    if (!punctured23) return infoBits * 2;
    return Math.floor(infoBits / 2) * 3 + (infoBits % 2) * 2;
  }

  function convEncode(bytes, punctured23) {
    const infoBits = bytes.length * 8 + 6;
    const out = [];
    let state = 0;
    for (let i = 0; i < infoBits; i++) {
      const bit = (i < bytes.length * 8) ? ((bytes[i >> 3] >> (7 - (i & 7))) & 1) : 0;
      const idx = state * 2 + bit;
      out.push(CONV_OUT_C0[idx]);
      if (!punctured23 || (i % 2 === 0)) out.push(CONV_OUT_C1[idx]);
      state = ((state << 1) | bit) & 0x3F;
    }
    return out;
  }

  function convDecodeSoft(llrs, expectedByteLen, punctured23) {
    const infoBits = expectedByteLen * 8 + 6;
    const expectedCoded = convCodedBitCount(expectedByteLen, punctured23);
    if (llrs.length < expectedCoded) return new Uint8Array(expectedByteLen);

    const r0 = new Float32Array(infoBits);
    const r1 = new Float32Array(infoBits);
    let pos = 0;
    for (let i = 0; i < infoBits; i++) {
      r0[i] = llrs[pos++];
      if (!punctured23 || (i % 2 === 0)) {
        r1[i] = llrs[pos++];
      } else {
        r1[i] = 0.0;
      }
    }

    const NEG_INF = -1e30;
    let pmCur = new Float32Array(CONV_STATES);
    let pmNxt = new Float32Array(CONV_STATES);
    pmCur.fill(NEG_INF);
    pmCur[0] = 0.0;

    const tb = new Uint8Array(infoBits * CONV_STATES);
    for (let t = 0; t < infoBits; t++) {
      pmNxt.fill(NEG_INF);
      const l0 = r0[t], l1 = r1[t];
      const maxB = (t >= expectedByteLen * 8) ? 1 : 2;
      const tbBase = t * CONV_STATES;
      for (let s = 0; s < CONV_STATES; s++) {
        const cur = pmCur[s];
        if (cur <= NEG_INF * 0.5) continue;
        for (let b = 0; b < maxB; b++) {
          const ns = ((s << 1) | b) & 0x3F;
          const oidx = s * 2 + b;
          const bm = (CONV_OUT_C0[oidx] ? l0 : -l0) + (CONV_OUT_C1[oidx] ? l1 : -l1);
          const cand = cur + bm;
          if (cand > pmNxt[ns]) {
            pmNxt[ns] = cand;
            tb[tbBase + ns] = (b << 6) | s;
          }
        }
      }
      const tmp = pmCur; pmCur = pmNxt; pmNxt = tmp;
    }

    const decBits = new Uint8Array(infoBits);
    let state = 0;
    for (let t = infoBits - 1; t >= 0; t--) {
      const entry = tb[t * CONV_STATES + state];
      decBits[t] = (entry >> 6) & 1;
      state = entry & 0x3F;
    }

    const out = new Uint8Array(expectedByteLen);
    for (let i = 0; i < expectedByteLen * 8; i++) {
      if (decBits[i]) out[i >> 3] |= (1 << (7 - (i & 7)));
    }
    return out;
  }

  // ==========================================================================
  // Matrix Block Interleaver
  // ==========================================================================
  function buildInterleaveMap(n) {
    if (n === 0) return [];
    let rows = Math.ceil(Math.sqrt(n));
    if (rows < 8) rows = Math.min(8, n);
    const cols = Math.floor((n + rows - 1) / rows);
    const map = new Int32Array(n);
    let p = 0;
    for (let c = 0; c < cols; c++) {
      for (let r = 0; r < rows; r++) {
        const idx = r * cols + c;
        if (idx < n) map[p++] = idx;
      }
    }
    return map;
  }

  function interleaveBits(bits) {
    const map = buildInterleaveMap(bits.length);
    const out = new Uint8Array(bits.length);
    for (let i = 0; i < bits.length; i++) out[i] = bits[map[i]];
    return out;
  }

  function deinterleaveLlrs(llrs) {
    const map = buildInterleaveMap(llrs.length);
    const out = new Float32Array(llrs.length);
    for (let i = 0; i < llrs.length; i++) out[map[i]] = llrs[i];
    return out;
  }

  // ==========================================================================
  // Application Framing & Chunking
  // ==========================================================================
  function serializePacket(pkt) {
    const nick = truncateUtf8Bytes(pkt.nickname || '', MAX_NICK_BYTES);
    const body = truncateUtf8Bytes(pkt.body || '', MAX_BODY_BYTES);
    const buf = new Uint8Array(8 + nick.length + body.length + 2);
    let pos = 0;

    buf[pos++] = ((PROTOCOL_VERSION & 0x0F) << 4) | ((pkt.type || PacketType.Chat) & 0x0F);
    buf[pos++] = ((pkt.nodeId || 0) >> 8) & 0xFF;
    buf[pos++] = (pkt.nodeId || 0) & 0xFF;
    buf[pos++] = ((pkt.msgId || 0) >> 8) & 0xFF;
    buf[pos++] = (pkt.msgId || 0) & 0xFF;

    const total = Math.max(1, Math.min(16, pkt.fragTotal || 1));
    const idx = Math.max(0, Math.min(total - 1, pkt.fragIndex || 0));
    buf[pos++] = ((idx & 0x0F) << 4) | ((total - 1) & 0x0F);

    buf[pos++] = nick.length;
    buf.set(nick, pos); pos += nick.length;
    buf[pos++] = body.length;
    buf.set(body, pos); pos += body.length;

    const crc = crc16Ccitt(buf, pos);
    buf[pos++] = (crc >> 8) & 0xFF;
    buf[pos++] = crc & 0xFF;
    return buf;
  }

  function deserializePacket(bytes) {
    if (bytes.length < MIN_FRAME_BYTES || bytes.length > MAX_FRAME_BYTES) return null;
    const expectedCrc = crc16Ccitt(bytes, bytes.length - 2);
    const actualCrc = (bytes[bytes.length - 2] << 8) | bytes[bytes.length - 1];
    if (expectedCrc !== actualCrc) return null;

    const ver = (bytes[0] >> 4) & 0x0F;
    const typeRaw = bytes[0] & 0x0F;
    if (ver !== PROTOCOL_VERSION || typeRaw < 1 || typeRaw > 5) return null;

    let pos = 1;
    const nodeId = (bytes[pos] << 8) | bytes[pos + 1]; pos += 2;
    const msgId = (bytes[pos] << 8) | bytes[pos + 1]; pos += 2;
    const fragByte = bytes[pos++];
    const fragIndex = (fragByte >> 4) & 0x0F;
    const fragTotal = (fragByte & 0x0F) + 1;
    if (fragIndex >= fragTotal) return null;

    if (pos >= bytes.length - 2) return null;
    const nickLen = bytes[pos++];
    if (nickLen > MAX_NICK_BYTES || pos + nickLen >= bytes.length - 2) return null;
    const nickname = utf8Decode(bytes.subarray(pos, pos + nickLen));
    pos += nickLen;

    const bodyLen = bytes[pos++];
    if (bodyLen > MAX_BODY_BYTES || pos + bodyLen + 2 !== bytes.length) return null;
    const body = utf8Decode(bytes.subarray(pos, pos + bodyLen));

    return { type: typeRaw, nodeId, msgId, fragIndex, fragTotal, nickname, body };
  }

  function makeChatPackets(nodeId, msgId, nickname, message) {
    const raw = utf8Encode(message || '');
    const chunks = [];
    let offset = 0;
    while (offset < raw.length && chunks.length < 16) {
      const rem = raw.length - offset;
      if (rem <= MAX_BODY_BYTES) {
        chunks.push(utf8Decode(raw.subarray(offset)));
        break;
      }
      let cut = MAX_BODY_BYTES;
      while (cut > 0 && (raw[offset + cut] & 0xC0) === 0x80) cut--;
      if (cut === 0) cut = MAX_BODY_BYTES;
      let spaceCut = cut;
      while (spaceCut > (cut >> 1) && raw[offset + spaceCut - 1] !== 0x20) spaceCut--;
      if (spaceCut > (cut >> 1)) cut = spaceCut;
      chunks.push(utf8Decode(raw.subarray(offset, offset + cut)));
      offset += cut;
    }
    if (chunks.length === 0) chunks.push('');

    const nickClean = utf8Decode(truncateUtf8Bytes(nickname || 'User', MAX_NICK_BYTES));
    return chunks.map((body, i) => ({
      type: PacketType.Chat,
      nodeId,
      msgId,
      fragIndex: i,
      fragTotal: chunks.length,
      nickname: nickClean,
      body
    }));
  }

  // ==========================================================================
  // DSP Helpers (Tukey window, Butterworth biquad, Downconverter)
  // ==========================================================================
  function tukeyEnv(tSec, totalSec, rampSec) {
    if (tSec < 0 || tSec >= totalSec) return 0;
    if (tSec < rampSec) return 0.5 * (1.0 - Math.cos(Math.PI * tSec / rampSec));
    const tail = totalSec - tSec;
    if (tail < rampSec) return 0.5 * (1.0 - Math.cos(Math.PI * tail / rampSec));
    return 1.0;
  }

  function linToDb(pwr) {
    return 10.0 * Math.log10(Math.max(pwr, 1e-12));
  }

  function designBiquadLpf(fs, fc, q) {
    const w0 = TWO_PI * fc / fs;
    const cw = Math.cos(w0);
    const sw = Math.sin(w0);
    const alpha = sw / (2.0 * q);
    const a0 = 1.0 + alpha;
    return {
      b0: ((1.0 - cw) * 0.5) / a0,
      b1: (1.0 - cw) / a0,
      b2: ((1.0 - cw) * 0.5) / a0,
      a1: (-2.0 * cw) / a0,
      a2: (1.0 - alpha) / a0,
      z1: 0, z2: 0
    };
  }

  function stepBiquad(bq, x) {
    const y = bq.b0 * x + bq.z1;
    bq.z1 = bq.b1 * x - bq.a1 * y + bq.z2;
    bq.z2 = bq.b2 * x - bq.a2 * y;
    return y;
  }

  class Downconverter {
    constructor() {
      this.lastSr = 0;
      this.lastFc = 0;
      this.phase = 0;
      this.fracAcc = 0;
      this.prevRe = 0;
      this.prevIm = 0;
      this.lpfI1 = null; this.lpfI2 = null;
      this.lpfQ1 = null; this.lpfQ2 = null;
    }
    configure(sr, fc) {
      if (sr <= 0) sr = 48000;
      if (sr === this.lastSr && Math.abs(fc - this.lastFc) < 0.01) return;
      this.lastSr = sr;
      this.lastFc = fc;
      const cutoff = Math.min(1050.0, sr * 0.42);
      this.lpfI1 = designBiquadLpf(sr, cutoff, 0.54119610);
      this.lpfI2 = designBiquadLpf(sr, cutoff, 1.30656296);
      this.lpfQ1 = designBiquadLpf(sr, cutoff, 0.54119610);
      this.lpfQ2 = designBiquadLpf(sr, cutoff, 1.30656296);
      this.reset();
    }
    reset() {
      this.phase = 0;
      this.fracAcc = 0;
      this.prevRe = 0;
      this.prevIm = 0;
      if (this.lpfI1) {
        this.lpfI1.z1 = this.lpfI1.z2 = 0;
        this.lpfI2.z1 = this.lpfI2.z2 = 0;
        this.lpfQ1.z1 = this.lpfQ1.z2 = 0;
        this.lpfQ2.z1 = this.lpfQ2.z2 = 0;
      }
    }
    process(samples, sr, fc) {
      this.configure(sr, fc);
      const n = samples.length;
      if (n === 0) return { re: new Float32Array(0), im: new Float32Array(0), count: 0 };
      const dphase = TWO_PI * fc / sr;
      const stepInPerBb = sr / BASEBAND_SR;
      const maxOut = Math.ceil(n / stepInPerBb) + 4;
      const outRe = new Float32Array(maxOut);
      const outIm = new Float32Array(maxOut);
      let outLen = 0;

      for (let i = 0; i < n; i++) {
        const x = samples[i];
        const mixI = 2.0 * x * Math.cos(this.phase);
        const mixQ = -2.0 * x * Math.sin(this.phase);
        this.phase += dphase;
        if (this.phase >= TWO_PI) this.phase -= TWO_PI;

        const fi = stepBiquad(this.lpfI2, stepBiquad(this.lpfI1, mixI));
        const fq = stepBiquad(this.lpfQ2, stepBiquad(this.lpfQ1, mixQ));

        while (this.fracAcc < 1.0) {
          const a = this.fracAcc;
          outRe[outLen] = this.prevRe * (1.0 - a) + fi * a;
          outIm[outLen] = this.prevIm * (1.0 - a) + fq * a;
          outLen++;
          this.fracAcc += stepInPerBb;
        }
        this.fracAcc -= 1.0;
        this.prevRe = fi;
        this.prevIm = fq;
      }
      return { re: outRe, im: outIm, count: outLen };
    }
  }

  // ==========================================================================
  // AcousticModem (SAC-MFSK16-FD v1)
  // ==========================================================================
  const CHIRP_LEN = 480;
  const CHIRP_SPACING = 560;
  const PREAMBLE_TOTAL = 1120;
  const BB_RING_SIZE = 16384;
  const BB_RING_MASK = BB_RING_SIZE - 1;
  const AEC_TX_HIST = 2048;
  const AEC_TX_MASK = AEC_TX_HIST - 1;
  const AEC_TAPS = 5;

  class AcousticModem {
    constructor(cfg) {
      initGolay();
      initRS();
      this.cfg = Object.assign({
        band: FrequencyBand.NearUltrasonic,
        txProfile: FecProfile.MaxReliable,
        txGain: 0.65,
        aecEnabled: true
      }, cfg || {});

      this.rxDdc = new Downconverter();
      this.txDdc = new Downconverter();

      this.bbRe = new Float32Array(BB_RING_SIZE);
      this.bbIm = new Float32Array(BB_RING_SIZE);
      this.bbEchoPwr = new Float32Array(BB_RING_SIZE);
      this.bbWriteIdx = 0;

      this.aecTxRe = new Float32Array(AEC_TX_HIST);
      this.aecTxIm = new Float32Array(AEC_TX_HIST);
      this.aecTxWrite = 0;
      this.aecWRe = new Float32Array(AEC_TAPS);
      this.aecWIm = new Float32Array(AEC_TAPS);
      this.aecDelay = 120;
      this.aecDelayLocked = false;
      this.aecAdaptCount = 0;
      this.aecSearchCooldown = 0;

      this.telemetry = {
        rxState: 0, // 0=Idle, 1=Header, 2=Payload
        rxProgress: 0,
        toneLevels: new Float32Array(NUM_TONES),
        inputRmsDb: -90,
        bandRmsDb: -90,
        noiseFloorDb: -75,
        currentSnrDb: 0,
        channelBusy: false,
        aecLocked: false,
        aecErleDb: 0,
        packetsDecoded: 0,
        headerFailures: 0,
        fecFailures: 0,
        totalRsBytesFixed: 0
      };

      this._initChirpTemplates();
      this.resetRx();
    }

    setConfig(cfg) {
      const bandChanged = cfg.band !== undefined && cfg.band !== this.cfg.band;
      Object.assign(this.cfg, cfg);
      if (bandChanged) this.resetRx();
    }

    resetRx() {
      this.rxDdc.reset();
      this.txDdc.reset();
      this.bbRe.fill(0);
      this.bbIm.fill(0);
      this.bbEchoPwr.fill(0);
      this.bbWriteIdx = 0;
      this.aecTxRe.fill(0);
      this.aecTxIm.fill(0);
      this.aecTxWrite = 0;
      this.aecWRe.fill(0);
      this.aecWIm.fill(0);
      this.aecDelayLocked = false;
      this.aecAdaptCount = 0;
      this.aecSearchCooldown = 0;
      this.upPeaks = [];
      this.lastLockIdx = 0;
      this.lastBusyIdx = 0;
      this.rx = { active: false };
      this.telemetry.rxState = 0;
      this.telemetry.rxProgress = 0;
      this.telemetry.toneLevels.fill(0);
      this.telemetry.channelBusy = false;
      this.noiseFloorLin = 1e-7;
      this.lastSpecIdx = 0;
      this.rxInputSqAccum = 0;
      this.rxInputSqCount = 0;
    }

    _initChirpTemplates() {
      this.chirpUpRe = new Float32Array(CHIRP_LEN);
      this.chirpUpIm = new Float32Array(CHIRP_LEN);
      this.chirpDnRe = new Float32Array(CHIRP_LEN);
      this.chirpDnIm = new Float32Array(CHIRP_LEN);

      const T = CHIRP_LEN / BASEBAND_SR;
      const B = 1500.0;
      const mu = B / T;
      let eu = 0, ed = 0;
      for (let m = 0; m < CHIRP_LEN; m++) {
        const t = m / BASEBAND_SR;
        const w = tukeyEnv(t, T, 0.005);
        const phiU = TWO_PI * (-0.5 * B * t + 0.5 * mu * t * t);
        const phiD = TWO_PI * ( 0.5 * B * t - 0.5 * mu * t * t);
        const ur = w * Math.cos(phiU), ui = -w * Math.sin(phiU);
        const dr = w * Math.cos(phiD), di = -w * Math.sin(phiD);
        this.chirpUpRe[m] = ur; this.chirpUpIm[m] = ui;
        this.chirpDnRe[m] = dr; this.chirpDnIm[m] = di;
        eu += ur * ur + ui * ui;
        ed += dr * dr + di * di;
      }
      const invU = 1.0 / Math.sqrt(eu);
      const invD = 1.0 / Math.sqrt(ed);
      for (let m = 0; m < CHIRP_LEN; m++) {
        this.chirpUpRe[m] *= invU; this.chirpUpIm[m] *= invU;
        this.chirpDnRe[m] *= invD; this.chirpDnIm[m] *= invD;
      }
    }

    modulate(pkt, sampleRate, profile, gain) {
      const sr = sampleRate > 0 ? sampleRate : 48000;
      const prof = profile !== undefined ? profile : this.cfg.txProfile;
      const g = Math.max(0.01, Math.min(0.98, gain !== undefined ? gain : this.cfg.txGain));
      const band = getBandSpec(this.cfg.band);
      const fp = getFecParams(prof);

      const frame = serializePacket(pkt);
      if (frame.length < MIN_FRAME_BYTES || frame.length > MAX_FRAME_BYTES) return new Float32Array(0);

      // PHY Header (3 bytes -> 2x Golay(24,12) -> 48 bits -> 12 symbols)
      const hdr = new Uint8Array(3);
      hdr[0] = frame.length;
      hdr[1] = ((PROTOCOL_VERSION & 0x0F) << 4) | ((prof & 0x03) << 2);
      hdr[2] = crc8(hdr, 2);

      const w0 = (hdr[0] << 4) | (hdr[1] >> 4);
      const w1 = ((hdr[1] & 0x0F) << 8) | hdr[2];
      const g0 = golayEncode(w0);
      const g1 = golayEncode(w1);

      const hdrRaw48 = new Uint8Array(48);
      for (let i = 0; i < 24; i++) {
        hdrRaw48[i]      = (g0 >>> (23 - i)) & 1;
        hdrRaw48[24 + i] = (g1 >>> (23 - i)) & 1;
      }

      const allTones = [];
      for (let s = 0; s < 12; s++) {
        let nibble = 0;
        for (let b = 0; b < 4; b++) nibble = (nibble << 1) | hdrRaw48[b * 12 + s];
        allTones.push((toGray4(nibble) + prngHopNibble(s)) & 0x0F);
      }

      // Outer RS + Inner Conv K=7 + Bit Interleaver
      const rsBlock = rsEncode(frame, fp.rsParity);
      const convBits = convEncode(rsBlock, fp.punctured23);
      while (convBits.length % 4 !== 0) convBits.push(0);
      const interleaved = interleaveBits(convBits);

      const payloadSyms = interleaved.length / 4;
      for (let p = 0; p < payloadSyms; p++) {
        const nibble = (interleaved[p * 4] << 3) |
                       (interleaved[p * 4 + 1] << 2) |
                       (interleaved[p * 4 + 2] << 1) |
                       interleaved[p * 4 + 3];
        allTones.push((toGray4(nibble) + prngHopNibble(12 + p)) & 0x0F);
      }

      // Waveform synthesis
      const chirpSec = 0.120;
      const gapSec = 0.020;
      const symSec = fp.longSymbols ? 0.040 : 0.020;
      const symRamp = fp.longSymbols ? 0.006 : 0.004;
      const tailSec = 0.030;

      const nChirp = Math.round(chirpSec * sr);
      const nGap = Math.round(gapSec * sr);
      const nSym = Math.round(symSec * sr);
      const nTail = Math.round(tailSec * sr);

      const totalSamples = 2 * nChirp + 2 * nGap + allTones.length * nSym + nTail;
      const audio = new Float32Array(totalSamples);
      let cursor = 0;

      const writeChirp = (up) => {
        const B = 1500.0;
        const mu = B / chirpSec;
        const fc = band.fCenter;
        for (let i = 0; i < nChirp; i++) {
          const t = i / sr;
          const w = tukeyEnv(t, chirpSec, 0.005);
          const phi = up ? TWO_PI * ((fc - 0.5 * B) * t + 0.5 * mu * t * t)
                         : TWO_PI * ((fc + 0.5 * B) * t - 0.5 * mu * t * t);
          audio[cursor++] = g * w * Math.cos(phi);
        }
      };

      writeChirp(true);
      cursor += nGap;
      writeChirp(fp.longSymbols);
      cursor += nGap;

      for (let s = 0; s < allTones.length; s++) {
        const freq = band.fStart + allTones[s] * TONE_SPACING_HZ;
        for (let i = 0; i < nSym; i++) {
          const t = i / sr;
          const w = tukeyEnv(t, symSec, symRamp);
          audio[cursor++] = g * w * Math.cos(TWO_PI * freq * t);
        }
      }
      return audio;
    }

    feedTxReference(samples, txSampleRate) {
      if (!samples || samples.length === 0) return;
      const band = getBandSpec(this.cfg.band);
      const bb = this.txDdc.process(samples, txSampleRate, band.fCenter);
      for (let i = 0; i < bb.count; i++) {
        const slot = this.aecTxWrite & AEC_TX_MASK;
        this.aecTxRe[slot] = bb.re[i];
        this.aecTxIm[slot] = bb.im[i];
        this.aecTxWrite++;
      }
    }

    _applyAec(rxRe, rxIm, remInChunk) {
      if (!this.cfg.aecEnabled || this.aecTxWrite < AEC_TAPS + remInChunk + 32) {
        return [rxRe, rxIm];
      }
      const txNow = this.aecTxWrite - remInChunk;
      let recentPwr = 0;
      const checkLen = Math.min(txNow, 1400);
      for (let i = 0; i < checkLen; i += 8) {
        const sl = (txNow - 1 - i) & AEC_TX_MASK;
        recentPwr += this.aecTxRe[sl] * this.aecTxRe[sl] + this.aecTxIm[sl] * this.aecTxIm[sl];
      }
      if (recentPwr < 1e-6) {
        this.aecDelayLocked = false;
        this.telemetry.aecLocked = false;
        return [rxRe, rxIm];
      }

      if (!this.aecDelayLocked && this.aecSearchCooldown <= 0 && this.bbWriteIdx >= 128) {
        let bestLag = this.aecDelay, bestCorr = 0;
        for (let lag = 0; lag <= 800; lag += 4) {
          if (lag + 64 >= txNow) break;
          let accRe = 0, accIm = 0, pRx = 1e-9, pTx = 1e-9;
          for (let k = 0; k < 64; k += 2) {
            const rs = (this.bbWriteIdx - 1 - k) & BB_RING_MASK;
            const xs = (txNow - 1 - lag - k) & AEC_TX_MASK;
            const rr = this.bbRe[rs], ri = this.bbIm[rs];
            const xr = this.aecTxRe[xs], xi = this.aecTxIm[xs];
            accRe += rr * xr + ri * xi;
            accIm += ri * xr - rr * xi;
            pRx += rr * rr + ri * ri;
            pTx += xr * xr + xi * xi;
          }
          const nc = Math.sqrt(accRe * accRe + accIm * accIm) / Math.sqrt(pRx * pTx);
          if (nc > bestCorr) { bestCorr = nc; bestLag = lag; }
        }
        if (bestCorr > 0.30) {
          let fineLag = bestLag, fineCorr = 0, fgRe = 0, fgIm = 0;
          for (let lag = Math.max(0, bestLag - 4); lag <= bestLag + 4; lag++) {
            if (lag + 64 >= txNow) break;
            let accRe = 0, accIm = 0, pRx = 1e-9, pTx = 1e-9;
            for (let k = 0; k < 64; k++) {
              const rs = (this.bbWriteIdx - 1 - k) & BB_RING_MASK;
              const xs = (txNow - 2 - lag - k) & AEC_TX_MASK;
              const rr = this.bbRe[rs], ri = this.bbIm[rs];
              const xr = this.aecTxRe[xs], xi = this.aecTxIm[xs];
              accRe += rr * xr + ri * xi;
              accIm += ri * xr - rr * xi;
              pRx += rr * rr + ri * ri;
              pTx += xr * xr + xi * xi;
            }
            const nc = Math.sqrt(accRe * accRe + accIm * accIm) / Math.sqrt(pRx * pTx);
            if (nc > fineCorr) {
              fineCorr = nc; fineLag = lag;
              fgRe = accRe / pTx; fgIm = accIm / pTx;
            }
          }
          const center = AEC_TAPS >> 1;
          this.aecDelay = Math.max(0, fineLag - center);
          this.aecWRe.fill(0); this.aecWIm.fill(0);
          const initTap = fineLag - this.aecDelay;
          if (initTap >= 0 && initTap < AEC_TAPS) {
            this.aecWRe[initTap] = fgRe;
            this.aecWIm[initTap] = -fgIm;
          }
          this.aecDelayLocked = true;
          this.aecAdaptCount = 0;
          this.telemetry.aecLocked = true;
        } else {
          this.aecSearchCooldown = 40;
        }
      }
      if (this.aecSearchCooldown > 0) this.aecSearchCooldown--;
      if (!this.aecDelayLocked || txNow < this.aecDelay + AEC_TAPS + 1) return [rxRe, rxIm];

      let yRe = 0, yIm = 0, xPwr = 1e-4;
      for (let k = 0; k < AEC_TAPS; k++) {
        const xs = (txNow - 1 - this.aecDelay - k) & AEC_TX_MASK;
        const xr = this.aecTxRe[xs], xi = this.aecTxIm[xs];
        const wr = this.aecWRe[k], wi = this.aecWIm[k];
        // conj(w) * x = (wr - j*wi)*(xr + j*xi)
        yRe += wr * xr + wi * xi;
        yIm += wr * xi - wi * xr;
        xPwr += xr * xr + xi * xi;
      }

      const errRe = rxRe - yRe;
      const errIm = rxIm - yIm;
      const yNorm = yRe * yRe + yIm * yIm;
      const errNorm = errRe * errRe + errIm * errIm;

      if (yNorm > 25.0 * xPwr + 1.0) {
        this.aecWRe.fill(0); this.aecWIm.fill(0);
        return [rxRe, rxIm];
      }

      const mu = (this.aecAdaptCount < 600) ? 0.45 : 0.015;
      const freeze = (this.aecAdaptCount >= 600) && (errNorm > 0.04 * yNorm + 1e-5);
      this.aecAdaptCount++;
      if (!freeze) {
        const step = mu / xPwr;
        // w += x * step * conj(err)
        for (let k = 0; k < AEC_TAPS; k++) {
          const xs = (txNow - 1 - this.aecDelay - k) & AEC_TX_MASK;
          const xr = this.aecTxRe[xs], xi = this.aecTxIm[xs];
          this.aecWRe[k] = this.aecWRe[k] * 0.99995 + step * (xr * errRe + xi * errIm);
          this.aecWIm[k] = this.aecWIm[k] * 0.99995 + step * (xi * errRe - xr * errIm);
        }
      }

      const rxNorm = rxRe * rxRe + rxIm * rxIm;
      const erleInst = linToDb((rxNorm + 1e-9) / (errNorm + 1e-9));
      this.telemetry.aecErleDb = this.telemetry.aecErleDb * 0.99 + Math.max(0, Math.min(40, erleInst)) * 0.01;
      this.bbEchoPwr[this.bbWriteIdx & BB_RING_MASK] = yNorm;
      return [errRe, errIm];
    }

    processRx(samples, rxSampleRate, onPacket) {
      if (!samples || samples.length === 0) return;
      for (let i = 0; i < samples.length; i++) {
        this.rxInputSqAccum += samples[i] * samples[i];
        this.rxInputSqCount++;
      }
      if (this.rxInputSqCount >= 960) {
        this.telemetry.inputRmsDb = linToDb(this.rxInputSqAccum / this.rxInputSqCount);
        this.rxInputSqAccum = 0;
        this.rxInputSqCount = 0;
      }

      const band = getBandSpec(this.cfg.band);
      const bb = this.rxDdc.process(samples, rxSampleRate, band.fCenter);

      for (let i = 0; i < bb.count; i++) {
        const rem = bb.count - 1 - i;
        const slot = this.bbWriteIdx & BB_RING_MASK;
        this.bbEchoPwr[slot] = 0;
        const [zr, zi] = this._applyAec(bb.re[i], bb.im[i], rem);
        this.bbRe[slot] = zr;
        this.bbIm[slot] = zi;
        this.bbWriteIdx++;

        if (this.bbWriteIdx - this.lastSpecIdx >= 80) {
          this.lastSpecIdx = this.bbWriteIdx;
          this._updateSpectrumAndCsma();
        }
        if (!this.rx.active && (this.bbWriteIdx & 1) === 0) {
          this._runChirpDetector();
        }
        if (this.rx.active) {
          this._stepActiveRx(onPacket);
        }
      }
    }

    _updateSpectrumAndCsma() {
      if (this.bbWriteIdx < 40) return;
      const start = this.bbWriteIdx - 40;
      let totalPwr = 0;
      const mags = new Float32Array(NUM_TONES);

      for (let k = 0; k < NUM_TONES; k++) {
        const fk = -750.0 + k * TONE_SPACING_HZ;
        const dphi = -TWO_PI * fk / BASEBAND_SR;
        const dc = Math.cos(dphi), ds = Math.sin(dphi);
        let c = 1.0, s = 0.0, re = 0, im = 0;
        for (let n = 0; n < 40; n++) {
          const sl = (start + n) & BB_RING_MASK;
          const zr = this.bbRe[sl], zi = this.bbIm[sl];
          re += zr * c - zi * s;
          im += zr * s + zi * c;
          const nc = c * dc - s * ds;
          const ns = s * dc + c * ds;
          c = nc; s = ns;
        }
        const mag = Math.sqrt(re * re + im * im) / 40.0;
        mags[k] = mag;
        totalPwr += mag * mag;
      }

      this.telemetry.bandRmsDb = linToDb(totalPwr);
      if (totalPwr < this.noiseFloorLin) {
        this.noiseFloorLin = this.noiseFloorLin * 0.90 + totalPwr * 0.10;
      } else if (!this.rx.active) {
        this.noiseFloorLin = this.noiseFloorLin * 0.995 + totalPwr * 0.005;
      }
      this.noiseFloorLin = Math.max(this.noiseFloorLin, 1e-10);
      this.telemetry.noiseFloorDb = linToDb(this.noiseFloorLin);

      const snrDb = this.telemetry.bandRmsDb - this.telemetry.noiseFloorDb;
      this.telemetry.currentSnrDb = Math.max(0, snrDb);
      if (this.rx.active || snrDb > 8.0) this.lastBusyIdx = this.bbWriteIdx;
      this.telemetry.channelBusy = this.rx.active || (this.bbWriteIdx - this.lastBusyIdx < 1000);

      const refDb = this.telemetry.noiseFloorDb + 3.0;
      for (let k = 0; k < NUM_TONES; k++) {
        const tDb = linToDb(mags[k] * mags[k]);
        const norm = Math.max(0, Math.min(1, (tDb - refDb) / 36.0));
        const prev = this.telemetry.toneLevels[k];
        this.telemetry.toneLevels[k] = (norm > prev) ? (prev * 0.25 + norm * 0.75)
                                                     : (prev * 0.80 + norm * 0.20);
      }
    }

    _evalChirp(startIdx, up) {
      const tr = up ? this.chirpUpRe : this.chirpDnRe;
      const ti = up ? this.chirpUpIm : this.chirpDnIm;
      let ar = 0, ai = 0, pwr = 1e-10;
      for (let m = 0; m < CHIRP_LEN; m++) {
        const sl = (startIdx + m) & BB_RING_MASK;
        const zr = this.bbRe[sl], zi = this.bbIm[sl];
        const xr = tr[m], xi = ti[m];
        ar += zr * xr - zi * xi;
        ai += zr * xi + zi * xr;
        pwr += zr * zr + zi * zi + 0.04 * this.bbEchoPwr[sl];
      }
      return Math.sqrt(ar * ar + ai * ai) / Math.sqrt(pwr);
    }

    _runChirpDetector() {
      const LOOKAHEAD = 10;
      if (this.bbWriteIdx < CHIRP_LEN + LOOKAHEAD + 16) return;
      if (this.bbWriteIdx < this.lastLockIdx + 400) return;

      const candStart = this.bbWriteIdx - CHIRP_LEN - LOOKAHEAD;
      const scoreU = this._evalChirp(candStart, true);
      const scoreD = this._evalChirp(candStart, false);
      const CHIRP_THRESH = 0.25;

      while (this.upPeaks.length > 0 && candStart > this.upPeaks[0].idx + 680) {
        this.upPeaks.shift();
      }

      const refinePeak = (up, coarseScore) => {
        let bestS = coarseScore, bestI = candStart;
        for (let off = -8; off <= 8; off++) {
          if (off === 0) continue;
          const idx = candStart + off;
          const s = this._evalChirp(idx, up);
          if (s > bestS) { bestS = s; bestI = idx; }
        }
        if (Math.abs(bestI - candStart) <= 1) return { idx: bestI, score: bestS };
        return null;
      };

      const tryMatchChirp2 = (peak2Idx, peak2Score, isLongMode) => {
        let bestC1 = null, bestComb = 0;
        const maxTol = isLongMode ? 8 : 28;
        for (let i = 0; i < this.upPeaks.length; i++) {
          const p1 = this.upPeaks[i];
          const diff = peak2Idx - p1.idx - CHIRP_SPACING;
          if (Math.abs(diff) <= maxTol) {
            const comb = p1.score + peak2Score;
            if (comb > bestComb) { bestComb = comb; bestC1 = p1; }
          }
        }
        if (!bestC1 || bestComb < 0.56) return false;

        const n1 = bestC1.idx;
        const n2 = peak2Idx;
        const n1True = 0.5 * (n1 + (n2 - CHIRP_SPACING));
        let freqOffset = 0;
        if (!isLongMode) {
          const dn = n2 - n1 - CHIRP_SPACING;
          freqOffset = Math.max(-45, Math.min(45, dn * 12500.0 / (2.0 * BASEBAND_SR)));
        }

        this.rx = {
          active: true,
          longSymbols: isLongMode,
          headerDecoded: false,
          sym0Idx: Math.round(n1True) + PREAMBLE_TOTAL,
          freqOffsetHz: freqOffset,
          timingAdjust: 0,
          payloadLen: 0,
          profile: FecProfile.MaxReliable,
          totalPayloadSyms: 0,
          headerLlrs: [],
          payloadLlrs: [],
          symbolsCollected: 0,
          snrSum: 0,
          snrCount: 0
        };
        this.lastLockIdx = peak2Idx;
        this.upPeaks = [];
        this.telemetry.rxState = 1;
        this.telemetry.rxProgress = 0;
        return true;
      };

      if (scoreD > CHIRP_THRESH && this.upPeaks.length > 0) {
        const pk = refinePeak(false, scoreD);
        if (pk && tryMatchChirp2(pk.idx, pk.score, false)) return;
      }

      if (scoreU > CHIRP_THRESH) {
        const pk = refinePeak(true, scoreU);
        if (pk) {
          if (this.upPeaks.length > 0 && tryMatchChirp2(pk.idx, pk.score, true)) return;
          if (this.upPeaks.length > 0 && pk.idx <= this.upPeaks[this.upPeaks.length - 1].idx + 16) {
            if (pk.score > this.upPeaks[this.upPeaks.length - 1].score) {
              this.upPeaks[this.upPeaks.length - 1] = pk;
            }
          } else {
            this.upPeaks.push(pk);
          }
        }
      }
    }

    _demodulateSymbol(symStartIdx, symIndex, longSym, freqOffsetHz) {
      const intLen = longSym ? 80 : 40;
      const intOff = longSym ? 40 : 20;
      const winStart = symStartIdx + intOff + Math.round(this.rx.timingAdjust);

      const toneAmps = new Float32Array(NUM_TONES);
      let bestK = 0, bestA = -1, sumSqAll = 0;

      for (let k = 0; k < NUM_TONES; k++) {
        const fk = -750.0 + k * TONE_SPACING_HZ + freqOffsetHz;
        const dphi = -TWO_PI * fk / BASEBAND_SR;
        const dc = Math.cos(dphi), ds = Math.sin(dphi);
        let c = 1.0, s = 0.0, re = 0, im = 0;
        for (let n = 0; n < intLen; n++) {
          const idx = winStart + n;
          if (idx >= 0 && idx < this.bbWriteIdx && (this.bbWriteIdx - idx) < BB_RING_SIZE) {
            const sl = idx & BB_RING_MASK;
            const zr = this.bbRe[sl], zi = this.bbIm[sl];
            re += zr * c - zi * s;
            im += zr * s + zi * c;
          }
          const nc = c * dc - s * ds;
          const ns = s * dc + c * ds;
          c = nc; s = ns;
        }
        const a = Math.sqrt(re * re + im * im) / intLen;
        toneAmps[k] = a;
        sumSqAll += a * a;
        if (a > bestA) { bestA = a; bestK = k; }
      }

      const noiseSq = Math.max((sumSqAll - bestA * bestA) / 15.0, 1e-12);
      const snrLin = Math.max(bestA * bestA - noiseSq, 0) / noiseSq;

      // Early/late timing tracker
      if (snrLin > 4.0) {
        const evalOne = (wStart) => {
          const fk = -750.0 + bestK * TONE_SPACING_HZ + freqOffsetHz;
          const dphi = -TWO_PI * fk / BASEBAND_SR;
          const dc = Math.cos(dphi), ds = Math.sin(dphi);
          let c = 1.0, s = 0.0, re = 0, im = 0;
          for (let n = 0; n < intLen; n++) {
            const idx = wStart + n;
            if (idx >= 0 && idx < this.bbWriteIdx && (this.bbWriteIdx - idx) < BB_RING_SIZE) {
              const sl = idx & BB_RING_MASK;
              const zr = this.bbRe[sl], zi = this.bbIm[sl];
              re += zr * c - zi * s;
              im += zr * s + zi * c;
            }
            const nc = c * dc - s * ds;
            const ns = s * dc + c * ds;
            c = nc; s = ns;
          }
          return Math.sqrt(re * re + im * im);
        };
        const eEarly = evalOne(winStart - 4);
        const eLate  = evalOne(winStart + 4);
        const err = (eLate - eEarly) / (eLate + eEarly + 1e-9);
        this.rx.timingAdjust = Math.max(-16, Math.min(16, this.rx.timingAdjust + 0.15 * err));
      }

      const hop = prngHopNibble(symIndex);
      const normScale = 1.0 / Math.sqrt(sumSqAll / NUM_TONES + 1e-12);
      const M = new Float32Array(16);
      for (let nibble = 0; nibble < 16; nibble++) {
        const tone = (toGray4(nibble) + hop) & 0x0F;
        M[nibble] = toneAmps[tone] * normScale;
      }

      const llr4 = [0, 0, 0, 0];
      for (let b = 0; b < 4; b++) {
        const shift = 3 - b;
        let max1 = -1e9, max0 = -1e9;
        for (let nibble = 0; nibble < 16; nibble++) {
          if ((nibble >> shift) & 1) {
            if (M[nibble] > max1) max1 = M[nibble];
          } else {
            if (M[nibble] > max0) max0 = M[nibble];
          }
        }
        llr4[b] = max1 - max0;
      }
      return { llr4, snrLin };
    }

    _stepActiveRx(onPacket) {
      const symLen = this.rx.longSymbols ? 160 : 80;
      const margin = 12;

      while (this.rx.active) {
        const symStart = this.rx.sym0Idx + this.rx.symbolsCollected * symLen;
        if (this.bbWriteIdx < symStart + symLen + margin) break;

        const { llr4, snrLin } = this._demodulateSymbol(
          symStart, this.rx.symbolsCollected, this.rx.longSymbols, this.rx.freqOffsetHz
        );
        this.rx.snrSum += snrLin;
        this.rx.snrCount++;

        if (!this.rx.headerDecoded) {
          this.rx.headerLlrs.push(llr4[0], llr4[1], llr4[2], llr4[3]);
          this.rx.symbolsCollected++;
          if (this.rx.symbolsCollected === 12) {
            if (!this._decodePhyHeader()) {
              this.telemetry.headerFailures++;
              this.rx.active = false;
              this.telemetry.rxState = 0;
              this.telemetry.rxProgress = 0;
              break;
            }
            this.rx.headerDecoded = true;
            this.telemetry.rxState = 2;
            this.telemetry.rxProgress = 0;
          }
        } else {
          this.rx.payloadLlrs.push(llr4[0], llr4[1], llr4[2], llr4[3]);
          this.rx.symbolsCollected++;
          const done = this.rx.symbolsCollected - 12;
          this.telemetry.rxProgress = done / Math.max(1, this.rx.totalPayloadSyms);

          if (done >= this.rx.totalPayloadSyms) {
            const dp = this._decodePhyPayload();
            if (dp) {
              this.telemetry.packetsDecoded++;
              this.telemetry.totalRsBytesFixed += dp.rsCorrectedBytes;
              if (onPacket) onPacket(dp);
            } else {
              this.telemetry.fecFailures++;
            }
            this.rx.active = false;
            this.telemetry.rxState = 0;
            this.telemetry.rxProgress = 0;
            break;
          }
        }
      }
    }

    _decodePhyHeader() {
      if (this.rx.headerLlrs.length < 48) return false;
      const raw48 = new Float32Array(48);
      for (let s = 0; s < 12; s++) {
        for (let b = 0; b < 4; b++) {
          raw48[b * 12 + s] = this.rx.headerLlrs[s * 4 + b];
        }
      }
      const w0 = golayDecodeSoft(raw48, 0);
      const w1 = golayDecodeSoft(raw48, 24);

      const hdr = new Uint8Array(3);
      hdr[0] = (w0 >> 4) & 0xFF;
      hdr[1] = ((w0 & 0x0F) << 4) | ((w1 >> 8) & 0x0F);
      hdr[2] = w1 & 0xFF;

      if (crc8(hdr, 2) !== hdr[2]) return false;
      const ver = (hdr[1] >> 4) & 0x0F;
      const profRaw = (hdr[1] >> 2) & 0x03;
      if (ver !== PROTOCOL_VERSION || profRaw > 2) return false;
      if (hdr[0] < MIN_FRAME_BYTES || hdr[0] > MAX_FRAME_BYTES) return false;

      this.rx.payloadLen = hdr[0];
      this.rx.profile = profRaw;
      const fp = getFecParams(profRaw);
      if (this.rx.payloadLen + fp.rsParity > 255) return false;
      const codedBits = convCodedBitCount(this.rx.payloadLen + fp.rsParity, fp.punctured23);
      this.rx.totalPayloadSyms = Math.floor((codedBits + 3) / 4);
      return true;
    }

    _decodePhyPayload() {
      const fp = getFecParams(this.rx.profile);
      const rsLen = this.rx.payloadLen + fp.rsParity;
      const codedBits = convCodedBitCount(rsLen, fp.punctured23);
      const paddedBits = this.rx.totalPayloadSyms * 4;
      if (this.rx.payloadLlrs.length < paddedBits) return null;

      const padded = new Float32Array(paddedBits);
      for (let i = 0; i < paddedBits; i++) padded[i] = this.rx.payloadLlrs[i];
      const deintl = deinterleaveLlrs(padded).subarray(0, codedBits);

      const vdec = convDecodeSoft(deintl, rsLen, fp.punctured23);
      const rsRes = rsDecode(vdec, fp.rsParity);
      if (!rsRes.ok) return null;

      const frame = rsRes.data.subarray(0, this.rx.payloadLen);
      const pkt = deserializePacket(frame);
      if (!pkt) return null;

      const meanSnr = this.rx.snrCount > 0 ? (this.rx.snrSum / this.rx.snrCount) : 1.0;
      return {
        packet: pkt,
        profile: this.rx.profile,
        rsCorrectedBytes: rsRes.corrected,
        freqOffsetHz: this.rx.freqOffsetHz,
        snrDb: linToDb(meanSnr),
        crcOk: true
      };
    }
  }

  return {
    PROTOCOL_VERSION,
    MAX_NICK_BYTES,
    MAX_BODY_BYTES,
    NUM_TONES,
    PacketType,
    FecProfile,
    FrequencyBand,
    getFecParams,
    fecProfileName,
    getBandSpec,
    serializePacket,
    deserializePacket,
    makeChatPackets,
    AcousticModem
  };
});
