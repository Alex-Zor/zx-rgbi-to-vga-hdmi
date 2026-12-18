// Configuration page: shows the board settings and sends changes as $set commands

// RGBI colors by the IRGB nibble
const RGBI_COLORS = Array.from({ length: 16 }, (_, i) => {
  const level = i & 8 ? 0xff : 0xcd;
  return [i & 4 ? level : 0, i & 2 ? level : 0, i & 1 ? level : 0];
});

const POLL_MS = 1000;

const $ = (sel) => document.querySelector(sel);
const link = new BoardLink(log, onDisconnected);

let values = {};
const pendingSets = new Map(); // key -> value not sent yet (sliders send only the latest)
let sending = false;
let polling = false;
let dragging = null;
let previewing = false;
let previewLoop = false;
let crop = null; // the part of the frame that was not black since Start
const source = document.createElement('canvas'); // the cropped frame, a pixel per captured pixel
const scaled = document.createElement('canvas'); // its whole multiple step of the sharp scaling
source.width = 416;
source.height = 304;

// messages go to the browser console; notify() also shows one in the header for a few seconds
let messageTimer = 0;

function log(text) {
  console.log(text);
}

function notify(text) {
  log(text);
  $('#message').textContent = text;
  clearTimeout(messageTimer);
  messageTimer = setTimeout(() => ($('#message').textContent = ''), 4000);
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
  $('#settings_toggle').addEventListener('click', () => showSettings($('#settings_box').hidden));
  showSettings(localStorage.getItem('settings_hidden') !== '1');
  $('#advanced').addEventListener('change', () => showAdvanced($('#advanced').checked));
  showAdvanced(localStorage.getItem('advanced') === '1');

  if (!BoardLink.supported()) {
    $('#unsupported').hidden = false;
    $('#connect').disabled = true;
  }

  document.addEventListener('pointerup', () => (dragging = null));
  window.addEventListener('resize', fitPreview);
  const resize = new ResizeObserver(fitPreview);
  resize.observe($('#settings_box'));
  resize.observe($('header'));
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
      notify(`Rejected: ${key} = ${value}`);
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

// "value=name|value=name" of a "<key>.opts" line
function parseOptions(text) {
  return (text || '').split('|').filter(Boolean).map((item) => {
    const at = item.indexOf('=');
    return [item.slice(0, at), item.slice(at + 1)];
  });
}

// name of the current choice of a list setting
function optionName(key) {
  const option = parseOptions(values[`${key}.opts`]).find(([value]) => value === values[key]);
  return option ? option[1] : values[key];
}

// The board tells what to show besides the values: the choices of the lists ("<key>.opts"), the limits of the
// sliders ("<key>.range": min,max,step), the settings without effect ("off": keys) and the statistics ("stat.").
function render() {
  $('#device').textContent = `FW ${values.fw} · ${optionName('out_type')} · ${optionName('cap_mode')} · ` +
    `${(num('cap_freq') / 1e6).toFixed(2)} MHz`;

  for (const select of document.querySelectorAll('select[data-key]')) {
    const options = values[`${select.dataset.key}.opts`];
    if (options !== undefined && select.dataset.options !== options) {
      select.dataset.options = options;
      select.replaceChildren(...parseOptions(options).map(([value, name]) => new Option(name, value)));
    }
  }

  for (const range of document.querySelectorAll('input[type="range"][data-key]')) {
    const limits = values[`${range.dataset.key}.range`];
    if (limits)
      [range.min, range.max, range.step] = limits.split(',');
  }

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
  const off = new Set((values.off || '').split(','));
  for (const el of document.querySelectorAll('[data-key]'))
    el.closest('.row').classList.toggle('off', off.has(el.dataset.key));

  renderStats();
}

// scandoubler genlock statistics: the "stat.<name>" lines as they come
function renderStats() {
  const rows = Object.entries(values).filter(([key]) => key.startsWith('stat.'));

  $('#sd_stats').hidden = rows.length === 0 || !$('#advanced').checked;
  $('#stats').replaceChildren(...rows.flatMap(([key, value]) => {
    const dt = document.createElement('dt');
    const dd = document.createElement('dd');
    dt.textContent = key.slice(5);
    dd.textContent = value;
    return [dt, dd];
  }));
}

// ---- screen capture ----

// frames one after another, as fast as the USB port gives them; the board outputs black meanwhile to send faster
async function startPreview() {
  previewing = true;
  crop = null;
  $('#preview_run').textContent = 'Stop';
  $('#preview_box').hidden = false; // the picture is shown only while it is captured
  fitPreview();
  setVideoOff(true);
  if (previewLoop) // the last request of a stopped preview is still on the way
    return;
  previewLoop = true;

  let full = true; // the first frame, and after a lost one, has all lines
  let frames = 0;
  let bytes = 0;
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

    const now = performance.now();
    const seconds = (now - since) / 1000;
    if (seconds >= 1) {
      $('#preview_info').textContent = `${(frames / seconds).toFixed(1)} fps · ${Math.round(bytes / frames)} B/frame`;
      frames = 0;
      bytes = 0;
      since = now;
    }
  }

  previewLoop = false;
  if (previewing) // disconnected
    stopPreview();
}

// the scandoubler sync timing and the genlock statistics are shown on request only
function showAdvanced(show) {
  $('#advanced').checked = show;
  $('#sd_timing').hidden = !show;
  localStorage.setItem('advanced', show ? '1' : '0');
  renderStats();
}

function showSettings(show) {
  $('#settings_box').hidden = !show;
  $('#settings_toggle').textContent = show ? 'Settings ▴' : 'Settings ▾';
  localStorage.setItem('settings_hidden', show ? '0' : '1');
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
  hidePreview();
  $('#preview_run').textContent = 'Start';
  $('#preview_info').textContent = '';
}

