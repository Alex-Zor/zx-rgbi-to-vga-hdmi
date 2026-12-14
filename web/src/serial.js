// Web Serial link to the board's machine protocol (see src/serial_menu.c):
//   "$get\n", "$set <key> <value>\n", "$save\n" -> key=value lines, then "$ok" or "$err"
class BoardLink {
  constructor(onLog, onClose) {
    this.onLog = onLog;
    this.onClose = onClose;
    this.port = null;
    this.writer = null;
    this.reader = null;
    this.pending = null;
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
    let text = '';

    this.reader = this.port.readable.getReader();
    try {
      while (true) {
        const { value, done } = await this.reader.read();
        if (done)
          break;
        text += decoder.decode(value, { stream: true });

        let end;
        while ((end = text.indexOf('\n')) >= 0) {
          this.handleLine(text.slice(0, end).replace(/\r$/, ''));
          text = text.slice(end + 1);
        }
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
    const pair = /^([a-z0-9_]+)=(.*)$/.exec(line);

    if (cmd && (line === '$ok' || line === '$err'))
      this.finish(line === '$ok');
    else if (cmd && pair)
      cmd.values[pair[1]] = pair[2];
    else if (line.trim())
      this.onLog(line); // menu output or a late reply
  }

  finish(ok) {
    const cmd = this.pending;

    this.pending = null;
    clearTimeout(cmd.timer);
    cmd.resolve({ ok, values: cmd.values });
  }

  // Commands run one at a time; the promise gives { ok, values }
  command(text, timeoutMs = 3000) {
    const run = () => new Promise((resolve) => {
      if (!this.port) {
        resolve({ ok: false, values: {} });
        return;
      }
      this.pending = { values: {}, resolve, timer: 0 };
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
