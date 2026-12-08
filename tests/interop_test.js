const fs = require('fs');
const path = require('path');
const { execFileSync } = require('child_process');
const SAC = require('../docs/sac-modem.js');

const helper = path.join(__dirname, '..', 'build', 'interop_helper.exe');
const tmpDir = path.join(__dirname, '..', 'build', 'interop_tmp');
fs.mkdirSync(tmpDir, { recursive: true });

let failures = 0;
function check(cond, name) {
  if (cond) console.log('[PASS]', name);
  else { console.log('[FAIL]', name); failures++; }
}

function addAwgn(sig, snrDb) {
  let sq = 0;
  for (let i = 0; i < sig.length; i++) sq += sig[i] * sig[i];
  const rms = Math.sqrt(sq / Math.max(1, sig.length));
  const noiseRms = rms * Math.pow(10, -snrDb / 20);
  const out = new Float32Array(sig.length);
  let seed = 1337;
  const rand = () => { seed = (seed * 1664525 + 1013904223) >>> 0; return seed / 4294967296; };
  for (let i = 0; i < sig.length; i++) {
    const u1 = Math.max(1e-7, rand()), u2 = rand();
    const g = Math.sqrt(-2 * Math.log(u1)) * Math.cos(2 * Math.PI * u2);
    out[i] = sig[i] + g * noiseRms;
  }
  return out;
}

function decodeInJs(band, floatBuf) {
  const modem = new SAC.AcousticModem({ band, aecEnabled: false });
  const full = new Float32Array(12000 + floatBuf.length + 24000);
  full.set(floatBuf, 12000);
  const decoded = [];
  for (let i = 0; i < full.length; i += 512) {
    const chunk = full.subarray(i, Math.min(i + 512, full.length));
    modem.processRx(chunk, 48000, (dp) => decoded.push(dp));
  }
  return decoded;
}

console.log('=== C++ (Windows .exe) <-> JS (Android/Web PWA) Interop Test ===\n');

// 1. C++ TX -> JS RX across all 3 FEC profiles (with -6 dB fullband AWGN!)
for (const [band, prof, label] of [
  [SAC.FrequencyBand.NearUltrasonic, SAC.FecProfile.MaxReliable, 'C++ TX -> JS RX (Near-Ultrasonic, Max FEC, -6dB AWGN)'],
  [SAC.FrequencyBand.NearUltrasonic, SAC.FecProfile.Fast,        'C++ TX -> JS RX (Near-Ultrasonic, Fast FEC, -6dB AWGN)'],
  [SAC.FrequencyBand.NearUltrasonic, SAC.FecProfile.UltraRobust, 'C++ TX -> JS RX (Near-Ultrasonic, Ultra 40ms, -8dB AWGN)'],
  [SAC.FrequencyBand.CompatHigh,     SAC.FecProfile.MaxReliable, 'C++ TX -> JS RX (Compat High 16.5-18k, Max FEC)']
]) {
  const f32Path = path.join(tmpDir, `cpp_${band}_${prof}.f32`);
  const nick = 'WinLaptop';
  const body = `Hello Android phone from Windows C++! (band=${band}, prof=${prof})`;
  execFileSync(helper, ['encode', String(band), String(prof), nick, body, f32Path]);
  const raw = fs.readFileSync(f32Path);
  const samples = new Float32Array(raw.buffer, raw.byteOffset, raw.byteLength / 4);
  const noisy = addAwgn(samples, prof === SAC.FecProfile.UltraRobust ? -8 : -6);
  const res = decodeInJs(band, noisy);
  check(
    res.length === 1 && res[0].packet.nickname === nick && res[0].packet.body === body && res[0].profile === prof,
    label
  );
}

// 2. JS TX -> C++ RX across all 3 FEC profiles (with -6 dB fullband AWGN!)
for (const [band, prof, label] of [
  [SAC.FrequencyBand.NearUltrasonic, SAC.FecProfile.MaxReliable, 'JS TX -> C++ RX (Near-Ultrasonic, Max FEC, -6dB AWGN)'],
  [SAC.FrequencyBand.NearUltrasonic, SAC.FecProfile.Fast,        'JS TX -> C++ RX (Near-Ultrasonic, Fast FEC, -6dB AWGN)'],
  [SAC.FrequencyBand.NearUltrasonic, SAC.FecProfile.UltraRobust, 'JS TX -> C++ RX (Near-Ultrasonic, Ultra 40ms, -8dB AWGN)'],
  [SAC.FrequencyBand.AudibleTest,    SAC.FecProfile.MaxReliable, 'JS TX -> C++ RX (Audible Test 2-3.5k, Max FEC)']
]) {
  const modem = new SAC.AcousticModem({ band, aecEnabled: false });
  const nick = 'AndroidPWA';
  const body = `Hello Windows PC from Android Web PWA! (band=${band}, prof=${prof})`;
  const wav = modem.modulate({
    type: SAC.PacketType.Chat,
    nodeId: 0xBEEF,
    msgId: 42 + prof,
    fragIndex: 0,
    fragTotal: 1,
    nickname: nick,
    body
  }, 48000, prof, 0.70);
  const noisy = addAwgn(wav, prof === SAC.FecProfile.UltraRobust ? -8 : -6);
  const f32Path = path.join(tmpDir, `js_${band}_${prof}.f32`);
  fs.writeFileSync(f32Path, Buffer.from(noisy.buffer, noisy.byteOffset, noisy.byteLength));

  let out = '';
  try {
    out = execFileSync(helper, ['decode', String(band), f32Path], { encoding: 'utf8' }).trim();
  } catch (e) {
    out = '';
  }
  const parts = out.split('|');
  check(
    parts[0] === 'OK' && parts[1] === nick && parts[2] === body && Number(parts[3]) === prof,
    label
  );
}

console.log(`\n=== Interop Summary: ${failures === 0 ? 'ALL 8/8 PASSED' : failures + ' FAILED'} ===`);
process.exit(failures === 0 ? 0 : 1);
