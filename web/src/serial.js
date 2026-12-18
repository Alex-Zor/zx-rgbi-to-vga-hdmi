// Web Serial link to the board's machine protocol (see src/serial_menu.c):
//   "$get\n", "$set <key> <value>\n", "$save\n" -> key=value lines, then "$ok" or "$err"; besides the values
//   "$get" gives "<key>.opts", "<key>.range", "off" and "stat.<name>" lines (see render in app.js)
//   "$frame [full]\n" -> a "$frame <cap_mode> <width> <height> <stride> <frame_count>" line, the changed lines
//   (see decodeFrame), then "$ok"
class BoardLink {
  constructor(onLog, onClose) {
    this.onLog = onLog;
    this.onClose = onClose;
    this.port = null;
    this.writer = null;
    this.reader = null;
    this.pending = null;
    this.frame = null; // the frame being received
    this.image = null; // the picture the frames update
    this.queue = Promise.resolve();
    this.encoder = new TextEncoder();
  }

  static supported() {
    return 'serial' in navigator;
  }

  get connected() {
    return this.port !== null;
  }

  async connect() {
    const port = await navigator.serial.requestPort();
    // the USB CDC ignores the rate, but 1200 would reboot the RP2040 into BOOTSEL
    await port.open({ baudRate: 115200 });
    // the board only sends output to a host that set DTR
    await port.setSignals({ dataTerminalReady: true }).catch(() => {});
    this.port = port;
    this.writer = port.writable.getWriter();
    this.readLoop();
  }

  async disconnect() {
    if (!this.port)
      return;
    try {
      if (this.reader)
        await this.reader.cancel();
    } catch (e) {
      // the port may already be gone
    }
  }

  async readLoop() {
    const decoder = new TextDecoder();
    let rest = new Uint8Array(0);

    this.reader = this.port.readable.getReader();
    try {
      while (true) {
        const { value, done } = await this.reader.read();
        if (done)
          break;

        const bytes = new Uint8Array(rest.length + value.length);
        bytes.set(rest);
        bytes.set(value, rest.length);

        // lines, or the raw bytes of a frame
        let pos = 0;
        while (pos < bytes.length) {
          if (this.frame) {
            pos = this.decodeFrame(bytes, pos);
            continue;
          }

          const end = bytes.indexOf(10, pos);
          if (end < 0)
            break;
          this.handleLine(decoder.decode(bytes.subarray(pos, end)).replace(/\r$/, ''));
          pos = end + 1;
        }
        rest = bytes.slice(pos);
      }
    } catch (e) {
      this.onLog('Read error: ' + e.message);
    }

    this.reader.releaseLock();
    this.reader = null;
    await this.close();
  }

  async close() {
    const port = this.port;

    this.port = null;
    if (this.pending)
      this.finish(false);
    try {
      this.writer.releaseLock();
      await port.close();
    } catch (e) {
      // closing a removed device fails, nothing to do
    }
    this.onClose();
  }

  handleLine(line) {
    const cmd = this.pending;
    const pair = /^([^=$][^=]*)=(.*)$/.exec(line);
    const frame = /^\$frame (\d+) (\d+) (\d+) (\d+) (\d+)$/.exec(line);

    if (frame) {
      const [capMode, width, height, stride, count] = frame.slice(1).map(Number);
      let image = this.image;
      if (!image || image.capMode !== capMode || image.width !== width || image.height !== height || image.stride !== stride)
        image = this.image = { capMode, width, height, stride, data: new Uint8Array(height * stride) };
      image.count = count;
      this.frame = { image, y: 0, out: 0, lineLeft: 0, lit: 0, rep: 0, size: 0 };
    } else if (cmd && (line === '$ok' || line === '$err'))
      this.finish(line === '$ok');
    else if (cmd && pair)
      cmd.values[pair[1]] = pair[2];
    else if (line.trim())
      this.onLog(line); // a late reply
  }

  // Frame records: a skip byte (0..254: skip that many lines, then one line follows unless the last line is
  // passed; 255: skip 255 lines), and the line in RLE: a control byte below 0x80 with (c + 1) literal bytes, or
  // from 0x80 up with one byte repeated (c - 0x80 + 3) times. Gives the position after the bytes it used.
  decodeFrame(bytes, pos) {
    const f = this.frame;
    const { data, height, stride } = f.image;

    while (pos < bytes.length) {
      const byte = bytes[pos++];
      f.size++;

      if (f.lineLeft === 0) {
        f.y += byte;
        if (byte !== 255 && f.y < height) {
          f.out = f.y * stride;
          f.lineLeft = stride;
          f.y++;
        }
      } else if (f.lit) {
        data[f.out++] = byte;
        f.lit--;
        f.lineLeft--;
      } else if (f.rep) {
        const n = Math.min(f.rep, f.lineLeft);
        data.fill(byte, f.out, f.out + n);
        f.out += n;
        f.lineLeft -= n;
        f.rep = 0;
      } else if (byte < 0x80) {
        f.lit = byte + 1;
      } else {
        f.rep = byte - 0x80 + 3;
      }

      if (f.lineLeft === 0 && f.y >= height) {
        this.frame = null;
        if (this.pending)
          this.pending.frame = { ...f.image, size: f.size };
        break;
      }
    }

    return pos;
  }

  finish(ok) {
    const cmd = this.pending;

    this.pending = null;
    if (this.frame) { // a frame cut short by a timeout: its lines are not known
      this.frame = null;
      this.image = null;
    }
    clearTimeout(cmd.timer);
    cmd.resolve({ ok, values: cmd.values, frame: cmd.frame });
  }

  // Commands run one at a time; the promise gives { ok, values, frame }
  command(text, timeoutMs = 3000) {
    const run = () => new Promise((resolve) => {
      if (!this.port) {
        resolve({ ok: false, values: {} });
        return;
      }
      this.pending = { values: {}, frame: null, resolve, timer: 0 };
      this.pending.timer = setTimeout(() => {
        this.onLog('No reply to $' + text);
        this.finish(false);
      }, timeoutMs);
      this.writer.write(this.encoder.encode('$' + text + '\n')).catch((e) => this.onLog('Write error: ' + e.message));
    });

    this.queue = this.queue.then(run);
    return this.queue;
  }
}
