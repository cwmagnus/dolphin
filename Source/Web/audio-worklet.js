// Plays the emulator's sound. WebAudioStream (Source/Core/AudioCommon/WebAudioStream.cpp) mixes
// into a ring buffer in the WebAssembly memory, which is shared; this reads from it on the
// browser's audio thread. Layout of the ring: frames written (u32), frames read (u32), frames it
// holds (u32), sample rate (u32), frames played as silence for want of any (u32), then the samples, 16-bit, left and right interleaved.
class DolphinAudio extends AudioWorkletProcessor {
  constructor() {
    super();
    this.silent = true;
    this.lastLeft = this.lastRight = 0;
    this.port.onmessage = ({ data: { buffer, ring } }) => {
      this.buffer = buffer;
      this.ring = ring;
      this.counters = new Int32Array(buffer, ring, 5);
    };
  }

  process(inputs, outputs) {
    const left = outputs[0][0];
    const right = outputs[0][1] ?? left;
    if (!this.counters) return true;
    if (!this.samples) {
      // The emulator sets the ring's size when its sound starts, which can be after this got the
      // ring. Reading samples before that would play NaN, and NaN silences the whole page.
      const frames = Atomics.load(this.counters, 2);
      if (!frames) return true;
      this.mask = frames - 1;
      this.samples = new Int16Array(this.buffer, this.ring + 20, frames * 2);
    }
    const read = Atomics.load(this.counters, 1);
    const count = Math.min((Atomics.load(this.counters, 0) - read) >>> 0, left.length);
    for (let i = 0; i < count; i++) {
      const at = ((read + i) & this.mask) * 2;
      left[i] = this.samples[at] / 32768;
      right[i] = this.samples[at + 1] / 32768;
    }
    // What isn't there yet is silent: the last sample fades out, and the sound fades in after it,
    // so that neither end clicks.
    if (this.silent && count > 0) {
      for (let i = 0; i < count; i++) {
        left[i] *= i / count;
        right[i] *= i / count;
      }
      this.silent = false;
    }
    if (count > 0) {
      this.lastLeft = left[count - 1];
      this.lastRight = right[count - 1];
    }
    if (count < left.length) {
      for (let i = count; i < left.length; i++) {
        left[i] = this.lastLeft *= 0.95;
        right[i] = this.lastRight *= 0.95;
      }
      this.silent = true;
      Atomics.add(this.counters, 4, left.length - count);
    }
    Atomics.store(this.counters, 1, read + count);
    // The thread that mixes waits for this, also when there was nothing to play.
    Atomics.notify(this.counters, 1);
    return true;
  }
}

registerProcessor('dolphin-audio', DolphinAudio);
