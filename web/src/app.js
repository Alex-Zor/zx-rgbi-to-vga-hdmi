// Configuration page: shows the board settings and sends changes as $set commands

const OUTPUT_TYPES = ['HDMI', 'VGA'];

// video_out_mode_t order (src/g_config.h); DVI offers the first two, VGA all but 720x576
const VIDEO_MODES = [
  '640x480 @60Hz',
  '720x576 @50Hz',
  '800x600 @60Hz',
  '1024x768 @60Hz (div 3)',
  '1024x768 @60Hz (div 4)',
  '1280x1024 @60Hz (div 3)',
  '1280x1024 @60Hz (div 4)',
  '768x576 @60Hz',
];

// capture_mode_t order
const CAPTURE_MODES = ['7 MHz RGBI', '3.5 MHz RGBI (DDR)', '14 MHz / 2 RGBI', '14 MHz mono'];

// RGBI colors by the IRGB nibble
const RGBI_COLORS = Array.from({ length: 16 }, (_, i) => {
  const level = i & 8 ? 0xff : 0xcd;
  return [i & 4 ? level : 0, i & 2 ? level : 0, i & 1 ? level : 0];
});

const POLL_MS = 1000;
const LOG_LINES = 300;

const $ = (sel) => document.querySelector(sel);
const link = new BoardLink(log, onDisconnected);

let values = {};
const pendingSets = new Map(); // key -> value not sent yet (sliders send only the latest)
let sending = false;
let polling = false;
let dragging = null;
let previewing = false;
let previewLoop = false;

function log(text) {
  const pre = $('#log');
  const lines = (pre.textContent + text + '\n').split('\n');
  pre.textContent = lines.slice(-LOG_LINES - 1).join('\n');
  pre.scrollTop = pre.scrollHeight;
}

function num(key) {
  return Number(values[key]);
}

// ---- controls ----

function setup() {
  for (const el of document.querySelectorAll('[data-key]')) {
    if (el.type === 'range')
      setupRange(el);
    else
      el.addEventListener('change', () => queueSet(el.dataset.key, el.type === 'checkbox' ? (el.checked ? 1 : 0) : el.value));
  }

  for (const bit of document.querySelectorAll('#pin_inv input')) {
    bit.addEventListener('change', () => {
      let mask = 0;
      for (const b of document.querySelectorAll('#pin_inv input'))
        if (b.checked)
          mask |= 1 << Number(b.dataset.bit);
      queueSet('pin_inv', mask);
    });
  }

  $('#connect').addEventListener('click', toggleConnection);
  $('#save').addEventListener('click', save);
  $('#preview_run').addEventListener('click', () => (previewing ? stopPreview() : startPreview()));

  if (!BoardLink.supported()) {
    $('#unsupported').hidden = false;
    $('#connect').disabled = true;
  }

  document.addEventListener('pointerup', () => (dragging = null));
  setInterval(poll, POLL_MS);
}

// a range gets -/+ buttons and a value; it sends while dragging
function setupRange(range) {
  const minus = document.createElement('button');
  const plus = document.createElement('button');
  const out = document.createElement('output');

  minus.className = plus.className = 'step';
  minus.textContent = '−';
  plus.textContent = '+';
  range.before(minus);
  range.after(plus, out);
  range.output = out;

  const send = () => {
    out.value = range.value;
    queueSet(range.dataset.key, range.value);
  };

  range.addEventListener('input', send);
  range.addEventListener('pointerdown', () => (dragging = range));
  minus.addEventListener('click', () => {
    range.stepDown();
    send();
  });
  plus.addEventListener('click', () => {
    range.stepUp();
    send();
  });
}

function queueSet(key, value) {
  pendingSets.set(key, value);
  sendPending();
}

async function sendPending() {
  if (sending)
    return;
  sending = true;

  while (pendingSets.size && link.connected) {
    const [key, value] = pendingSets.entries().next().value;
    pendingSets.delete(key);

    const reply = await link.command(`set ${key} ${value}`);
    if (!reply.ok)
      log(`Rejected: ${key} = ${value}`);
  }

  sending = false;
  await refresh();
}

