// Full-duplex AudioWorklet processor: captures raw mic samples & renders TX bursts
// while streaming sample-aligned RX + TX reference chunks for NLMS echo cancellation.

class SACDuplexProcessor extends AudioWorkletProcessor {
  constructor() {
    super();
    this.chunkSize = 512;
    this.rxBuf = new Float32Array(this.chunkSize);
    this.txRefBuf = new Float32Array(this.chunkSize);
    this.bufPos = 0;

    this.txQueue = [];
    this.txCurrent = null;
    this.txReadPos = 0;

    this.port.onmessage = (ev) => {
      const msg = ev.data;
      if (!msg) return;
      if (msg.type === 'enqueue' && msg.samples) {
        this.txQueue.push(msg.samples);
      } else if (msg.type === 'clear') {
        this.txQueue = [];
        this.txCurrent = null;
        this.txReadPos = 0;
      }
    };
  }

  process(inputs, outputs) {
    const input = inputs[0];
    const output = outputs[0];
    const frames = (output && output[0]) ? output[0].length : ((input && input[0]) ? input[0].length : 128);
    const inChCount = input ? input.length : 0;
    const outChCount = output ? output.length : 0;

    for (let i = 0; i < frames; i++) {
      // 1. Capture mono downmix from microphone
      let rxSample = 0.0;
      if (inChCount > 0) {
        for (let c = 0; c < inChCount; c++) {
          if (input[c]) rxSample += input[c][i];
        }
        rxSample /= inChCount;
      }

      // 2. Render next TX sample (or silence)
      let txSample = 0.0;
      if (!this.txCurrent && this.txQueue.length > 0) {
        this.txCurrent = this.txQueue.shift();
        this.txReadPos = 0;
      }
      if (this.txCurrent) {
        txSample = this.txCurrent[this.txReadPos++];
        if (this.txReadPos >= this.txCurrent.length) {
          this.txCurrent = null;
          this.txReadPos = 0;
        }
      }

      for (let c = 0; c < outChCount; c++) {
        if (output[c]) output[c][i] = txSample;
      }

      this.rxBuf[this.bufPos] = rxSample;
      this.txRefBuf[this.bufPos] = txSample;
      this.bufPos++;

      if (this.bufPos >= this.chunkSize) {
        const txActive = !!(this.txCurrent || this.txQueue.length > 0);
        const txProgress = this.txCurrent ? (this.txReadPos / this.txCurrent.length) : 0;
        const rxOut = this.rxBuf;
        const txOut = this.txRefBuf;
        this.rxBuf = new Float32Array(this.chunkSize);
        this.txRefBuf = new Float32Array(this.chunkSize);
        this.bufPos = 0;
        this.port.postMessage(
          { rx: rxOut, tx: txOut, txActive, txProgress },
          [rxOut.buffer, txOut.buffer]
        );
      }
    }
    return true;
  }
}

registerProcessor('sac-duplex-processor', SACDuplexProcessor);