function drawFrame(frame) {
  const mono = frame.stride * 8 === frame.width; // 8 pixels a byte, else RGBI with 2
  const image = new ImageData(frame.width, frame.height);
  const px = image.data;
  let o = 0;
  let left = frame.width;
  let right = -1;
  let top = frame.height;
  let bottom = -1;

  for (let y = 0; y < frame.height; y++) {
    const row = y * frame.stride;
    for (let x = 0; x < frame.width; x++) {
      const c = mono ? ((frame.data[row + (x >> 3)] >> (7 - (x & 7))) & 1) * 15 : (frame.data[row + (x >> 1)] >> ((x & 1) * 4)) & 0x0f;
      const rgb = RGBI_COLORS[c];
      px[o++] = rgb[0];
      px[o++] = rgb[1];
      px[o++] = rgb[2];
      px[o++] = 255;
      if (c & 7) { // not black
        left = Math.min(left, x);
        right = Math.max(right, x);
        top = Math.min(top, y);
        bottom = Math.max(bottom, y);
      }
    }
  }

  // the black margins outside the picture are cut off: the crop only grows, and starts again with the frame size
  const fresh = !crop || crop.frameWidth !== frame.width || crop.frameHeight !== frame.height;
  if (fresh)
    crop = { frameWidth: frame.width, frameHeight: frame.height, left, right, top, bottom, mono };
  else
    crop = { ...crop, left: Math.min(crop.left, left), right: Math.max(crop.right, right),
      top: Math.min(crop.top, top), bottom: Math.max(crop.bottom, bottom) };

  const all = crop.right < 0; // nothing but black yet
  const x0 = all ? 0 : crop.left;
  const y0 = all ? 0 : crop.top;
  const w = all ? frame.width : crop.right - crop.left + 1;
  const h = all ? frame.height : crop.bottom - crop.top + 1;

  const resized = source.width !== w || source.height !== h;
  if (resized) {
    source.width = w;
    source.height = h;
  }
  source.getContext('2d', { willReadFrequently: true }).putImageData(image, -x0, -y0, x0, y0, w, h);

  // a new crop is fitted even when it is as large as the last one: the pixel shape may differ
  if (resized || fresh)
    fitPreview();
  else
    present();
}

// the last picture does not stay on the page
function hidePreview() {
  const canvas = $('#preview');

  $('#preview_box').hidden = true;
  canvas.getContext('2d').clearRect(0, 0, canvas.width, canvas.height);
}

// sharp scaling: nearest to a whole multiple of the frame, then smoothing only for the rest
function present() {
  const canvas = $('#preview');
  const ctx = canvas.getContext('2d');
  const sctx = scaled.getContext('2d');

  scaled.width = source.width * Math.max(1, Math.floor(canvas.width / source.width));
  scaled.height = source.height * Math.max(1, Math.floor(canvas.height / source.height));
  sctx.imageSmoothingEnabled = false;
  sctx.drawImage(source, 0, 0, scaled.width, scaled.height);
  ctx.imageSmoothingEnabled = true;
  ctx.drawImage(scaled, 0, 0, canvas.width, canvas.height);
}

// the picture as large as the section width and the window height left below it allow
function fitPreview() {
  const canvas = $('#preview');
  const box = $('#preview_box');

  if (box.hidden)
    return;

  const style = getComputedStyle(box);
  const width = box.clientWidth - parseFloat(style.paddingLeft) - parseFloat(style.paddingRight);
  const below = parseFloat(style.paddingBottom) + parseFloat(style.borderBottomWidth) + parseFloat(getComputedStyle(document.body).paddingBottom);
  const height = Math.max(150, window.innerHeight - (canvas.getBoundingClientRect().top + window.scrollY) - below - 1);
  const pixelWidth = crop && crop.mono ? 0.5 : 1; // the mono pixel is half as wide
  const scale = Math.min(width / (source.width * pixelWidth), height / source.height);
  const cssWidth = Math.floor(source.width * pixelWidth * scale);
  const cssHeight = Math.floor(source.height * scale);

  canvas.style.width = `${cssWidth}px`;
  canvas.style.height = `${cssHeight}px`;
  canvas.width = Math.round(cssWidth * devicePixelRatio);
  canvas.height = Math.round(cssHeight * devicePixelRatio);
  present();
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
      notify('Connect failed: ' + e.message);
    return;
  }

  log('Connected');
  $('#connect').textContent = 'Disconnect';
  $('#connect').classList.remove('primary');
  await refresh();

  if (!('fw' in values)) {
    notify('No reply: is the OSD menu open, or is the firmware older than the web protocol?');
    return;
  }
  if (!('out_type.opts' in values)) {
    notify('The firmware is older than this page: it does not tell its settings lists.');
    return;
  }
  $('#panels').classList.remove('disabled');
  $('#preview_run').disabled = false;
  $('#save').disabled = false;
}

function onDisconnected() {
  log('Disconnected');
  previewing = false;
  hidePreview();
  values = {};
  pendingSets.clear();
  $('#connect').textContent = 'Connect';
  $('#connect').classList.add('primary');
  $('#panels').classList.add('disabled');
  $('#preview_run').disabled = true;
  $('#save').disabled = true;
  $('#device').textContent = 'Not connected';
}

async function save() {
  $('#save').disabled = true;
  const reply = await link.command('save', 8000);
  notify(reply.ok ? 'Settings saved to flash' : 'Save failed');
  $('#save').disabled = !link.connected;
}

setup();