// ---- reading ----

async function refresh() {
  if (!link.connected)
    return;

  const reply = await link.command('get');
  if (reply.ok) {
    values = reply.values;
    render();
  }
}

async function poll() {
  if (polling || sending || pendingSets.size || !link.connected || document.hidden)
    return;
  polling = true;
  await refresh();
  polling = false;
}

function render() {
  const isVga = num('out_type') === 1;
  const sc = isVga && num('scandoubler') === 1;
  const mono = num('cap_mode') === 3;

  $('#device').textContent = `FW ${values.fw} · ${OUTPUT_TYPES[num('out_type')]} · ` +
    `${CAPTURE_MODES[num('cap_mode')]} · ${(num('cap_freq') / 1e6).toFixed(2)} MHz`;

  // resolutions the output type supports
  const mode = $('[data-key="mode"]');
  const modes = VIDEO_MODES.map((name, i) => ({ name, i })).filter(({ i }) => (isVga ? i !== 1 : i <= 1));
  const optionList = modes.map(({ i }) => i).join();
  if (mode.dataset.options !== optionList) {
    mode.dataset.options = optionList;
    mode.replaceChildren(...modes.map(({ name, i }) => new Option(name, i)));
  }

  $('[data-key="y_offset"]').max = values.y_offset_max;
  $('[data-key="x_offset"]').max = values.x_offset_max;

  for (const el of document.querySelectorAll('[data-key]')) {
    const key = el.dataset.key;
    if (!(key in values) || el === dragging || pendingSets.has(key))
      continue;
    if (el.type === 'checkbox')
      el.checked = num(key) === 1;
    else
      el.value = values[key];
    if (el.output)
      el.output.value = values[key];
  }

  for (const bit of document.querySelectorAll('#pin_inv input'))
    bit.checked = ((num('pin_inv') >> Number(bit.dataset.bit)) & 1) === 1;

  // the same items the OSD dims
  dim('mode', sc); // the scandoubler always outputs 576p @50Hz
  dim('scandoubler', !isVga);
  dim('scanlines', !isVga);
  dim('buffering', sc);
  dim('frame_blend', sc || mono);
  $('#sd_timing').classList.toggle('off', !isVga);
  $('#sd_stats').hidden = !sc;

  if (sc)
    renderStats();
}

function dim(key, off) {
  $(`[data-key="${key}"]`).closest('.row').classList.toggle('off', off);
}

// same figures as the serial menu "g" -> "c" (27 output pixels per us, 32 us per line)
function renderStats() {
  const frames = num('gl_frames');
  const shorter = num('gl_shorter');
  const longer = num('gl_longer');
  const period = num('gl_period_us');
  const trim = num('gl_trim');
  const rows = [
    ['Frames', frames],
    ['Shorter / longer frames', `${shorter} / ${longer}`],
    ['Relocks', num('gl_relocks')],
    ['Phase error', `${num('gl_err_us') * 27} px (${num('gl_err_us')} us)`],
    ['Phase error min / max', `${num('gl_err_min_us') * 27} / ${num('gl_err_max_us') * 27} px`],
    ['Input frame', `${period} us (${(period / 32).toFixed(2)} lines)`],
    ['Nominal frame', `${num('gl_target_lines')} lines`],
    ['Pixel clock trim', `${trim >= 0 ? '+' : ''}${trim}/256`],
  ];

  if (frames)
    rows.push(['Drift per 100 frames', `${Math.trunc(((shorter - longer) * 86400) / frames)} px`]);

  $('#stats').replaceChildren(...rows.flatMap(([name, value]) => {
    const dt = document.createElement('dt');
    const dd = document.createElement('dd');
    dt.textContent = name;
    dd.textContent = value;
    return [dt, dd];
  }));
}

// ---- screen capture ----

