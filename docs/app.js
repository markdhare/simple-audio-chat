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
  const elAppRoot = document.getElementById('appRoot');
  const elAudioDot = document.getElementById('audioDot');
  const elBtnAudio = document.getElementById('btnAudio');
  const elBtnPeers = document.getElementById('btnPeers');
  const elBtnSettings = document.getElementById('btnSettings');
  const elControls = document.getElementById('controlsPanel');
  const elMobilePeersDrawer = document.getElementById('mobilePeersDrawer');
  const elMobilePeersTitle = document.getElementById('mobilePeersTitle');
  const elMobilePeersList = document.getElementById('mobilePeersList');
  const elBtnClosePeers = document.getElementById('btnClosePeers');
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
  const elJumpBottom = document.getElementById('btnJumpBottom');
  const elCanvas = document.getElementById('spectrum');
  const elSpecTitle = document.getElementById('specTitle');
  const elPeersTitle = document.getElementById('peersTitle');
  const elPeersList = document.getElementById('peersList');
  const elForm = document.getElementById('composerForm');
  const elMsg = document.getElementById('msgInput');
  const elBtnSend = document.getElementById('btnSend');
  const elStatusAudio = document.getElementById('statusAudio');
  const elStatusCounters = document.getElementById('statusCounters');

  // ==========================================================================
  // Mobile Viewport, Virtual Keyboard & Scroll Stabilization
  // Keeps the Send box pinned above the software keyboard on Android & iOS
  // and prevents the page shell from drifting when tapping outside inputs.
  // ==========================================================================
  const isCompactViewport = () => window.innerWidth <= 740 || window.innerHeight <= 540;
  let baselineHeight = window.visualViewport ? window.visualViewport.height : window.innerHeight;
  let lastViewportWidth = window.innerWidth;

  function setSettingsOpen(open) {
    elControls.classList.toggle('collapsed', !open);
    elBtnSettings.setAttribute('aria-expanded', open ? 'true' : 'false');
    if (open && elMobilePeersDrawer) elMobilePeersDrawer.hidden = true;
    requestAnimationFrame(resizeCanvas);
  }

  // Start with Settings collapsed on mobile/small screens so chat fills the screen!
  setSettingsOpen(!isCompactViewport());

  function isChatNearBottom() {
    return (elChat.scrollHeight - elChat.scrollTop - elChat.clientHeight) <= 48;
  }

  function scrollChatToBottom() {
    elChat.scrollTop = elChat.scrollHeight;
    elJumpBottom.hidden = true;
  }

  function syncViewportLayout() {
    const vv = window.visualViewport;
    const vh = vv ? Math.round(vv.height) : window.innerHeight;
    const vw = vv ? Math.round(vv.width) : window.innerWidth;
    const vTop = vv ? Math.round(vv.offsetTop) : 0;

    const active = document.activeElement;
    const textInputFocused = !!(active && (
      (active.tagName === 'INPUT' && (active.type === 'text' || active.type === 'search')) ||
      active.tagName === 'TEXTAREA'
    ));

    // Only reset baseline height when width changed (rotation / desktop resize) or when growing
    if (Math.abs(vw - lastViewportWidth) > 20) {
      lastViewportWidth = vw;
      baselineHeight = vh;
    } else if (vh > baselineHeight || !textInputFocused) {
      baselineHeight = Math.max(baselineHeight, vh);
    }

    const kbdOpen = isCompactViewport() && textInputFocused && (baselineHeight - vh > 100);
    document.body.classList.toggle('kbd-open', kbdOpen);

    // Pin the app container strictly to the visible viewport above the keyboard
    elAppRoot.style.height = vh + 'px';
    elAppRoot.style.top = vTop + 'px';

    // Prevent iOS/Android outer document scroll drift after keyboard open/close
    if (window.scrollY !== 0 || window.scrollX !== 0) {
      window.scrollTo(0, 0);
    }

    resizeCanvas();
    if (kbdOpen && isChatNearBottom()) {
      scrollChatToBottom();
    }
  }

  if (window.visualViewport) {
    window.visualViewport.addEventListener('resize', syncViewportLayout);
    window.visualViewport.addEventListener('scroll', syncViewportLayout);
  }
  window.addEventListener('resize', syncViewportLayout);
  window.addEventListener('orientationchange', () => {
    setTimeout(() => {
      baselineHeight = window.visualViewport ? window.visualViewport.height : window.innerHeight;
      lastViewportWidth = window.visualViewport ? window.visualViewport.width : window.innerWidth;
      syncViewportLayout();
    }, 250);
  });

  elMsg.addEventListener('focus', () => {
    // Collapse settings/peers drawer on mobile when user focuses composer so messages remain visible
    if (isCompactViewport()) {
      setSettingsOpen(false);
      elMobilePeersDrawer.hidden = true;
    }
    setTimeout(() => {
      syncViewportLayout();
      if (isChatNearBottom()) scrollChatToBottom();
    }, 80);
  });

  elMsg.addEventListener('blur', () => {
    setTimeout(() => {
      syncViewportLayout();
    }, 100);
  });

  // Prevent tapping Send from blurring the input before submit fires on some mobile browsers
  elBtnSend.addEventListener('mousedown', (ev) => ev.preventDefault());

  elChat.addEventListener('scroll', () => {
    if (isChatNearBottom()) {
      elJumpBottom.hidden = true;
    }
  }, { passive: true });

  elJumpBottom.addEventListener('click', scrollChatToBottom);

  // ==========================================================================
  // Persistent Config
  // ==========================================================================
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
    const hh = String(d.getHours()).padStart(2, '0');
    const mm = String(d.getMinutes()).padStart(2, '0');
    if (isCompactViewport()) return `${hh}:${mm}`;
    const ss = String(d.getSeconds()).padStart(2, '0');
    return `${hh}:${mm}:${ss}`;
  }

  function appendChat(kind, text, nick, meta, forceScroll) {
    const stick = forceScroll || isChatNearBottom();
    const div = document.createElement('div');
    div.className = 'msg ' + kind;

    const ts = document.createElement('span');
    ts.className = 'ts';
    ts.textContent = timeStr();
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

    if (stick) {
      scrollChatToBottom();
    } else {
      elJumpBottom.hidden = false;
    }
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

  function escapeHtml(s) {
    return String(s).replace(/[&<>"']/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;', "'": '&#39;' }[c]));
  }

  function renderPeersInto(container, list, now) {
    container.innerHTML = '';
    const selfRow = document.createElement('div');
    selfRow.className = 'peer-row me';
    selfRow.innerHTML = `<span>* ${escapeHtml(cfg.nickname)} (you)</span><span class="peer-snr">#${nodeId.toString(16).toUpperCase()}</span>`;
    container.appendChild(selfRow);

    for (const p of list) {
      if (p.nodeId === nodeId && !cfg.loopbackTest) continue;
      const age = Math.max(0, Math.floor((now - p.lastSeen) / 1000));
      const row = document.createElement('div');
      row.className = 'peer-row';
      row.innerHTML = `<span>${escapeHtml(p.nickname)}</span><span class="peer-snr">${p.snrDb.toFixed(0)}dB · ${age}s</span>`;
      container.appendChild(row);
    }
  }

  function refreshPeers() {
    const now = Date.now();
    for (const [id, p] of peers.entries()) {
      if (now - p.lastSeen > 180000) peers.delete(id);
    }
    const list = Array.from(peers.values()).sort((a, b) => b.lastSeen - a.lastSeen);
    const totalCount = list.filter((p) => p.nodeId !== nodeId || cfg.loopbackTest).length + 1;

    renderPeersInto(elPeersList, list, now);
    renderPeersInto(elMobilePeersList, list, now);

    elPeersTitle.textContent = `Room Peers (${totalCount} online)`;
    elMobilePeersTitle.textContent = `Room Peers (${totalCount} online)`;
    elBtnPeers.textContent = `Peers (${totalCount})`;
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
      ? `[${dp.snrDb.toFixed(0)}dB, RS:${dp.rsCorrectedBytes}B]`
      : `[${dp.snrDb.toFixed(0)}dB]`;
    const tag = isSelf ? ' [LOOPBACK]' : '';
    const frag = p.fragTotal > 1 ? `[${p.fragIndex + 1}/${p.fragTotal}] ` : '';

    if (p.type === PacketType.Chat) {
      appendChat('peer', frag + p.body, p.nickname + tag, meta, false);
    } else if (p.type === PacketType.Presence) {
      appendChat('sys', `* ${p.nickname}${tag} is in the room`, null, meta, false);
    } else if (p.type === PacketType.Leave) {
      peers.delete(p.nodeId);
      appendChat('sys', `* ${p.nickname} left the room.`, null, null, false);
    } else if (p.type === PacketType.Ping) {
      appendChat('sys', `* PING from ${p.nickname}${tag}`, null, meta, false);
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
      appendChat('sys', `* PONG from ${p.nickname}${tag}`, null, meta, false);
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
      appendChat('warn', '* Mic API unavailable. Open this page over HTTPS (or localhost).', null, null, true);
      return;
    }

    try {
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
      elBtnAudio.textContent = 'Stop';
      elBtnAudio.classList.add('active');
      elAudioDot.classList.add('on');
      await requestWakeLock();

      const procFlags = [
        settings.echoCancellation === false ? 'EC:off' : 'EC:?',
        settings.noiseSuppression === false ? 'NS:off' : 'NS:?',
        settings.autoGainControl === false ? 'AGC:off' : 'AGC:?'
      ].join(' ');
      elStatusAudio.textContent = `${(sr / 1000).toFixed(1)}kHz ${procFlags}`;
      appendChat('sys', `* Audio started at ${(sr / 1000).toFixed(1)} kHz (${procFlags}).`, null, null, true);
      if (sr < 44100 && cfg.band !== FrequencyBand.AudibleTest) {
        appendChat('warn', `* Warning: ${sr} Hz (< 44.1 kHz). Switch to Audible Test or disconnect Bluetooth HFP.`, null, null, true);
      }
    } catch (err) {
      appendChat('warn', '* Audio error: ' + (err && err.message ? err.message : String(err)), null, null, true);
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
    elBtnAudio.textContent = 'Start Audio';
    elBtnAudio.classList.remove('active');
    elAudioDot.classList.remove('on', 'tx');
    elStatusAudio.textContent = 'Audio: Stopped';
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

    elAudioDot.classList.toggle('tx', audioRunning && lastTxActive);

    const tel = modem.telemetry;
    elStatusCounters.textContent =
      `RX:${tel.packetsDecoded} TX:${txPacketsSent} RS:${tel.totalRsBytesFixed}B Q:${txQueue.length}`;
  }, 50);

  setInterval(refreshPeers, 1000);

  // ==========================================================================
  // DPR-Aware Crisp Live 16-Tone Spectrum Renderer (adapts to compact mobile strip)
  // ==========================================================================
  const ctx = elCanvas.getContext('2d');
  let canvasCssW = 300;
  let canvasCssH = 124;

  function resizeCanvas() {
    if (!elCanvas) return;
    const rect = elCanvas.getBoundingClientRect();
    if (rect.width < 10 || rect.height < 10) return;
    const dpr = Math.min(window.devicePixelRatio || 1, 2);
    const w = Math.round(rect.width);
    const h = Math.round(rect.height);
    if (elCanvas.width !== Math.round(w * dpr) || elCanvas.height !== Math.round(h * dpr)) {
      elCanvas.width = Math.round(w * dpr);
      elCanvas.height = Math.round(h * dpr);
      ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    }
    canvasCssW = w;
    canvasCssH = h;
  }

  function drawSpectrum() {
    if (document.body.classList.contains('kbd-open')) {
      requestAnimationFrame(drawSpectrum);
      return;
    }

    const w = canvasCssW;
    const h = canvasCssH;
    const tel = modem.telemetry;
    const compact = h <= 60;

    ctx.fillStyle = '#10141c';
    ctx.fillRect(0, 0, w, h);

    let prog = 0, pcol = '#4be8b8', stateText = audioRunning ? 'IDLE' : 'STOPPED';
    if (!audioRunning) {
      pcol = '#8c9bb3';
    } else if (lastTxActive) {
      prog = lastTxProgress; pcol = '#f0a838'; stateText = 'TX';
    } else if (tel.rxState === 1) {
      prog = 0.12; pcol = '#58c7fa'; stateText = 'SYNC';
    } else if (tel.rxState === 2) {
      prog = tel.rxProgress; pcol = '#4be8b8'; stateText = 'RX';
    } else if (csmaWaiting) {
      pcol = '#e0c048'; stateText = 'WAIT';
    } else if (tel.channelBusy) {
      stateText = 'BUSY';
    }

    if (compact) {
      // Compact horizontal strip for mobile / small low-DPI displays:
      // Left 58%: 16 crisp tone bars + progress bar; Right 42%: state & SNR readout
      const pad = 6;
      const splitX = Math.floor(w * 0.58);
      const barsW = Math.max(48, splitX - pad * 2);
      const barTop = 5;
      const barBottom = h - 10;
      const barH = Math.max(12, barBottom - barTop);
      const stepW = barsW / NUM_TONES;
      const barW = Math.max(2, Math.floor(stepW) - 2);

      ctx.fillStyle = '#232c3d';
      ctx.fillRect(pad, barBottom, barsW, 1);

      for (let k = 0; k < NUM_TONES; k++) {
        const lvl = Math.max(0, Math.min(1, tel.toneLevels[k]));
        const bh = Math.max(2, Math.round(lvl * barH));
        const x = Math.round(pad + k * stepW);
        if (lastTxActive) ctx.fillStyle = '#f0a838';
        else if (tel.rxState !== 0) ctx.fillStyle = lvl > 0.55 ? '#55f0c3' : '#3ca0d8';
        else ctx.fillStyle = lvl > 0.65 ? '#64eba5' : '#2dafa0';
        ctx.fillRect(x, barBottom - bh, barW, bh);
      }

      // Slim progress bar under spectrum
      const py = h - 6;
      ctx.fillStyle = '#212836';
      ctx.fillRect(pad, py, barsW, 3);
      if (prog > 0) {
        ctx.fillStyle = pcol;
        ctx.fillRect(pad, py, Math.round(barsW * Math.min(1, prog)), 3);
      }

      // Right-hand crisp status text
      const tx = splitX + 4;
      const bs = getBandSpec(cfg.band);
      ctx.font = '600 11px system-ui, sans-serif';
      ctx.fillStyle = pcol;
      ctx.fillText(`${stateText} · ${(bs.fStart / 1000).toFixed(1)}-${(bs.fEnd / 1000).toFixed(1)}k`, tx, 16);
      ctx.font = '500 11px system-ui, sans-serif';
      ctx.fillStyle = '#9aa9c0';
      ctx.fillText(`SNR ${tel.currentSnrDb.toFixed(0)}dB | Flr ${tel.noiseFloorDb.toFixed(0)}`, tx, 33);
    } else {
      // Desktop card layout
      const padX = 8;
      const barTop = 8;
      const barBottom = h - 38;
      const barH = Math.max(18, barBottom - barTop);
      const stepW = (w - 2 * padX) / NUM_TONES;
      const barW = Math.max(4, Math.floor(stepW) - 3);

      ctx.fillStyle = '#232c3d';
      ctx.fillRect(padX, barBottom, w - 2 * padX, 1);
      ctx.fillRect(padX, Math.round(barTop + barH / 2), w - 2 * padX, 1);

      for (let k = 0; k < NUM_TONES; k++) {
        const lvl = Math.max(0, Math.min(1, tel.toneLevels[k]));
        const bh = Math.max(2, Math.round(lvl * barH));
        const x = Math.round(padX + k * stepW);
        if (lastTxActive) ctx.fillStyle = '#f0a838';
        else if (tel.rxState !== 0) ctx.fillStyle = lvl > 0.55 ? '#55f0c3' : '#3ca0d8';
        else ctx.fillStyle = lvl > 0.65 ? '#64eba5' : '#2dafa0';
        ctx.fillRect(x, barBottom - bh, barW, bh);
      }

      const py = barBottom + 5;
      ctx.fillStyle = '#212836';
      ctx.fillRect(padX, py, w - 2 * padX, 5);
      if (prog > 0) {
        ctx.fillStyle = pcol;
        ctx.fillRect(padX, py, Math.round((w - 2 * padX) * Math.min(1, prog)), 5);
      }

      const longState =
        !audioRunning ? 'AUDIO STOPPED' :
        lastTxActive ? 'TRANSMITTING (Full-Duplex)' :
        tel.rxState === 1 ? 'RX SYNC (Header)' :
        tel.rxState === 2 ? 'RECEIVING PACKET' :
        csmaWaiting ? 'TX WAITING (CSMA)' :
        tel.channelBusy ? 'CHANNEL BUSY' : 'IDLE (Listening)';

      ctx.font = '600 11px system-ui, sans-serif';
      ctx.fillStyle = pcol;
      ctx.fillText(longState, padX, py + 17);

      ctx.fillStyle = '#8d9db5';
      ctx.fillText(
        `Band: ${tel.bandRmsDb.toFixed(0)}dB | Floor: ${tel.noiseFloorDb.toFixed(0)}dB | SNR: ${tel.currentSnrDb.toFixed(0)}dB`,
        padX, py + 31
      );
    }

    requestAnimationFrame(drawSpectrum);
  }

  // UI Event Handlers
  elBtnAudio.addEventListener('click', startAudio);

  elBtnSettings.addEventListener('click', () => {
    const isOpen = !elControls.classList.contains('collapsed');
    setSettingsOpen(!isOpen);
  });

  elBtnPeers.addEventListener('click', () => {
    const willOpen = elMobilePeersDrawer.hidden;
    elMobilePeersDrawer.hidden = !willOpen;
    if (willOpen) setSettingsOpen(false);
    requestAnimationFrame(resizeCanvas);
  });

  elBtnClosePeers.addEventListener('click', () => {
    elMobilePeersDrawer.hidden = true;
    requestAnimationFrame(resizeCanvas);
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
    appendChat('sys', `* Band changed to ${getBandSpec(cfg.band).name}`, null, null, true);
  });

  elFec.addEventListener('change', () => {
    cfg.fecProfile = parseInt(elFec.value, 10);
    syncModemCfg();
    appendChat('sys', `* TX FEC changed to ${fecProfileName(cfg.fecProfile)}`, null, null, true);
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
      ? '* Loopback Self-Test ON (AEC paused).'
      : '* Loopback Self-Test OFF (normal room mode).', null, null, true);
  });

  elBtnClear.addEventListener('click', () => {
    elChat.innerHTML = '';
    elJumpBottom.hidden = true;
  });

  elBtnPing.addEventListener('click', () => {
    if (!audioRunning) {
      appendChat('warn', '* Tap "Start Audio" first to transmit.', null, null, true);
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
    if (isCompactViewport()) setSettingsOpen(false);
    appendChat('sys', `* Sending room PING on ${getBandSpec(cfg.band).name}...`, null, null, true);
  });

  elForm.addEventListener('submit', (ev) => {
    ev.preventDefault();
    const text = elMsg.value.trim();
    if (!text) return;
    if (!audioRunning) {
      appendChat('warn', '* Tap "Start Audio" first to transmit & receive.', null, null, true);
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
    appendChat('self', text + (pkts.length > 1 ? ` (${pkts.length} pkts)` : ''), cfg.nickname + ' (you)', null, true);
  });

  document.addEventListener('visibilitychange', () => {
    if (document.visibilityState === 'visible' && audioRunning) {
      if (audioCtx && audioCtx.state === 'suspended') audioCtx.resume().catch(() => {});
      requestWakeLock();
    }
  });

  // Initial setup
  syncModemCfg();
  refreshPeers();
  syncViewportLayout();
  requestAnimationFrame(drawSpectrum);

  appendChat('sys', '=== simple-audio-chat (SAC-MFSK16-FD v1) ===', null, null, true);
  appendChat('sys', '* Wire-compatible with Windows simple-audio-chat.exe.', null, null, true);
  appendChat('sys', '* Tap "Start Audio", set phone volume ~60-80%, and chat!', null, null, true);
})();
