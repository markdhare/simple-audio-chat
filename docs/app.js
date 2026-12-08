(function () {
  'use strict';

  const {
    PacketType,
    FecProfile,
    FrequencyBand,
    NUM_TONES,
    getBandSpec,
    fecProfileName,
    makeChatPackets,
    AcousticModem
  } = window.SAC;

  // Register offline PWA service worker when served over HTTPS/localhost
  if ('serviceWorker' in navigator && (location.protocol === 'https:' || location.hostname === 'localhost')) {
    navigator.serviceWorker.register('./sw.js').catch(() => {});
  }

  // DOM Elements
  const elBtnAudio = document.getElementById('btnAudio');
  const elBtnSettings = document.getElementById('btnSettings');
  const elControls = document.getElementById('controlsPanel');
  const elNick = document.getElementById('nickInput');
  const elBand = document.getElementById('bandSelect');
  const elFec = document.getElementById('fecSelect');
  const elVol = document.getElementById('volSlider');
  const elVolLabel = document.getElementById('volLabel');
  const elChkAec = document.getElementById('chkAec');
  const elChkLoopback = document.getElementById('chkLoopback');
  const elBtnPing = document.getElementById('btnPing');
  const elBtnClear = document.getElementById('btnClear');
  const elChat = document.getElementById('chatLog');
  const elCanvas = document.getElementById('spectrum');
  const elSpecTitle = document.getElementById('specTitle');
  const elPeersTitle = document.getElementById('peersTitle');
  const elPeersList = document.getElementById('peersList');
  const elForm = document.getElementById('composerForm');
  const elMsg = document.getElementById('msgInput');
  const elStatusAudio = document.getElementById('statusAudio');
  const elStatusCounters = document.getElementById('statusCounters');

  // Persistent config
  const STORAGE_KEY = 'sac_web_cfg_v1';
  const cfg = Object.assign({
    nickname: 'Phone-' + Math.floor(100 + Math.random() * 900),
    band: FrequencyBand.NearUltrasonic,
    fecProfile: FecProfile.MaxReliable,
    txGain: 0.70,
    aecEnabled: true,
    loopbackTest: false
  }, loadSavedCfg());

  function loadSavedCfg() {
    try { return JSON.parse(localStorage.getItem(STORAGE_KEY) || '{}'); }
    catch { return {}; }
  }
  function saveCfg() {
    try { localStorage.setItem(STORAGE_KEY, JSON.stringify(cfg)); } catch {}
  }

  // Apply saved config to UI
  elNick.value = cfg.nickname;
  elBand.value = String(cfg.band);
  elFec.value = String(cfg.fecProfile);
  elVol.value = String(Math.round(cfg.txGain * 100));
  elVolLabel.textContent = elVol.value + '%';
  elChkAec.checked = !!cfg.aecEnabled;
  elChkLoopback.checked = !!cfg.loopbackTest;

  // Session state
  const nodeId = 0x1000 + Math.floor(Math.random() * 0xEEFE);
  let nextMsgId = 0x1000 + Math.floor(Math.random() * 0xEEFE);
  const modem = new AcousticModem({
    band: cfg.band,
    txProfile: cfg.fecProfile,
    txGain: cfg.txGain,
    aecEnabled: cfg.aecEnabled && !cfg.loopbackTest
  });

  const seenKeys = [];
  const ownSentKeys = [];
  const peers = new Map();
  const txQueue = [];
  let csmaBackoffUntil = 0;
  let csmaWaiting = false;
  let txPacketsSent = 0;
  let lastTxActive = false;
  let lastTxProgress = 0;

  // Web Audio state
  let audioCtx = null;
  let micStream = null;
  let duplexNode = null;
  let fallbackScriptNode = null;
  let fallbackTxQueue = [];
  let fallbackTxCur = null;
  let fallbackTxPos = 0;
  let wakeLock = null;
  let audioRunning = false;

  function makeKey(nid, mid, fi) { return `${nid}:${mid}:${fi}`; }
  function markOwnSent(nid, mid, fi) {
    ownSentKeys.push(makeKey(nid, mid, fi));
    if (ownSentKeys.length > 256) ownSentKeys.shift();
  }
  function isOwnSent(nid, mid, fi) {
    return ownSentKeys.includes(makeKey(nid, mid, fi));
  }
  function checkAndMarkSeen(nid, mid, fi) {
    const k = makeKey(nid, mid, fi);
    if (seenKeys.includes(k)) return true;
    seenKeys.push(k);
    if (seenKeys.length > 256) seenKeys.shift();
    return false;
  }

  function timeStr() {
    const d = new Date();
    return [d.getHours(), d.getMinutes(), d.getSeconds()]
      .map((v) => String(v).padStart(2, '0')).join(':');
  }

  function appendChat(kind, text, nick, meta) {
    const div = document.createElement('div');
    div.className = 'msg ' + kind;

    const ts = document.createElement('span');
    ts.className = 'ts';
    ts.textContent = '[' + timeStr() + ']';
    div.appendChild(ts);

    if (nick) {
      const nSpan = document.createElement('span');
      nSpan.className = 'nick';
      nSpan.textContent = nick + ': ';
      div.appendChild(nSpan);
    }

    div.appendChild(document.createTextNode(text));

    if (meta) {
      const mSpan = document.createElement('span');
      mSpan.className = 'meta';
      mSpan.textContent = meta;
      div.appendChild(mSpan);
    }

    elChat.appendChild(div);
    while (elChat.children.length > 300) elChat.removeChild(elChat.firstChild);
    elChat.scrollTop = elChat.scrollHeight;
  }

  function syncModemCfg() {
    modem.setConfig({
      band: cfg.band,
      txProfile: cfg.fecProfile,
      txGain: cfg.txGain,
      aecEnabled: cfg.aecEnabled && !cfg.loopbackTest
    });
    const bs = getBandSpec(cfg.band);
    elSpecTitle.textContent = `${(bs.fStart / 1000).toFixed(1)}-${(bs.fEnd / 1000).toFixed(1)} kHz Live Band`;
    saveCfg();
  }

  function refreshPeers() {
    const now = Date.now();
    for (const [id, p] of peers.entries()) {
      if (now - p.lastSeen > 180000) peers.delete(id);
    }
    elPeersList.innerHTML = '';

    const selfRow = document.createElement('div');
    selfRow.className = 'peer-row me';
    selfRow.innerHTML = `<span>* ${escapeHtml(cfg.nickname)} (you)</span><span class="peer-snr">#${nodeId.toString(16).toUpperCase()}</span>`;
    elPeersList.appendChild(selfRow);

    const list = Array.from(peers.values()).sort((a, b) => b.lastSeen - a.lastSeen);
    for (const p of list) {
      if (p.nodeId === nodeId && !cfg.loopbackTest) continue;
      const age = Math.max(0, Math.floor((now - p.lastSeen) / 1000));
      const row = document.createElement('div');
      row.className = 'peer-row';
      row.innerHTML = `<span>${escapeHtml(p.nickname)}</span><span class="peer-snr">${p.snrDb.toFixed(0)}dB · ${age}s</span>`;
      elPeersList.appendChild(row);
    }
    elPeersTitle.textContent = `Room Peers (${list.length + 1} online)`;
  }

  function escapeHtml(s) {
    return String(s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
  }

  function onDecodedPacket(dp) {
    const p = dp.packet;
    const isSelf = (p.nodeId === nodeId) || isOwnSent(p.nodeId, p.msgId, p.fragIndex);
    if (isSelf && !cfg.loopbackTest) return;
    if (!isSelf && checkAndMarkSeen(p.nodeId, p.msgId, p.fragIndex)) return;

    peers.set(p.nodeId, {
      nodeId: p.nodeId,
      nickname: p.nickname || ('Node-' + p.nodeId),
      snrDb: dp.snrDb,
      lastSeen: Date.now()
    });

    const meta = dp.rsCorrectedBytes > 0
      ? `[SNR ${dp.snrDb.toFixed(0)}dB, RS fixed ${dp.rsCorrectedBytes}B]`
      : `[SNR ${dp.snrDb.toFixed(0)}dB]`;
    const tag = isSelf ? ' [LOOPBACK OK]' : '';
    const frag = p.fragTotal > 1 ? `[${p.fragIndex + 1}/${p.fragTotal}] ` : '';

    if (p.type === PacketType.Chat) {
      appendChat('peer', frag + p.body, p.nickname + tag, meta);
    } else if (p.type === PacketType.Presence) {
      appendChat('sys', `* ${p.nickname}${tag} is in the room`, null, meta);
    } else if (p.type === PacketType.Leave) {
      peers.delete(p.nodeId);
      appendChat('sys', `* ${p.nickname} left the room.`);
    } else if (p.type === PacketType.Ping) {
      appendChat('sys', `* PING from ${p.nickname}${tag}`, null, meta);
      if (!isSelf) {
        const pong = {
          type: PacketType.Pong,
          nodeId,
          msgId: (nextMsgId++) & 0xFFFF,
          fragIndex: 0,
          fragTotal: 1,
          nickname: cfg.nickname,
          body: 'pong'
        };
        markOwnSent(pong.nodeId, pong.msgId, 0);
        queueTx(pong, true);
      }
    } else if (p.type === PacketType.Pong) {
      appendChat('sys', `* PONG from ${p.nickname}${tag}`, null, meta);
    }
    refreshPeers();
  }

  function queueTx(pkt, randomDelay) {
    txQueue.push({ pkt, profile: cfg.fecProfile });
    if (randomDelay) {
      const target = Date.now() + 350 + Math.random() * 1050;
      if (target > csmaBackoffUntil) csmaBackoffUntil = target;
    }
  }

  function pushAudioTx(samples) {
    if (duplexNode) {
      duplexNode.port.postMessage({ type: 'enqueue', samples }, [samples.buffer]);
      lastTxActive = true;
    } else if (fallbackScriptNode) {
      fallbackTxQueue.push(samples);
      lastTxActive = true;
    }
  }

  async function requestWakeLock() {
    try {
      if ('wakeLock' in navigator && !wakeLock) {
        wakeLock = await navigator.wakeLock.request('screen');
        wakeLock.addEventListener('release', () => { wakeLock = null; });
      }
    } catch {}
  }

  async function startAudio() {
    if (audioRunning) {
      stopAudio();
      return;
    }
    if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) {
      appendChat('warn', '* Microphone API unavailable. Make sure you opened this page over HTTPS (or localhost).');
      return;
    }

    try {
      // Request raw unprocessed 48 kHz microphone capture
      micStream = await navigator.mediaDevices.getUserMedia({
        audio: {
          echoCancellation: false,
          noiseSuppression: false,
          autoGainControl: false,
          channelCount: 1,
          sampleRate: { ideal: 48000 }
        },
        video: false
      });

      const AudioCtx = window.AudioContext || window.webkitAudioContext;
      audioCtx = new AudioCtx({ sampleRate: 48000 });
      if (audioCtx.state === 'suspended') await audioCtx.resume();

      const sr = audioCtx.sampleRate;
      const track = micStream.getAudioTracks()[0];
      const settings = track && track.getSettings ? track.getSettings() : {};
      const src = audioCtx.createMediaStreamSource(micStream);

      modem.resetRx();
      syncModemCfg();

      if (audioCtx.audioWorklet) {
        await audioCtx.audioWorklet.addModule('./audio-worklet.js');
        duplexNode = new AudioWorkletNode(audioCtx, 'sac-duplex-processor', {
          numberOfInputs: 1,
          numberOfOutputs: 1,
          outputChannelCount: [1]
        });
        duplexNode.port.onmessage = (ev) => {
          const { rx, tx, txActive, txProgress } = ev.data;
          lastTxActive = txActive;
          lastTxProgress = txProgress;
          modem.feedTxReference(tx, sr);
          modem.processRx(rx, sr, onDecodedPacket);
        };
        src.connect(duplexNode);
        duplexNode.connect(audioCtx.destination);
      } else {
        // Fallback for legacy browsers without AudioWorklet
        fallbackScriptNode = audioCtx.createScriptProcessor(1024, 1, 1);
        fallbackScriptNode.onaudioprocess = (ev) => {
          const rx = ev.inputBuffer.getChannelData(0);
          const out = ev.outputBuffer.getChannelData(0);
          const txRef = new Float32Array(out.length);
          for (let i = 0; i < out.length; i++) {
            if (!fallbackTxCur && fallbackTxQueue.length > 0) {
              fallbackTxCur = fallbackTxQueue.shift();
              fallbackTxPos = 0;
            }
            let s = 0;
            if (fallbackTxCur) {
              s = fallbackTxCur[fallbackTxPos++];
              if (fallbackTxPos >= fallbackTxCur.length) {
                fallbackTxCur = null;
                fallbackTxPos = 0;
              }
            }
            out[i] = s;
            txRef[i] = s;
          }
          lastTxActive = !!(fallbackTxCur || fallbackTxQueue.length > 0);
          lastTxProgress = fallbackTxCur ? (fallbackTxPos / fallbackTxCur.length) : 0;
          modem.feedTxReference(txRef, sr);
          modem.processRx(rx, sr, onDecodedPacket);
        };
        src.connect(fallbackScriptNode);
        fallbackScriptNode.connect(audioCtx.destination);
      }

      audioRunning = true;
      elBtnAudio.textContent = 'Stop Audio';
      elBtnAudio.classList.add('active');
      await requestWakeLock();

      const procFlags = [
        settings.echoCancellation === false ? 'EC:off' : 'EC:?',
        settings.noiseSuppression === false ? 'NS:off' : 'NS:?',
        settings.autoGainControl === false ? 'AGC:off' : 'AGC:?'
      ].join(' ');
      elStatusAudio.textContent = `Audio: Active (${(sr / 1000).toFixed(1)} kHz | ${procFlags})`;
      appendChat('sys', `* Full-duplex audio started at ${(sr / 1000).toFixed(1)} kHz (${procFlags}).`);
      if (sr < 44100 && cfg.band !== FrequencyBand.AudibleTest) {
        appendChat('warn', `* Warning: sample rate is ${sr} Hz (< 44.1 kHz). Switch to Audible Test or disconnect Bluetooth HFP.`);
      }
    } catch (err) {
      appendChat('warn', '* Failed to start audio: ' + (err && err.message ? err.message : String(err)));
      stopAudio();
    }
  }

  function stopAudio() {
    audioRunning = false;
    lastTxActive = false;
    lastTxProgress = 0;
    if (duplexNode) { try { duplexNode.disconnect(); } catch {} duplexNode = null; }
    if (fallbackScriptNode) { try { fallbackScriptNode.disconnect(); } catch {} fallbackScriptNode = null; }
    if (micStream) { micStream.getTracks().forEach((t) => t.stop()); micStream = null; }
    if (audioCtx) { audioCtx.close().catch(() => {}); audioCtx = null; }
    if (wakeLock) { wakeLock.release().catch(() => {}); wakeLock = null; }
    elBtnAudio.textContent = 'Start Audio (Mic & Speaker)';
    elBtnAudio.classList.remove('active');
    elStatusAudio.textContent = 'Audio: Stopped — tap "Start Audio"';
  }

  // CSMA/CA transmit loop (50 ms tick)
  setInterval(() => {
    const now = Date.now();
    if (audioRunning && audioCtx && txQueue.length > 0 && !lastTxActive) {
      const busy = modem.telemetry.channelBusy && !cfg.loopbackTest;
      if (busy) {
        csmaBackoffUntil = now + 250 + Math.random() * 600;
        csmaWaiting = true;
      } else if (now >= csmaBackoffUntil) {
        csmaWaiting = false;
        const item = txQueue.shift();
        const wav = modem.modulate(item.pkt, audioCtx.sampleRate, item.profile, cfg.txGain);
        if (wav.length > 0) {
          pushAudioTx(wav);
          txPacketsSent++;
          csmaBackoffUntil = now + 350;
        }
      } else {
        csmaWaiting = true;
      }
    } else {
      csmaWaiting = false;
    }

    const tel = modem.telemetry;
    elStatusCounters.textContent =
      `RX: ${tel.packetsDecoded} | TX: ${txPacketsSent} | RS Fixed: ${tel.totalRsBytesFixed}B | Q: ${txQueue.length}`;
  }, 50);

  setInterval(refreshPeers, 1000);

  // Live 16-tone ultrasonic spectrum canvas renderer (~25 FPS)
  const ctx = elCanvas.getContext('2d');
  function drawSpectrum() {
    const w = elCanvas.width;
    const h = elCanvas.height;
    const tel = modem.telemetry;

    ctx.fillStyle = '#10141c';
    ctx.fillRect(0, 0, w, h);

    const padX = 10;
    const barTop = 10;
    const barBottom = h - 42;
    const barH = Math.max(18, barBottom - barTop);
    const stepW = (w - 2 * padX) / NUM_TONES;
    const barW = Math.max(4, stepW - 4);

    ctx.strokeStyle = '#232c3d';
    ctx.beginPath();
    ctx.moveTo(padX, barBottom); ctx.lineTo(w - padX, barBottom);
    ctx.moveTo(padX, barTop + barH / 2); ctx.lineTo(w - padX, barTop + barH / 2);
    ctx.stroke();

    for (let k = 0; k < NUM_TONES; k++) {
      const lvl = Math.max(0, Math.min(1, tel.toneLevels[k]));
      const bh = Math.max(2, Math.round(lvl * barH));
      const x = padX + k * stepW + 1;
      if (lastTxActive) ctx.fillStyle = '#f0a838';
      else if (tel.rxState !== 0) ctx.fillStyle = lvl > 0.55 ? '#55f0c3' : '#3ca0d8';
      else ctx.fillStyle = lvl > 0.65 ? '#64eba5' : '#2dafa0';
      ctx.fillRect(x, barBottom - bh, barW, bh);
    }

    // Progress bar
    const py = barBottom + 6;
    ctx.fillStyle = '#212836';
    ctx.fillRect(padX, py, w - 2 * padX, 5);

    let prog = 0, pcol = '#4be8b8', stateText = audioRunning ? 'IDLE (Listening)' : 'AUDIO STOPPED';
    if (!audioRunning) {
      pcol = '#8c9bb3';
    } else if (lastTxActive) {
      prog = lastTxProgress; pcol = '#f0a838'; stateText = 'TRANSMITTING (Full-Duplex)';
    } else if (tel.rxState === 1) {
      prog = 0.10; pcol = '#58c7fa'; stateText = 'RX SYNC (Header)';
    } else if (tel.rxState === 2) {
      prog = tel.rxProgress; pcol = '#4be8b8'; stateText = 'RECEIVING PACKET';
    } else if (csmaWaiting) {
      pcol = '#e0c048'; stateText = 'TX WAITING (CSMA)';
    } else if (tel.channelBusy) {
      stateText = 'CHANNEL BUSY';
    }

    if (prog > 0) {
      ctx.fillStyle = pcol;
      ctx.fillRect(padX, py, Math.round((w - 2 * padX) * Math.min(1, prog)), 5);
    }

    ctx.font = '600 11px system-ui, sans-serif';
    ctx.fillStyle = pcol;
    ctx.fillText(stateText, padX, py + 18);

    ctx.fillStyle = '#8d9db5';
    ctx.fillText(
      `Band: ${tel.bandRmsDb.toFixed(0)}dB | Floor: ${tel.noiseFloorDb.toFixed(0)}dB | SNR: ${tel.currentSnrDb.toFixed(0)}dB`,
      padX, py + 32
    );

    requestAnimationFrame(drawSpectrum);
  }
  requestAnimationFrame(drawSpectrum);

  // UI Event Handlers
  elBtnAudio.addEventListener('click', startAudio);

  elBtnSettings.addEventListener('click', () => {
    elControls.style.display = (elControls.style.display === 'none') ? '' : 'none';
  });

  elNick.addEventListener('change', () => {
    const v = elNick.value.trim();
    if (v) cfg.nickname = v;
    saveCfg();
    refreshPeers();
  });

  elBand.addEventListener('change', () => {
    cfg.band = parseInt(elBand.value, 10);
    syncModemCfg();
    appendChat('sys', `* Band changed to ${getBandSpec(cfg.band).name}`);
  });

  elFec.addEventListener('change', () => {
    cfg.fecProfile = parseInt(elFec.value, 10);
    syncModemCfg();
    appendChat('sys', `* TX FEC changed to ${fecProfileName(cfg.fecProfile)}`);
  });

  elVol.addEventListener('input', () => {
    const pct = parseInt(elVol.value, 10);
    elVolLabel.textContent = pct + '%';
    cfg.txGain = pct / 100.0;
    syncModemCfg();
  });

  elChkAec.addEventListener('change', () => {
    cfg.aecEnabled = elChkAec.checked;
    syncModemCfg();
  });

  elChkLoopback.addEventListener('change', () => {
    cfg.loopbackTest = elChkLoopback.checked;
    syncModemCfg();
    appendChat('sys', cfg.loopbackTest
      ? '* Loopback Self-Test ON (AEC paused so your mic decodes your own speaker).'
      : '* Loopback Self-Test OFF (normal multi-user mode).');
  });

  elBtnClear.addEventListener('click', () => { elChat.innerHTML = ''; });

  elBtnPing.addEventListener('click', () => {
    if (!audioRunning) {
      appendChat('warn', '* Tap "Start Audio" first to transmit.');
      return;
    }
    const v = elNick.value.trim();
    if (v) cfg.nickname = v;
    const p = {
      type: PacketType.Ping,
      nodeId,
      msgId: (nextMsgId++) & 0xFFFF,
      fragIndex: 0,
      fragTotal: 1,
      nickname: cfg.nickname,
      body: 'ping'
    };
    markOwnSent(p.nodeId, p.msgId, 0);
    queueTx(p, false);
    appendChat('sys', `* Sending room PING on ${getBandSpec(cfg.band).name}...`);
  });

  elForm.addEventListener('submit', (ev) => {
    ev.preventDefault();
    const text = elMsg.value.trim();
    if (!text) return;
    if (!audioRunning) {
      appendChat('warn', '* Tap "Start Audio" first so your phone can transmit and receive.');
      return;
    }
    const v = elNick.value.trim();
    if (v) cfg.nickname = v;
    elMsg.value = '';

    const mid = (nextMsgId++) & 0xFFFF;
    const pkts = makeChatPackets(nodeId, mid, cfg.nickname, text);
    for (const p of pkts) {
      markOwnSent(p.nodeId, p.msgId, p.fragIndex);
      queueTx(p, false);
    }
    appendChat('self', text + (pkts.length > 1 ? ` (${pkts.length} packets)` : ''), cfg.nickname + ' (you)');
  });

  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'visible' && audioRunning) {
      if (audioCtx && audioCtx.state === 'suspended') audioCtx.resume().catch(() => {});
      requestWakeLock();
    }
  });

  // Initial welcome
  syncModemCfg();
  refreshPeers();
  appendChat('sys', '=== simple-audio-chat Web/Mobile PWA (SAC-MFSK16-FD v1) ===');
  appendChat('sys', '* 100% wire-compatible with Windows simple-audio-chat.exe.');
  appendChat('sys', '* Tap "Start Audio" above, set your phone media volume to ~60-80%, and start chatting!');
})();