// frames one after another, as fast as the USB port gives them; the board outputs black meanwhile to send faster
async function startPreview() {
  previewing = true;
  $('#preview_run').textContent = 'Stop';
  setVideoOff(true);
  if (previewLoop) // the last request of a stopped preview is still on the way
    return;
  previewLoop = true;

  let full = true; // the first frame, and after a lost one, has all lines
  let frames = 0;
  let bytes = 0;
  let firstCount = null;
  let since = performance.now();

  while (previewing && link.connected) {
    if (sending || pendingSets.size) { // settings go first
      await new Promise((resolve) => setTimeout(resolve, 50));
      continue;
    }

    const reply = await link.command(full ? 'frame full' : 'frame', 5000);
    full = !reply.ok || !reply.frame;
    if (full)
      continue;

    const f = reply.frame;
    drawFrame(f);

    frames++;
    bytes += f.size;
    if (firstCount === null)
      firstCount = f.count;

    const now = performance.now();
    const seconds = (now - since) / 1000;
    if (seconds >= 1) {
      // the board captures frame_count frames: the ones between those shown were skipped
      const captured = (f.count - firstCount) / seconds;
      $('#preview_info').textContent = `${f.width}x${f.height} · capture ${captured.toFixed(1)} fps · ` +
        `shown ${(frames / seconds).toFixed(1)} fps · ${Math.round(bytes / frames)} bytes/frame`;
      frames = 0;
      bytes = 0;
      firstCount = f.count;
      since = now;
    }
  }

  previewLoop = false;
  if (previewing) // disconnected
    stopPreview();
}

// the board turns the video back on by itself 2 s after the last frame
function setVideoOff(off) {
  if (link.connected)
    link.command(`set video_off ${off ? 1 : 0}`);
}

function stopPreview() {
  if (previewing)
    setVideoOff(false);
  previewing = false;
  $('#preview_run').textContent = 'Start';
  $('#preview_info').textContent = 'Stopped';
}

function drawFrame(frame) {
  const canvas = $('#preview');
  const mono = frame.capMode === 3;

  if (canvas.width !== frame.width || canvas.height !== frame.height) {
    canvas.width = frame.width;
    canvas.height = frame.height;
  }
  // the mono pixel is half as wide
  canvas.style.aspectRatio = `${mono ? frame.width / 2 : frame.width} / ${frame.height}`;

  const ctx = canvas.getContext('2d');
  const image = ctx.createImageData(frame.width, frame.height);
  const px = image.data;
  let o = 0;

  for (let y = 0; y < frame.height; y++) {
    const row = y * frame.stride;
    for (let x = 0; x < frame.width; x++) {
      let rgb;
      if (mono)
        rgb = (frame.data[row + (x >> 3)] >> (7 - (x & 7))) & 1 ? RGBI_COLORS[15] : RGBI_COLORS[0];
      else
        rgb = RGBI_COLORS[(frame.data[row + (x >> 1)] >> ((x & 1) * 4)) & 0x0f];
      px[o++] = rgb[0];
      px[o++] = rgb[1];
      px[o++] = rgb[2];
      px[o++] = 255;
    }
  }
  ctx.putImageData(image, 0, 0);
}

// ---- connection ----

async function toggleConnection() {
  if (link.connected) {
    await link.disconnect();
    return;
  }

  try {
    await link.connect();
  } catch (e) {
    if (e.name !== 'NotFoundError') // the port chooser was closed
      log('Connect failed: ' + e.message);
    return;
  }

  log('Connected');
  $('#connect').textContent = 'Disconnect';
  $('#connect').classList.remove('primary');
  await refresh();

  if (!('fw' in values)) {
    log('No reply: is the OSD menu open, or is the firmware older than the web protocol?');
    return;
  }
  $('#panels').classList.remove('disabled');
  $('#save').disabled = false;
}

function onDisconnected() {
  log('Disconnected');
  previewing = false;
  values = {};
  pendingSets.clear();
  $('#connect').textContent = 'Connect';
  $('#connect').classList.add('primary');
  $('#panels').classList.add('disabled');
  $('#save').disabled = true;
  $('#device').textContent = 'Not connected';
}

async function save() {
  $('#save').disabled = true;
  const reply = await link.command('save', 8000);
  log(reply.ok ? 'Settings saved to flash' : 'Save failed');
  $('#save').disabled = !link.connected;
}

setup();
