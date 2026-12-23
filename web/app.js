// MX Player on ESP32 — web converter, single page.
// ffmpeg.wasm converts, esptool-js flashes, zip.js packs the batch.

import { ESPLoader, Transport } from './vendor/esptool/esptool.bundle.js';
import { makeZip, crc32 } from './zip.js';

const $ = (id) => document.getElementById(id);
const STOPPED = Symbol('stopped');

const state = {
  jobs: [],
  sel: null,
  fps: 15,
  q: 6,
  audio: true,
  gain: 6,
  w: 320,
  h: 240,
  crop: true,
  bars: true,        // cut detected letterbox / pillarbox bars before framing
  miniVariant: localStorage.getItem('mxp.miniInput') === 'buttons' ? 'buttons' : 'encoder',
  busy: false,
  cancel: false,
  phase: '',
  zipping: false,
  ffmpeg: null,
  engine: 'idle',
  fwReady: false,
  activeJob: null,
  dragging: null,
  devFiles: [],
  uploading: false,
  fwOk: false,
  connectedBoard: null,
};

// ---------------------------------------------------------------- helpers
const kbFor = (q) => {
  const base = { 4: 11, 6: 7, 8: 5 }[q] || 7;
  return state.w <= 160 ? Math.max(2, Math.round(base * 0.55)) : base;
};
const frameBudgetKb = () => (state.w <= 160 ? 28 : 96);   // JPEG_BUF_SIZE per board
const clamp = (v, a, b) => Math.max(a, Math.min(b, v));

const fmtBytes = (b) => {
  if (!b) return '0 MB';
  if (b >= 1073741824) return (b / 1073741824).toFixed(2) + ' GB';
  if (b >= 1048576) return (b / 1048576).toFixed(1) + ' MB';
  return Math.round(b / 1024) + ' KB';
};

const fmtTime = (s) => {
  if (!s || !isFinite(s)) return '0:00';
  const m = Math.floor(s / 60);
  const sec = Math.floor(s % 60);
  return m + ':' + String(sec).padStart(2, '0');
};

const sanitize = (s) =>
  (s || '').replace(/[\\/:*?"<>|\u0000-\u001f]/g, '_').replace(/^[. ]+|[. ]+$/g, '').slice(0, 120);

const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));

function verAtLeast(a, b) {
  const pa = String(a).split('.').map(Number);
  const pb = String(b).split('.').map(Number);
  for (let i = 0; i < 3; i++) {
    const x = pa[i] || 0;
    const y = pb[i] || 0;
    if (x !== y) return x > y;
  }
  return true;
}

const aviName = (s) => {
  const base = sanitize(String(s || '')).replace(/\.[^./\\]+$/, '').trim();
  return (base || 'clip') + '.avi';
};

// "1:23", "1:02:03" or a plain number of seconds
function parseTime(s) {
  const t = String(s || '').trim();
  if (!t) return NaN;
  if (/^\d+(\.\d+)?$/.test(t)) return parseFloat(t);
  const p = t.split(':').map(Number);
  if (!p.length || p.some((v) => !isFinite(v))) return NaN;
  return p.reduce((a, v) => a * 60 + v, 0);
}

let statusTimer = 0;
function setStatus(text, kind = '') {
  $('statusText').textContent = text;
  $('statusDot').className = 'status-dot' + (kind === 'busy' ? ' busy' : kind === 'err' ? ' err' : '');
  clearTimeout(statusTimer);
  if (kind === 'busy') return;
  statusTimer = setTimeout(() => { $('statusDot').className = 'status-dot'; }, 2500);
}

function triggerDownload(blob, name) {
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url;
  a.download = name;
  a.rel = 'noopener';
  document.body.append(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 30000);
}

// ---------------------------------------------------------------- video
const video = document.createElement('video');
video.muted = false;          // the preview plays sound; btnMute toggles it
video.playsInline = true;
video.preload = 'auto';

const canvas = $('previewCanvas');
const ctx = canvas.getContext('2d');

// ---------------------------------------------------------------- framing
// One geometry for the preview, the real-time capture path and ffmpeg, so
// what is on screen is exactly what gets encoded.
//   active area : the source minus detected black bars (job.bars, source px)
//   fill / fit  : cover or contain the active area, times the clip's zoom
//   pan         : -1..1 per axis, where the crop window sits in the slack
const rfOf = (job) => job.rf || (job.rf = { px: 0, py: 0, zoom: 1 });

function activeRect(job, vw, vh) {
  const b = state.bars && job && job.bars;
  if (!b || !job.w || !job.h) return { x: 0, y: 0, w: vw, h: vh };
  const kx = vw / job.w;
  const ky = vh / job.h;
  return { x: b.x * kx, y: b.y * ky, w: b.w * kx, h: b.h * ky };
}

function frameGeom(job, vw, vh, W, H) {
  const A = activeRect(job, vw, vh);
  const rf = job ? rfOf(job) : { px: 0, py: 0, zoom: 1 };
  const base = state.crop ? Math.max(W / A.w, H / A.h) : Math.min(W / A.w, H / A.h);
  const s = base * rf.zoom;
  const axis = (a0, alen, out, pan) => {
    const r = alen * s;
    if (r <= out + 0.01) return { s0: a0, sl: alen, d0: (out - r) / 2, dl: r, room: 0 };
    const sl = out / s;
    const c = a0 + alen / 2 + pan * (alen - sl) / 2;
    return { s0: c - sl / 2, sl, d0: 0, dl: out, room: (alen - sl) / 2 };
  };
  const gx = axis(A.x, A.w, W, rf.px);
  const gy = axis(A.y, A.h, H, rf.py);
  return {
    sx: gx.s0, sy: gy.s0, sw: gx.sl, sh: gy.sl,
    dx: gx.d0, dy: gy.d0, dw: gx.dl, dh: gy.dl,
    s, roomX: gx.room, roomY: gy.room,
  };
}

function drawFramed(g, src, vw, vh, W, H, job) {
  const f = frameGeom(job, vw, vh, W, H);
  g.fillStyle = '#000';
  g.fillRect(0, 0, W, H);
  g.imageSmoothingEnabled = true;
  g.imageSmoothingQuality = 'high';
  g.drawImage(src, f.sx, f.sy, f.sw, f.sh, f.dx, f.dy, f.dw, f.dh);
}

// ffmpeg filter for the same geometry. The crop is written as fractions of
// iw/ih, so it stays right for rotated phone clips and non-square pixels
// (the browser reports display size, ffmpeg works in stored pixels).
function vfFor(job) {
  const W = state.w;
  const H = state.h;
  const tail = ',setsar=1,format=yuvj420p';
  if (!job || !job.w || !job.h) {
    return state.crop
      ? `scale=${W}:${H}:force_original_aspect_ratio=increase:flags=lanczos,crop=${W}:${H}` + tail
      : `scale=${W}:${H}:force_original_aspect_ratio=decrease:flags=lanczos,pad=${W}:${H}:(ow-iw)/2:(oh-ih)/2:color=black` + tail;
  }
  const f = frameGeom(job, job.w, job.h, W, H);
  const fr = (n, d) => Math.min(1, Math.max(0, n / d)).toFixed(6);
  const crop = `crop=w=trunc(iw*${fr(f.sw, job.w)}/2)*2:h=trunc(ih*${fr(f.sh, job.h)}/2)*2` +
               `:x=trunc(iw*${fr(f.sx, job.w)}):y=trunc(ih*${fr(f.sy, job.h)})`;
  const ev = (n, max) => Math.min(max, Math.max(2, Math.round(n / 2) * 2));
  const dw = ev(f.dw, W);
  const dh = ev(f.dh, H);
  let vf = crop + `,scale=${dw}:${dh}:flags=lanczos`;
  if (dw < W || dh < H) {
    const dx = Math.max(0, Math.min(W - dw, Math.round((W - dw) / 4) * 2));
    const dy = Math.max(0, Math.min(H - dh, Math.round((H - dh) / 4) * 2));
    vf += `,pad=${W}:${H}:${dx}:${dy}:color=black`;
  }
  return vf + tail;
}

// Letterbox / pillarbox detection on a few sampled frames. A row or column
// counts as a bar when it is dark in most usable frames, so a subtitle that
// sits in the bar on one frame does not break detection. Returns source px.
function barsFromSamples(samples, vw, vh) {
  const ok = samples.filter((sm) => sm.mean > 14);          // skip fades to black
  if (ok.length < 2) return null;
  const need = Math.ceil(ok.length * 0.6);
  const aw = ok[0].w;
  const ah = ok[0].h;
  const rowDark = new Array(ah).fill(0);
  const colDark = new Array(aw).fill(0);
  for (const sm of ok) {
    for (let y = 0; y < ah; y++) if (sm.rows[y]) rowDark[y]++;
    for (let x = 0; x < aw; x++) if (sm.cols[x]) colDark[x]++;
  }
  const lead = (arr) => { let n = 0; while (n < arr.length && arr[n] >= need) n++; return n; };
  const top = lead(rowDark);
  const bot = lead(rowDark.slice().reverse());
  const lef = lead(colDark);
  const rig = lead(colDark.slice().reverse());
  // one extra analysis pixel into the picture hides soft bar edges
  const pad = (n) => (n > 0 ? n + 1 : 0);
  const t = pad(top), b = pad(bot), l = pad(lef), r = pad(rig);
  if (t + b >= ah * 0.6 || l + r >= aw * 0.6) return null;
  if ((t + b) < ah * 0.03 && (l + r) < aw * 0.03) return null;
  const sy = vh / ah;
  const sx = vw / aw;
  const x = Math.round(l * sx);
  const y = Math.round(t * sy);
  return { x, y, w: Math.round(vw - (l + r) * sx), h: Math.round(vh - (t + b) * sy) };
}

function analyseFrame(v) {
  const aw = Math.min(192, v.videoWidth);
  const ah = Math.max(8, Math.round(aw * v.videoHeight / v.videoWidth));
  const c = document.createElement('canvas');
  c.width = aw; c.height = ah;
  const g = c.getContext('2d', { willReadFrequently: true });
  g.drawImage(v, 0, 0, aw, ah);
  const d = g.getImageData(0, 0, aw, ah).data;
  const luma = new Float32Array(aw * ah);
  let sum = 0;
  for (let i = 0, p = 0; i < luma.length; i++, p += 4) {
    const l = 0.299 * d[p] + 0.587 * d[p + 1] + 0.114 * d[p + 2];
    luma[i] = l;
    sum += l;
  }
  const dark = (vals) => {
    let mx = 0, tot = 0;
    for (const l of vals) { if (l > mx) mx = l; tot += l; }
    return mx < 42 && tot / vals.length < 20;
  };
  const rows = [];
  for (let y = 0; y < ah; y++) rows.push(dark(luma.subarray(y * aw, (y + 1) * aw)));
  const cols = [];
  const col = new Float32Array(ah);
  for (let x = 0; x < aw; x++) {
    for (let y = 0; y < ah; y++) col[y] = luma[y * aw + x];
    cols.push(dark(col));
  }
  return { w: aw, h: ah, rows, cols, mean: sum / luma.length };
}

function fitCanvas() {
  const box = $('screen').getBoundingClientRect();
  if (!box.width || !box.height) return;
  const cw = state.w || 320;
  const ch = state.h || 240;
  if (canvas.width !== cw || canvas.height !== ch) {
    canvas.width = cw;
    canvas.height = ch;
  }
  const s = Math.min((box.width - 24) / cw, (box.height - 24) / ch);
  canvas.style.width = Math.max(120, Math.round(cw * s)) + 'px';
  canvas.style.height = Math.max(96, Math.round(ch * s)) + 'px';
}
new ResizeObserver(fitCanvas).observe($('screen'));

function drawPreview() {
  const job = state.sel;
  if (!job || !video.videoWidth) return;
  const cw = state.w || 320;
  const ch = state.h || 240;
  if (canvas.width !== cw || canvas.height !== ch) {
    canvas.width = cw;
    canvas.height = ch;
    fitCanvas();
  }
  drawFramed(ctx, video, video.videoWidth, video.videoHeight, cw, ch, job);
  canvas.dataset.on = '1';
  $('screenEmpty').hidden = true;
}

function drawPoster() {
  const job = state.sel;
  const src = job && (job.poster || job.thumb);
  if (job && src && !video.videoWidth) {
    const img = new Image();
    img.onload = () => {
      const cw = state.w || 320;
      const ch = state.h || 240;
      if (canvas.width !== cw || canvas.height !== ch) {
        canvas.width = cw;
        canvas.height = ch;
        fitCanvas();
      }
      if (job.poster) {
        drawFramed(ctx, img, img.width, img.height, cw, ch, job);    // full frame: exact framing
      } else {
        ctx.fillStyle = '#000';
        ctx.fillRect(0, 0, cw, ch);
        const s = state.crop ? Math.max(cw / img.width, ch / img.height) : Math.min(cw / img.width, ch / img.height);
        ctx.drawImage(img, (cw - img.width * s) / 2, (ch - img.height * s) / 2, img.width * s, img.height * s);
      }
      canvas.dataset.on = '1';
      $('screenEmpty').hidden = true;
    };
    img.src = src;
  }
}

// ---------------------------------------------------------------- reframe
// Drag the preview to move the crop, scroll to zoom (1x to 4x), double-click
// to reset. Framing belongs to the clip, so every clip can be framed alone.
function redrawSel() {
  if (!state.sel) return;
  if (video.videoWidth) drawPreview();
  else drawPoster();
}

function isReframed(job) {
  const rf = job && job.rf;
  return !!rf && (Math.abs(rf.px) > 0.001 || Math.abs(rf.py) > 0.001 || rf.zoom > 1.001);
}

function updateFramingUi() {
  const job = state.sel;
  const reset = $('btnReframeReset');
  if (reset) reset.hidden = !isReframed(job);
  const bh = $('barsHint');
  if (bh) {
    if (!job || !job.w) bh.textContent = 'Letterbox bars in the source are found and cut off.';
    else if (!job.bars) bh.textContent = 'No black bars found in this clip.';
    else if (!state.bars) bh.textContent = 'Bars found in this clip are kept.';
    else {
      const cut = (job.w - job.bars.w) + (job.h - job.bars.h);
      bh.textContent = 'Removing ' + cut + ' px of bars from this clip (' + job.bars.w + 'x' + job.bars.h + ' picture).';
    }
  }
  let movable = false;
  if (job && job.w && job.status !== 'working') {
    const g = frameGeom(job, job.w, job.h, state.w, state.h);
    movable = g.roomX > 0.5 || g.roomY > 0.5;
  }
  canvas.style.cursor = !job ? '' : movable ? (reframeDrag ? 'grabbing' : 'grab') : 'zoom-in';
  canvas.title = job ? 'Drag to reframe · Scroll to zoom · Double-click to reset' : '';
}

function reframeCommit(job) {
  invalidateJob(job);           // a converted clip no longer matches its framing
  sync();
}

let reframeDrag = null;

canvas.addEventListener('pointerdown', (e) => {
  const job = state.sel;
  if (!job || !job.w || job.status === 'working' || e.button !== 0) return;
  const rf = rfOf(job);
  reframeDrag = { x: e.clientX, y: e.clientY, px: rf.px, py: rf.py, moved: false };
  canvas.setPointerCapture(e.pointerId);
  updateFramingUi();
});

canvas.addEventListener('pointermove', (e) => {
  const job = state.sel;
  if (!reframeDrag || !job) return;
  const rf = rfOf(job);
  const g = frameGeom(job, job.w, job.h, state.w, state.h);
  const k = canvas.width / Math.max(1, canvas.getBoundingClientRect().width);   // output px per CSS px
  const dx = (e.clientX - reframeDrag.x) * k / g.s;                             // in source px
  const dy = (e.clientY - reframeDrag.y) * k / g.s;
  if (Math.abs(e.clientX - reframeDrag.x) + Math.abs(e.clientY - reframeDrag.y) > 2) reframeDrag.moved = true;
  if (g.roomX > 0) rf.px = clamp(reframeDrag.px - dx / g.roomX, -1, 1);
  if (g.roomY > 0) rf.py = clamp(reframeDrag.py - dy / g.roomY, -1, 1);
  redrawSel();
});

const endDrag = () => {
  if (!reframeDrag) return;
  const moved = reframeDrag.moved;
  reframeDrag = null;
  if (moved && state.sel) reframeCommit(state.sel);
  else updateFramingUi();
};
canvas.addEventListener('pointerup', endDrag);
canvas.addEventListener('pointercancel', endDrag);

canvas.addEventListener('wheel', (e) => {
  const job = state.sel;
  if (!job || !job.w || job.status === 'working') return;
  e.preventDefault();
  const rf = rfOf(job);
  const z = clamp(rf.zoom * Math.exp(-e.deltaY * 0.0015), 1, 4);
  if (Math.abs(z - rf.zoom) < 0.0005) return;
  rf.zoom = z;
  redrawSel();
  clearTimeout(canvas._wheelT);
  canvas._wheelT = setTimeout(() => reframeCommit(job), 180);
  $('previewSpec').textContent = state.w + ' x ' + state.h + ' · ' + state.fps + ' fps · ' +
    (state.crop ? 'Crop' : 'Fit') + (z > 1.01 ? ' · ' + Math.round(z * 100) + '%' : '');
}, { passive: false });

function resetFraming() {
  const job = state.sel;
  if (!job || !isReframed(job)) return;
  job.rf = { px: 0, py: 0, zoom: 1 };
  redrawSel();
  reframeCommit(job);
}
canvas.addEventListener('dblclick', resetFraming);

// ---------------------------------------------------------------- probe
const isAvi = (name, type) => /\.avi$/i.test(name || '') || type === 'video/x-msvideo';

function progressLogger({ message }) {
  const m = /time=(\d+):(\d+):(\d+\.\d+)/.exec(message);
  if (m && state.activeJob) {
    const t = +m[1] * 3600 + +m[2] * 60 + parseFloat(m[3]);
    const dur = Math.max(0.2, state.activeJob.outT - state.activeJob.inT);
    state.activeJob.progress = Math.min(99, (t / dur) * 100);
    paintProgress(state.activeJob);
  }
}

// Chrome cannot decode AVI in a <video> element, so AVI inputs (for example
// a 320x240 clip made for the 2.8" build that now needs 160x128) are probed
// with ffmpeg: length, frame size, and one poster frame.
async function probeAvi(file) {
  try {
    for (let i = 0; i < 80 && state.engine !== 'ready'; i++) await new Promise((r) => setTimeout(r, 250));
    if (!state.ffmpeg || file.size > 120 * 1024 * 1024) return { duration: 0, w: 0, h: 0, thumb: null };
    const ff = state.ffmpeg;
    const tag = Math.random().toString(36).slice(2);
    const inName = 'probe_' + tag + '.avi';
    const outName = 'probe_' + tag + '.jpg';
    const logs = [];
    ff.setLogger(({ message }) => { logs.push(message); });
    ff.FS('writeFile', inName, new Uint8Array(await file.arrayBuffer()));
    try {
      await ff.run('-i', inName, '-frames:v', '1', '-vf', 'scale=160:-1', '-q:v', '5', '-y', outName);
    } catch (e) {}
    let thumb = null;
    let aviPoster = null;
    try {
      const img = ff.FS('readFile', outName);
      const url = URL.createObjectURL(new Blob([img.buffer], { type: 'image/jpeg' }));
      thumb = await new Promise((res) => {
        const im = new Image();
        im.onload = () => {
          try {
            const pc = document.createElement('canvas');
            pc.width = im.width; pc.height = im.height;
            pc.getContext('2d').drawImage(im, 0, 0);
            aviPoster = pc.toDataURL('image/jpeg', 0.85);
          } catch (e) {}
          const c = document.createElement('canvas');
          c.width = 112; c.height = 78;
          const g = c.getContext('2d');
          const s = Math.max(112 / im.width, 78 / im.height);
          g.drawImage(im, (112 - im.width * s) / 2, (78 - im.height * s) / 2, im.width * s, im.height * s);
          res(c.toDataURL('image/jpeg', 0.74));
        };
        im.onerror = () => res(null);
        im.src = url;
      });
      URL.revokeObjectURL(url);
      ff.FS('unlink', outName);
    } catch (e) {}
    try { ff.FS('unlink', inName); } catch (e) {}
    ff.setLogger(progressLogger);
    const text = logs.join('\n');
    const dm = /Duration:\s*(\d+):(\d+):(\d+(?:\.\d+)?)/.exec(text);
    const duration = dm ? (+dm[1]) * 3600 + (+dm[2]) * 60 + parseFloat(dm[3]) : 0;
    const vm = /Video:.*?(\d{2,4})x(\d{2,4})/.exec(text);
    return { duration, w: vm ? +vm[1] : 0, h: vm ? +vm[2] : 0, thumb, poster: aviPoster };
  } catch (e) {
    try { if (state.ffmpeg) state.ffmpeg.setLogger(progressLogger); } catch (e2) {}
    return { duration: 0, w: 0, h: 0, thumb: null };
  }
}

function probe(file) {
  if (isAvi(file.name, file.type)) return probeAvi(file);
  return new Promise((resolve) => {
    const v = document.createElement('video');
    v.preload = 'metadata';
    v.muted = true;
    let done = false;
    let url = null;
    const finish = (d) => {
      if (done) return;
      done = true;
      if (url) setTimeout(() => URL.revokeObjectURL(url), 1000);
      resolve(d);
    };

    const seekTo = async (t) => {
      v.currentTime = t;
      await Promise.race([
        new Promise((r) => { v.onseeked = r; }),
        new Promise((r) => setTimeout(r, 800)),
      ]);
    };

    v.onloadedmetadata = async () => {
      const duration = v.duration || 0;
      const w = v.videoWidth || 0;
      const h = v.videoHeight || 0;
      let thumb = null;
      let poster = null;
      let bars = null;
      try {
        // 1) bars: five frames spread over the clip (not the first second,
        //    which is often a title card or black)
        if (duration > 0 && w && h) {
          const samples = [];
          for (const f of [0.12, 0.3, 0.5, 0.7, 0.88]) {
            if (done) break;
            await seekTo(Math.min(duration - 0.05, Math.max(0, duration * f)));
            samples.push(analyseFrame(v));
          }
          bars = barsFromSamples(samples, w, h);
        }

        // 2) poster (full frame, for exact preview framing) + list thumbnail
        await seekTo(Math.min(1, duration / 2));
        const pw = Math.min(480, v.videoWidth);
        const ph = Math.round(pw * v.videoHeight / v.videoWidth);
        const pc = document.createElement('canvas');
        pc.width = pw; pc.height = ph;
        pc.getContext('2d').drawImage(v, 0, 0, pw, ph);
        poster = pc.toDataURL('image/jpeg', 0.82);

        const c = document.createElement('canvas');
        c.width = 112; c.height = 78;
        const A = bars || { x: 0, y: 0, w: v.videoWidth, h: v.videoHeight };
        const s = Math.max(112 / A.w, 78 / A.h);
        c.getContext('2d').drawImage(v, A.x, A.y, A.w, A.h,
          (112 - A.w * s) / 2, (78 - A.h * s) / 2, A.w * s, A.h * s);
        thumb = c.toDataURL('image/jpeg', 0.74);
      } catch (e) {}
      finish({ duration, w, h, thumb, poster, bars });
    };
    v.onerror = () => finish({ duration: 0, w: 0, h: 0, thumb: null });
    url = URL.createObjectURL(file);
    v.src = url;
    setTimeout(() => finish({ duration: v.duration || 0, w: v.videoWidth || 0, h: v.videoHeight || 0, thumb: null }), 9000);
  });
}

// ---------------------------------------------------------------- jobs
// Direct conversion needs the whole source in the wasm heap + MEMFS. Above
// this, the clip is played through the browser decoder and captured at
// 320x240 for exactly the trimmed range, then encoded — no 15 GB allocation.
const MAX_SRC_BYTES = 700 * 1024 * 1024;

async function addFiles(list) {
  const files = Array.from(list || []).filter((f) => f.size > 0);
  const videos = files.filter((f) =>
    /\.(mkv|mp4|mov|avi|webm|m4v|ts|mpg|mpeg|ogv)$/i.test(f.name) || /^video\//.test(f.type));
  const use = videos.length ? videos : files;
  if (!use.length) {
    setStatus('Those files are not videos', 'err');
    return;
  }

  const tooBigCount = use.filter((f) => f.size > MAX_SRC_BYTES).length;

  for (const file of use) {
    const big = file.size > MAX_SRC_BYTES;
    const job = {
      id: Math.random().toString(36).slice(2),
      file,
      url: URL.createObjectURL(file),
      name: file.name,
      avi: isAvi(file.name, file.type),
      outName: aviName(file.name),
      size: file.size,
      duration: 0, w: 0, h: 0, thumb: null,
      inT: 0, outT: 0,
      status: 'queued',
      mode: big ? 'capture' : 'direct',
      progress: 0, out: 0, frameKb: 0,
      error: '',
    };
    state.jobs.push(job);
    renderRow(job);

    const meta = await probe(file);
    job.duration = meta.duration;
    job.w = meta.w;
    job.h = meta.h;
    job.thumb = meta.thumb;
    job.poster = meta.poster || null;
    job.bars = meta.bars || null;
    if (job.bars) devLog(job.name + ': black bars found, picture area ' + job.bars.w + 'x' + job.bars.h, '');
    if (!job.outT) job.outT = meta.duration;
    job.out = estimate(job);
    renderRow(job);
    if (!state.sel) select(job);
  }

  sync();
  setStatus(
    tooBigCount
      ? tooBigCount + ' clip(s) over 700 MB — will be captured in real time'
      : use.length + ' video(s) added',
    ''
  );
}

function estimate(job) {
  const dur = Math.max(0, (job.outT || job.duration) - job.inT);
  if (!dur) return 0;
  return dur * state.fps * kbFor(state.q) * 1024 + (state.audio ? dur * 22050 * 2 : 0);
}

// A setting change makes every finished clip stale: keep the queue honest
// instead of zipping a file that no longer matches the controls.
function invalidateJob(job) {
  if (job.status !== 'done') return;
  job.status = 'queued';
  job.blob = null;
  job.progress = 0;
  job.frameKb = 0;
  job.out = estimate(job);
  renderRow(job);
}

function invalidateAll() {
  state.jobs.forEach(invalidateJob);
}

function select(job) {
  if (state.sel === job) return;
  state.sel = job;
  video.pause();
  if (job.avi) {
    // AVI cannot be played by the browser; show the ffmpeg poster instead.
    video.removeAttribute('src');
    try { video.load(); } catch (e) {}
    $('btnPlay').disabled = true;
  } else {
    video.src = job.url;
    video.load();
    $('btnPlay').disabled = false;
  }
  $('screenEmpty').hidden = true;
  canvas.dataset.on = '';
  drawPoster();
  renderAllRows();
  sync();
  setStatus('Loaded ' + job.name);
}

// ---------------------------------------------------------------- rows
function renderRow(job) {
  if (!job.el) {
    const el = document.createElement('div');
    el.className = 'row enter';
    el.innerHTML =
      '<div class="thumb-wrap"><div class="thumb"></div><span class="thumb-dur"></span></div>' +
      '<div class="row-main">' +
        '<input class="row-name" spellcheck="false" autocomplete="off" aria-label="Clip file name">' +
        '<div class="row-meta"></div>' +
        '<div class="meter"><i></i></div>' +
      '</div>' +
      '<div class="row-state"></div>' +
      '<button class="row-dl" title="Download AVI" aria-label="Download this AVI" hidden><svg viewBox="0 0 24 24"><path d="M12 4v10m0 0l-4-4m4 4l4-4"/><path d="M5 19h14"/></svg></button>' +
      '<button class="row-x" title="Remove" aria-label="Remove this clip"><svg viewBox="0 0 24 24"><path d="M6 6l12 12M18 6L6 18"/></svg></button>';

    job.el = el;
    job.thumbEl = el.querySelector('.thumb');
    job.durEl = el.querySelector('.thumb-dur');
    job.nameEl = el.querySelector('.row-name');
    job.metaEl = el.querySelector('.row-meta');
    job.fillEl = el.querySelector('.meter i');
    job.stateEl = el.querySelector('.row-state');
    job.dlEl = el.querySelector('.row-dl');

    el.addEventListener('click', (e) => {
      if (e.target.closest('.row-x') || e.target.closest('.row-dl') || e.target === job.nameEl) return;
      select(job);
    });
    el.querySelector('.row-dl').addEventListener('click', (e) => {
      e.stopPropagation();
      downloadJob(job);
    });
    job.nameEl.addEventListener('focus', () => select(job));
    job.nameEl.addEventListener('input', () => {
      job.outName = job.nameEl.value;
    });
    job.nameEl.addEventListener('change', () => {
      job.outName = aviName(job.nameEl.value);
      job.nameEl.value = job.outName;
      sync();
    });
    el.querySelector('.row-x').addEventListener('click', (e) => {
      e.stopPropagation();
      removeJob(job);
    });
    $('rows').append(el);
  }

  if (job.thumb && job._thumbSrc !== job.thumb) {
    job._thumbSrc = job.thumb;
    job.thumbEl.innerHTML = '<img alt="">';
    job.thumbEl.querySelector('img').src = job.thumb;
  } else if (!job.thumb && !job.thumbEl.innerHTML.trim()) {
    job.thumbEl.innerHTML = '<svg viewBox="0 0 24 24"><path d="M8 5v14l11-7z"/></svg>';
  }

  if (document.activeElement !== job.nameEl) job.nameEl.value = job.outName;

  const dur = Math.max(0, (job.outT || job.duration) - job.inT);
  if (job.durEl) job.durEl.textContent = job.duration ? fmtTime(job.duration) : '';
  const frame = job.frameKb ? ' · ' + job.frameKb.toFixed(1) + ' KB/frame' : '';
  let extra = '';
  if (job.mode === 'capture' && (job.status === 'queued' || job.status === 'working')) {
    extra = ' · <span class="row-cap">real-time capture</span>';
  } else if (job.status === 'error' && job.error) {
    extra = ' · <span class="row-err">' + esc(job.error) + '</span>';
  }
  job.metaEl.innerHTML =
    fmtTime(dur) + ' of ' + fmtTime(job.duration) + ' · ' +
    (job.w ? job.w + '×' + job.h : 'reading') + ' · ' +
    fmtBytes(job.size) + ' → <b>~' + fmtBytes(job.out) + '</b>' + frame + extra;

  const label = job.status === 'done' ? 'ready'
    : job.status === 'working' ? Math.round(job.progress) + '%'
    : job.status === 'error' ? 'failed'
    : job.mode === 'capture' ? 'capture' : 'queued';
  job.stateEl.textContent = label;
  job.stateEl.className = 'row-state' +
    (job.status === 'done' ? ' ok' : job.status === 'error' ? ' err'
      : job.status === 'working' ? ' run' : job.mode === 'capture' ? ' cap' : '');
  job.stateEl.title = job.error || (job.status === 'done' ? fmtBytes(job.blob ? job.blob.size : job.out) : '');
  job.fillEl.style.width = job.progress + '%';
  job.fillEl.style.opacity = job.status === 'working' ? '1' : '0';
  job.fillEl.style.background = job.status === 'error' ? 'var(--bad)' : '';
  if (job.dlEl) job.dlEl.hidden = job.status !== 'done';
  job.el.classList.toggle('sel', job === state.sel);
}

function downloadJob(job) {
  if (!job || !job.blob) return;
  const name = aviName(job.outName);
  triggerDownload(job.blob, name);
  setStatus('Saved ' + name + ' · ' + fmtBytes(job.blob.size));
}

function renderAllRows() {
  state.jobs.forEach(renderRow);
}

function removeJob(job) {
  if (job.status === 'working') return;
  video.pause();
  URL.revokeObjectURL(job.url);
  job.el && job.el.remove();
  state.jobs = state.jobs.filter((j) => j !== job);

  if (state.sel === job) {
    state.sel = null;
    video.removeAttribute('src');
    video.load();
    canvas.dataset.on = '';
    $('btnPlay').disabled = true;
    $('screenEmpty').hidden = state.jobs.length > 0;
    if (state.jobs.length) select(state.jobs[0]);
  }
  sync();
}

function sync() {
  const count = state.jobs.length;
  document.body.classList.toggle('has-clips', count > 0);
  document.body.classList.toggle('has-sel', !!state.sel);
  $('screenEmpty').hidden = count > 0;
  $('queueCount').textContent = count ? count + (count === 1 ? ' file' : ' files') : 'empty';

  const total = state.jobs.reduce((a, j) => a + (j.out || 0), 0);
  const job = state.sel;
  const pending = state.jobs.filter((j) => j.status === 'queued' || j.status === 'error');
  const done = state.jobs.filter((j) => j.status === 'done');

  $('rows').hidden = count === 0;
  $('qfoot').hidden = count === 0;
  $('btnClear').hidden = count === 0;

  const engineOff = state.engine !== 'ready';
  const slow = pending.some((j) => j.mode === 'capture');
  const allDone = count > 0 && !pending.length && !state.busy && !engineOff;
  $('btnConvert').hidden = allDone;
  $('btnConvert').disabled = state.busy || !pending.length || engineOff;
  $('btnStop').hidden = !state.busy;
  $('btnStop').disabled = state.cancel;
  $('convertLabel').textContent = state.busy
    ? 'Working…'
    : !count ? 'Add videos to start'
    : engineOff ? 'Loading converter…'
    : pending.length ? 'Convert ' + pending.length + (pending.length === 1 ? ' file' : ' files') + (slow ? ' (slow)' : '')
    : 'All converted';
  $('btnConvert').title = slow ? 'Clips over 700 MB are captured in real time for the trimmed range' : '';

  const multi = done.length > 1;
  $('btnZip').hidden = !multi;
  $('btnZip').disabled = state.zipping || !multi;
  $('btnSaveOne').hidden = done.length !== 1;
  const zf = document.querySelector('.zipfield');
  if (zf) zf.hidden = !multi;
  if (document.activeElement !== $('zipName') && !$('zipName').value) $('zipName').value = 'mxplayer';

  $('btnSend').hidden = !done.length;
  $('btnSend').disabled = !link.open || !state.fwOk || state.uploading || !done.length || state.noCard;
  $('btnSend').title = !link.open ? 'Connect the device first'
    : !state.fwOk ? 'Flash firmware 1.2.1 first (it verifies uploads)'
    : state.noCard ? 'Insert an SD card in the board first'
    : 'Upload the finished clips to the card';

  const doneBytes = done.reduce((a, j) => a + j.blob.size, 0);
  $('qfootTotal').textContent = done.length
    ? done.length + (done.length === 1 ? ' clip ready · ' : ' clips ready · ') + fmtBytes(doneBytes)
    : fmtBytes(total) + ' planned';

  const estKb = kbFor(state.q);
  const capKb = frameBudgetKb();
  const kb = job && job.frameKb ? job.frameKb : estKb;
  $('budgetNow').textContent = (job && job.frameKb ? kb.toFixed(1) : kb) + ' KB';
  if ($('budgetCap')) $('budgetCap').textContent = '/ ' + capKb + ' KB';
  $('budgetFill').style.width = Math.min(100, (kb / capKb) * 100).toFixed(0) + '%';
  $('budgetFill').style.background = kb > capKb ? 'var(--bad)' : '';
  const perMin = state.fps * kb * 1024 * 60 + (state.audio ? 22050 * 2 * 60 : 0);
  $('perMin').textContent = fmtBytes(perMin) + ' / min';
  $('budgetNote').textContent = state.fps + ' fps' + (kb > capKb ? ' · over budget' : '');
  $('budgetNote').classList.toggle('over', kb > capKb);
  $('gainOut').textContent = (state.gain > 0 ? '+' : '') + state.gain + ' dB';
  syncGainSlider();
  if ($('profileBadge')) $('profileBadge').textContent = state.w + 'x' + state.h;
  updateFirmwareRows();
  updateMatchBoardHint();
  fitCanvas();

  if (job) {
    $('timeTotal').textContent = fmtTime(job.outT || job.duration);
    $('timeNow').textContent = fmtTime(video.currentTime || 0);
    updateTrimUI();
  } else {
    $('timeTotal').textContent = '0:00';
    $('timeNow').textContent = '0:00';
    $('trimChip').hidden = true;
  }
  const left = job ? Math.max(0, (job.outT || job.duration) - (video.currentTime || 0)) : 0;
  $('timeLeft').textContent = '-' + fmtTime(left);

  const rangeEnd = job ? (job.outT || job.duration) : 0;
  $('previewTitle').textContent = job ? job.outName : 'Preview';
  const zoom = job && job.rf ? job.rf.zoom : 1;
  $('previewSpec').textContent = state.w + ' x ' + state.h + ' · ' + state.fps + ' fps · ' + (state.crop ? 'Crop' : 'Fit') +
    (zoom > 1.01 ? ' · ' + Math.round(zoom * 100) + '%' : '');
  if ($('cropHint')) {
    $('cropHint').textContent = state.crop
      ? 'Fills the screen. Drag the preview to reframe, scroll to zoom.'
      : 'Shows the whole frame. Scroll the preview to zoom in.';
  }
  updateFramingUi();

  if (job && job.duration) {
    if (document.activeElement !== $('trimIn')) $('trimIn').value = fmtTime(job.inT);
    if (document.activeElement !== $('trimOut')) $('trimOut').value = fmtTime(rangeEnd);
    const len = Math.max(0, rangeEnd - job.inT);
    $('trimLen').textContent = fmtTime(len) + ' · ~' + Math.max(1, Math.round(len * state.fps)) + ' frames';
  } else {
    $('trimIn').value = '';
    $('trimOut').value = '';
    $('trimLen').textContent = '—';
  }

  const totalDur = state.jobs.reduce((a, j) => a + Math.max(0, (j.outT || j.duration) - j.inT), 0);
  const totalFrames = state.jobs.reduce((a, j) => a + Math.round(Math.max(0, (j.outT || j.duration) - j.inT) * state.fps), 0);
  const totalSrc = state.jobs.reduce((a, j) => a + j.size, 0);
  $('statClips').textContent = count + (count === 1 ? ' clip' : ' clips');
  $('statDur').textContent = fmtTime(totalDur);
  $('statFrames').textContent = totalFrames.toLocaleString();
  $('statSrc').textContent = fmtBytes(totalSrc);
  $('statSize').textContent = fmtBytes(total);

  if (!state.busy) $('statusRight').textContent = count ? fmtBytes(total) + ' output' : 'MX Player 1.3.0';
}

// ---------------------------------------------------------------- trim
function updateTrimUI() {
  const job = state.sel;
  if (!job || !job.duration) {
    $('tlRange').style.width = '0%';
    $('hIn').hidden = true;
    $('hOut').hidden = true;
    return;
  }
  $('hIn').hidden = false;
  $('hOut').hidden = false;

  const pctIn = (job.inT / job.duration) * 100;
  const pctOut = (job.outT / job.duration) * 100;
  $('hIn').style.left = pctIn + '%';
  $('hOut').style.left = pctOut + '%';
  $('tlRange').style.left = pctIn + '%';
  $('tlRange').style.width = Math.max(0, pctOut - pctIn) + '%';

  $('tlPlay').style.left = ((video.currentTime || 0) / job.duration) * 100 + '%';

  const trimmed = job.inT > 0.05 || job.outT < job.duration - 0.05;
  $('trimChip').hidden = !trimmed;
  if (trimmed) $('trimText').textContent = fmtTime(job.inT) + ' – ' + fmtTime(job.outT);
}

function timeFromEvent(e) {
  const r = $('timeline').getBoundingClientRect();
  const p = clamp((e.clientX - r.left) / r.width, 0, 1);
  return p * (state.sel ? state.sel.duration : 0);
}

$('timeline').addEventListener('pointerdown', (e) => {
  const job = state.sel;
  if (!job || !job.duration) return;
  const onIn = e.target === $('hIn');
  const onOut = e.target === $('hOut');
  state.dragging = onIn ? 'in' : onOut ? 'out' : 'seek';
  $('timeline').setPointerCapture(e.pointerId);

  const t = timeFromEvent(e);
  if (onIn) job.inT = clamp(t, 0, job.outT - 0.2);
  else if (onOut) job.outT = clamp(t, job.inT + 0.2, job.duration);
  else video.currentTime = clamp(t, job.inT, job.outT);

  if (onIn || onOut) {
    invalidateJob(job);
    job.out = estimate(job);
    renderRow(job);
    sync();
  }
  updateTrimUI();
  drawPreview();
});

$('timeline').addEventListener('pointermove', (e) => {
  if (!state.dragging || !state.sel) return;
  const job = state.sel;
  const t = timeFromEvent(e);

  if (state.dragging === 'in') job.inT = clamp(t, 0, job.outT - 0.2);
  else if (state.dragging === 'out') job.outT = clamp(t, job.inT + 0.2, job.duration);
  else video.currentTime = clamp(t, job.inT, job.outT);

  if (state.dragging !== 'seek') invalidateJob(job);
  job.out = estimate(job);
  renderRow(job);
  sync();
  updateTrimUI();
});

$('timeline').addEventListener('pointerup', () => { state.dragging = null; });
$('timeline').addEventListener('pointercancel', () => { state.dragging = null; });

$('btnTrimReset').addEventListener('click', (e) => {
  e.stopPropagation();
  const job = state.sel;
  if (!job) return;
  job.inT = 0;
  job.outT = job.duration;
  job.out = estimate(job);
  renderRow(job);
  sync();
});

function commitTrim(which) {
  const job = state.sel;
  if (!job || !job.duration) return;
  const t = parseTime(which === 'in' ? $('trimIn').value : $('trimOut').value);
  if (!isFinite(t)) { sync(); return; }
  if (which === 'in') job.inT = clamp(t, 0, job.outT - 0.2);
  else job.outT = clamp(t, job.inT + 0.2, job.duration);
  const wasDone = job.status === 'done';
  invalidateJob(job);
  job.out = estimate(job);
  renderRow(job);
  sync();
  if (wasDone) setStatus('Trim changed — convert again');
  updateTrimUI();
}

['trimIn', 'trimOut'].forEach((id) => {
  $(id).addEventListener('change', () => commitTrim(id === 'trimIn' ? 'in' : 'out'));
  $(id).addEventListener('keydown', (e) => { if (e.key === 'Enter') e.target.blur(); });
});

// ---------------------------------------------------------------- playback
const SPK_ON =
  '<svg viewBox="0 0 24 24"><path d="M4 9.5h3.2L12 5.5v13L7.2 14.5H4z"/>' +
  '<path d="M15.5 8.5a5 5 0 0 1 0 7M18 6a8.5 8.5 0 0 1 0 12" style="fill:none;stroke:currentColor;stroke-width:1.8;stroke-linecap:round"/></svg>';
const SPK_OFF =
  '<svg viewBox="0 0 24 24"><path d="M4 9.5h3.2L12 5.5v13L7.2 14.5H4z"/>' +
  '<path d="M16 9.5l5 5M21 9.5l-5 5" style="fill:none;stroke:currentColor;stroke-width:1.8;stroke-linecap:round"/></svg>';

function paintMute() {
  const on = !video.muted;
  $('btnMute').innerHTML = on ? SPK_ON : SPK_OFF;
  $('btnMute').title = on ? 'Mute preview' : 'Unmute preview';
  $('btnMute').classList.toggle('off', !on);
}

$('btnMute').addEventListener('click', () => {
  video.muted = !video.muted;
  paintMute();
  setStatus(video.muted ? 'Preview muted' : 'Preview sound on');
});
paintMute();

$('btnPlay').addEventListener('click', () => {
  if (!state.sel || state.sel.avi) return;
  if (video.paused) {
    if (video.currentTime < state.sel.inT || video.currentTime >= state.sel.outT) video.currentTime = state.sel.inT;
    video.play().catch(() => {});
  } else {
    video.pause();
  }
});

video.addEventListener('play', () => {
  $('playIcon').innerHTML = '<path d="M8 5h3v14H8zM13 5h3v14h-3z"/>';
  loop();
});
video.addEventListener('pause', () => {
  $('playIcon').innerHTML = '<path d="M8 5v14l11-7z"/>';
});
video.addEventListener('timeupdate', () => {
  const job = state.sel;
  if (!job) return;
  if (!video.paused && video.currentTime >= job.outT) video.currentTime = job.inT;
  $('timeNow').textContent = fmtTime(video.currentTime);
  $('timeLeft').textContent = '-' + fmtTime(Math.max(0, (job.outT || job.duration) - video.currentTime));
  updateTrimUI();
});
video.addEventListener('seeked', () => { drawPreview(); updateTrimUI(); });
video.addEventListener('loadeddata', () => { drawPreview(); updateTrimUI(); });

function loop() {
  if (video.paused) return;
  drawPreview();
  requestAnimationFrame(loop);
}

// ---------------------------------------------------------------- ffmpeg
async function ensureFFmpeg() {
  if (state.ffmpeg) return;
  const core = new URL('vendor/core/ffmpeg-core.js', location.href).href;
  const wasm = new URL('vendor/core/ffmpeg-core.wasm', location.href).href;

  state.ffmpeg = FFmpeg.createFFmpeg({ log: true, corePath: core, wasmPath: wasm });

  state.ffmpeg.setLogger(progressLogger);

  await state.ffmpeg.load();
}

function argsFor(job, inName, outNameFs, alreadyTrimmed = false) {
  const dur = Math.max(0.2, job.outT - job.inT);
  const src = alreadyTrimmed
    ? ['-i', inName, '-t', dur.toFixed(3), '-map', '0:v:0']
    : ['-ss', job.inT.toFixed(3), '-i', inName, '-t', dur.toFixed(3), '-map', '0:v:0'];
  const a = src.slice();
  if (state.audio) a.push('-map', '0:a:0?');

  a.push('-vf', vfFor(job));
  a.push('-c:v', 'mjpeg', '-q:v', String(state.q), '-r', String(state.fps), '-pix_fmt', 'yuvj420p');

  if (state.audio) {
    a.push('-c:a', 'pcm_s16le', '-ar', '22050', '-ac', '1');
    if (state.gain !== 0) a.push('-af', 'volume=' + Math.pow(10, state.gain / 20).toFixed(3));
  } else {
    a.push('-an');
  }
  a.push('-y', outNameFs);
  return a;
}

// A copyable command for clips too large for the browser. Names and settings
// match the queue row, so the result is interchangeable with a browser clip.
function ffmpegCmd(job) {
  const dur = Math.max(0.2, (job.outT || job.duration) - job.inT);
  const parts = [
    'ffmpeg',
    '-ss ' + job.inT.toFixed(2),
    '-i "' + job.name + '"',
    '-t ' + dur.toFixed(2),
    '-map 0:v:0',
    state.audio ? '-map 0:a:0?' : '',
  ];
  parts.push('-vf "' + vfFor(job) + '"');
  parts.push('-c:v mjpeg -q:v ' + state.q + ' -r ' + state.fps + ' -pix_fmt yuvj420p');
  if (state.audio) {
    parts.push('-c:a pcm_s16le -ar 22050 -ac 1');
    if (state.gain !== 0) parts.push('-af volume=' + Math.pow(10, state.gain / 20).toFixed(3));
  } else {
    parts.push('-an');
  }
  parts.push('-y "' + aviName(job.outName) + '"');
  return parts.filter(Boolean).join(' ');
}

function paintProgress(job) {
  job.fillEl && (job.fillEl.style.width = job.progress + '%');
  if (job.stateEl) job.stateEl.textContent = Math.round(job.progress) + '%';

  if (state.activeJob === job) {
    $('screenProgress').hidden = false;
    $('screenProgressFill').style.width = job.progress + '%';
    $('screenProgressPct').textContent = Math.round(job.progress) + '%';

    const done = state.jobs.filter((j) => j.status === 'done').length;
    const p = ((done + job.progress / 100) / Math.max(1, state.jobs.length)) * 100;
    $('overallFill').style.width = p + '%';
    $('overallPct').textContent = Math.round(p) + '%';
    $('overallText').textContent = job.capturing
      ? 'Capturing ' + fmtTime(job.capNow || 0) + ' / ' + fmtTime(job.capDur || 0)
      : 'Converting ' + (done + 1) + ' of ' + state.jobs.length;
  }
}

// ---------------------------------------------------------------- capture
// Large sources are decoded by the browser itself and recorded at the final
// size for exactly the trimmed range. Peak memory is the few-MB webm, not
// the 15 GB source, so the trim works where a direct ffmpeg.wasm run cannot.
let capAudio = null;

function ensureCaptureAudio() {
  try {
    if (!capAudio) {
      const AC = window.AudioContext || window.webkitAudioContext;
      if (!AC) return false;
      capAudio = new AC();
    }
    if (capAudio.state === 'suspended') capAudio.resume().catch(() => {});
    return true;
  } catch (e) {
    return false;
  }
}

async function captureClip(job) {
  if (typeof MediaRecorder === 'undefined') throw new Error('this browser cannot record video');
  const dur = Math.max(0.2, (job.outT || job.duration) - job.inT);

  const v = document.createElement('video');
  v.src = job.url;
  v.playsInline = true;
  v.preload = 'auto';
  // Put the capture element on-screen at a real size: Chrome can skip
  // decoding for a tiny/offscreen video, which produced all-black captures.
  v.style.cssText = 'position:absolute;inset:0;width:100%;height:100%;opacity:0.01;pointer-events:none;z-index:1;object-fit:contain';
  $('screen').append(v);

  let stream = null;
  let srcNode = null;
  let rec = null;

  try {
    await new Promise((resolve, reject) => {
      let done = false;
      const ok = () => { if (!done && v.videoWidth > 0) { done = true; resolve(); } };
      v.onloadedmetadata = ok;
      v.onloadeddata = ok;
      v.oncanplay = ok;
      v.onerror = () => { if (!done) { done = true; reject(new Error('this browser cannot decode the clip')); } };
      setTimeout(() => { if (!done) { done = true; reject(new Error('the clip did not load in time')); } }, 20000);
    });

    if (job.inT > 0.02) {
      v.currentTime = job.inT;
      await Promise.race([
        new Promise((r) => { v.onseeked = r; }),
        new Promise((r) => setTimeout(r, 5000)),
      ]);
    }

    // wait until the decoder presents a frame before recording starts
    await new Promise((resolve) => {
      let done = false;
      const finish = () => { if (!done) { done = true; resolve(); } };
      if (v.requestVideoFrameCallback) {
        v.requestVideoFrameCallback(finish);
        setTimeout(finish, 1500);
      } else {
        setTimeout(finish, 250);
      }
    });

    const cw = state.w || 320;
    const ch = state.h || 240;
    const canvas = document.createElement('canvas');
    canvas.width = cw;
    canvas.height = ch;
    const ctx2 = canvas.getContext('2d');

    const draw = () => {
      if (!v.videoWidth || !v.videoHeight) return;
      drawFramed(ctx2, v, v.videoWidth, v.videoHeight, cw, ch, job);
    };
    const isBlank = () => {
      try {
        const d = ctx2.getImageData(0, 0, cw, ch).data;
        for (let i = 0; i < d.length; i += 4 * 61) {
          if (d[i] + d[i + 1] + d[i + 2] > 30) return false;
        }
      } catch (e) { return false; }
      return true;
    };
    draw();

    if (!canvas.captureStream) throw new Error('this browser cannot capture a canvas');
    stream = canvas.captureStream(0);
    const vt = stream.getVideoTracks()[0];
    if (vt && vt.requestFrame) vt.requestFrame();

    let dest = null;
    if (state.audio && ensureCaptureAudio()) {
      try {
        srcNode = capAudio.createMediaElementSource(v);
        dest = capAudio.createMediaStreamDestination();
        srcNode.connect(dest);
        dest.stream.getAudioTracks().forEach((t) => stream.addTrack(t));
      } catch (e) {
        srcNode = null;
        dest = null;
      }
    }
    if (!dest) v.muted = true;

    const mime = ['video/webm;codecs=vp9,opus', 'video/webm;codecs=vp8,opus', 'video/webm']
      .find((m) => MediaRecorder.isTypeSupported(m));
    rec = new MediaRecorder(stream, mime ? { mimeType: mime, videoBitsPerSecond: 2500000 } : undefined);
    const chunks = [];
    rec.ondataavailable = (e) => { if (e.data && e.data.size) chunks.push(e.data); };
    const finished = new Promise((resolve, reject) => {
      rec.onstop = () => resolve(new Blob(chunks, { type: 'video/webm' }));
      rec.onerror = (e) => reject((e && e.error) || new Error('recording failed'));
    });

    job.capturing = true;
    job.capDur = dur;
    job.capNow = 0;
    rec.start(250);

    try {
      await v.play();
    } catch (e) {
      v.muted = true;
      try { await v.play(); } catch (e2) { throw new Error('browser blocked playback - click Convert again'); }
    }

    const step = 1000 / Math.max(1, state.fps);
    const started = performance.now();
    let drawn = 0;
    let samples = 0;
    let blanks = 0;

    await new Promise((resolve) => {
      let last = 0;
      const tick = (now) => {
        if (state.cancel) return resolve();
        if (v.paused || v.ended || v.currentTime >= job.outT - 0.01) return resolve();
        if (now - last >= step) {
          draw();
          if (vt.requestFrame) vt.requestFrame();
          last = now;
          drawn++;
          if (drawn % 15 === 0) {
            samples++;
            if (isBlank()) blanks++;
          }
        }
        job.progress = Math.min(99, ((v.currentTime - job.inT) / dur) * 100);
        job.capNow = Math.max(0, v.currentTime - job.inT);
        paintProgress(job);
        if (performance.now() - started > dur * 1200 + 20000) return resolve();
        requestAnimationFrame(tick);
      };
      requestAnimationFrame(tick);
    });

    try { v.pause(); } catch (e) {}
    rec.stop();
    const blob = await finished;
    job.capturing = false;

    if (state.cancel) throw STOPPED;
    if (samples >= 3 && blanks === samples) {
      throw new Error('capture came out blank - use Copy ffmpeg command for this clip');
    }
    if (!blob.size) throw new Error('capture produced no data');
    return blob;
  } finally {
    job.capturing = false;
    try { if (rec && rec.state !== 'inactive') rec.stop(); } catch (e) {}
    try { if (stream) stream.getTracks().forEach((t) => t.stop()); } catch (e) {}
    try { srcNode && srcNode.disconnect(); } catch (e) {}
    try { v.pause(); } catch (e) {}
    try { v.removeAttribute('src'); v.load(); } catch (e) {}
    try { v.remove(); } catch (e) {}
  }
}

// Read a few MJPEG frames back out of the finished AVI. A black capture used
// to look like a successful conversion (audio, no picture); refuse to hand
// that to the user, and use the first good frame as the row thumbnail.
async function checkOutput(blob) {
  const buf = new Uint8Array(await blob.arrayBuffer());
  let movi = -1;
  for (let i = 0; i + 4 <= buf.length; i++) {
    if (buf[i] === 0x6d && buf[i + 1] === 0x6f && buf[i + 2] === 0x76 && buf[i + 3] === 0x69) { movi = i; break; }
  }
  if (movi < 0) return { ok: false, thumb: null };

  const u32 = (p) => (buf[p] | (buf[p + 1] << 8) | (buf[p + 2] << 16) | (buf[p + 3] << 24)) >>> 0;
  const frames = [];
  let pos = movi + 4;
  let guard = 20000;
  while (pos + 8 <= buf.length && guard-- > 0) {
    const id = String.fromCharCode(buf[pos], buf[pos + 1], buf[pos + 2], buf[pos + 3]);
    const sz = u32(pos + 4);
    if ((id === '00dc' || id === '00db') && sz > 512 && buf[pos + 8] === 0xff && buf[pos + 9] === 0xd8) {
      frames.push({ at: pos + 8, size: sz });
    } else if (id === 'idx1') break;
    if (sz > 32 * 1024 * 1024) break;
    pos += 8 + sz + (sz & 1);
  }
  if (!frames.length) return { ok: false, thumb: null };

  const decode = async (f) => {
    const bytes = buf.slice(f.at, f.at + f.size);
    const b = new Blob([bytes], { type: 'image/jpeg' });
    if (window.createImageBitmap) return await createImageBitmap(b);
    return await new Promise((res, rej) => {
      const img = new Image();
      img.onload = () => res(img);
      img.onerror = rej;
      img.src = URL.createObjectURL(b);
    });
  };

  const want = Math.min(8, frames.length);
  for (let k = 0; k < want; k++) {
    const f = frames[Math.min(frames.length - 1, Math.floor((k * frames.length) / want))];
    let bmp = null;
    try {
      bmp = await decode(f);
      const c = document.createElement('canvas');
      c.width = 32;
      c.height = 24;
      const g = c.getContext('2d');
      g.drawImage(bmp, 0, 0, 32, 24);
      const d = g.getImageData(0, 0, 32, 24).data;
      let lit = 0;
      for (let i = 0; i < d.length; i += 4) if (d[i] + d[i + 1] + d[i + 2] > 24) lit++;
      if (lit >= 8) {
        const th = document.createElement('canvas');
        th.width = 112;
        th.height = 78;
        const tg = th.getContext('2d');
        tg.fillStyle = '#000';
        tg.fillRect(0, 0, 112, 78);
        tg.drawImage(bmp, 0, 0, 112, 78);
        if (bmp.close) bmp.close();
        return { ok: true, thumb: th.toDataURL('image/jpeg', 0.74) };
      }
      if (bmp.close) bmp.close();
    } catch (e) {
      if (bmp && bmp.close) bmp.close();
    }
  }
  return { ok: false, thumb: null };
}

async function convertAll() {
  if (state.busy || state.engine !== 'ready') return;
  const queue = state.jobs.filter((j) => j.status === 'queued' || j.status === 'error');
  if (!queue.length) return;

  ensureCaptureAudio();                   // user gesture: keep the context alive

  state.cancel = false;
  state.phase = '';
  state.busy = true;
  $('overall').hidden = false;
  $('overallFill').style.width = '0%';
  $('overallPct').textContent = '0%';
  $('overallText').textContent = 'Starting';
  setStatus('Encoding ' + queue.length + ' file(s)…', 'busy');
  sync();

  let made = 0;

  for (const job of queue) {
    if (state.cancel) break;
    job.status = 'working';
    job.progress = 0;
    job.error = '';
    renderRow(job);
    state.activeJob = job;

    const outFs = 'out.avi';
    let inName = '';

    try {
      if (job.mode === 'capture') {
        state.phase = 'capture';
        setStatus('Capturing ' + fmtTime(job.outT - job.inT) + ' in real time…', 'busy');
        const captured = await captureClip(job);
        inName = 'cap.webm';
        state.ffmpeg.FS('writeFile', inName, new Uint8Array(await captured.arrayBuffer()));
      } else {
        inName = 'src.' + ((job.name.split('.').pop() || 'mp4').toLowerCase());
        state.ffmpeg.FS('writeFile', inName, await FFmpeg.fetchFile(job.file));
      }

      state.phase = 'encode';
      await state.ffmpeg.run(...argsFor(job, inName, outFs, job.mode === 'capture'));
      if (state.cancel) throw STOPPED;

      const data = state.ffmpeg.FS('readFile', outFs);
      if (!data || !data.length) throw new Error('empty output');

      job.blob = new Blob([data.buffer], { type: 'video/x-msvideo' });
      const check = await checkOutput(job.blob);
      if (!check.ok) throw new Error('output has no picture - the capture was blank');
      if (check.thumb) job.thumb = check.thumb;
      job.out = job.blob.size;
      const dur = Math.max(0.2, job.outT - job.inT);
      const audioBytes = state.audio ? dur * 22050 * 2 : 0;
      const videoBytes = Math.max(0, job.blob.size - audioBytes);
      job.frameKb = videoBytes / Math.max(1, dur * state.fps) / 1024;
      job.status = 'done';
      job.progress = 100;
      made++;
      renderRow(job);
      setStatus('Converted ' + job.outName + ' · ' + fmtBytes(job.blob.size));
    } catch (err) {
      if (state.cancel || err === STOPPED) {
        job.status = 'queued';
        job.progress = 0;
        job.blob = null;
        job.error = '';
        renderRow(job);
      } else {
        job.status = 'error';
        job.blob = null;
        job.error = (err && err.message) || String(err);
        renderRow(job);
        setStatus('Failed: ' + job.error, 'err');
      }
    } finally {
      state.activeJob = null;
      try { state.ffmpeg && state.ffmpeg.FS('unlink', inName); } catch (e) {}
      try { state.ffmpeg && state.ffmpeg.FS('unlink', outFs); } catch (e) {}
      $('screenProgress').hidden = true;
    }
  }

  const canceled = state.cancel;
  state.cancel = false;
  state.phase = '';
  state.busy = false;
  $('overall').hidden = true;
  sync();

  const failed = state.jobs.filter((j) => j.status === 'error').length;
  const doneAll = state.jobs.filter((j) => j.status === 'done');

  if (canceled) {
    setStatus('Rendering stopped');
  } else if (failed) {
    setStatus(failed + ' file(s) failed', 'err');
  } else if (made) {
    setStatus(doneAll.length > 1
      ? doneAll.length + ' clips ready — Download ZIP or save a row'
      : '1 clip ready — Save AVI below, or a row');
  } else {
    setStatus('Nothing to convert');
  }
}

$('btnConvert').addEventListener('click', convertAll);

function stopRendering() {
  if (!state.busy || state.cancel) return;
  state.cancel = true;
  setStatus('Stopping…', 'busy');
  sync();

  // A running ffmpeg job cannot be cancelled cooperatively; terminate the
  // worker and start a fresh one for the next run.
  if (state.phase === 'encode' && state.ffmpeg) {
    try { state.ffmpeg.exit(); } catch (e) {}
    state.ffmpeg = null;
    state.engine = 'loading';
    ensureFFmpeg()
      .then(() => {
        state.engine = 'ready';
        sync();
        devLog('converter restarted after stop', 'dim');
      })
      .catch(() => {
        state.engine = 'error';
        sync();
      });
  }
}

$('btnStop').addEventListener('click', stopRendering);

$('btnSaveOne').addEventListener('click', () => {
  const j = state.jobs.find((x) => x.status === 'done');
  if (j) downloadJob(j);
});

// ---------------------------------------------------------------- zip
function uniqueName(used, name) {
  let n = name;
  let i = 2;
  while (used.has(n.toLowerCase())) {
    n = name.replace(/\.avi$/i, '') + '-' + i + '.avi';
    i++;
  }
  used.add(n.toLowerCase());
  return n;
}

async function downloadZip(auto) {
  const done = state.jobs.filter((j) => j.blob);
  if (!done.length || state.zipping) return;

  state.zipping = true;
  sync();
  setStatus('Packing ' + done.length + ' clip(s)…', 'busy');

  try {
    const used = new Set();
    const entries = done.map((j) => ({ name: uniqueName(used, aviName(j.outName)), blob: j.blob }));
    const zip = await makeZip(entries);
    const base = sanitize($('zipName').value || 'mxplayer').replace(/\.zip$/i, '') || 'mxplayer';
    triggerDownload(zip, base + '.zip');
    setStatus('ZIP ready · ' + fmtBytes(zip.size) + ' · ' + done.length + ' clip(s)');
  } catch (err) {
    setStatus('ZIP failed: ' + ((err && err.message) || err), 'err');
  } finally {
    state.zipping = false;
    sync();
  }
}

$('btnZip').addEventListener('click', () => downloadZip(false));

// ---------------------------------------------------------------- device
const BOARDS = {
  s3:   { label: '2.8" ESP32-S3', boot: 0x0,    dir: 'flash/' },
  mini: { label: '1.8" ESP32 (encoder)', boot: 0x1000, dir: 'flash/mini/' },
  'mini-buttons': { label: '1.8" ESP32 (buttons)', boot: 0x1000, dir: 'flash/mini-buttons/' },
};

// The 1.8" board has two builds; which one follows the controls chosen
// under Wiring (or reported by the board's running firmware).
const miniKey = () => (state.miniVariant === 'buttons' ? 'mini-buttons' : 'mini');

function boardKeyForChip(chip) {
  return /ESP32-S3/i.test(chip || '') ? 's3' : 'mini';
}

function binsFor(key) {
  const b = BOARDS[key];
  return [
    { name: 'bootloader.bin', addr: b.boot, path: b.dir + 'bootloader.bin' },
    { name: 'partitions.bin', addr: 0x8000, path: b.dir + 'partitions.bin' },
    { name: 'otadata.bin', addr: 0xe000, path: b.dir + 'otadata.bin' },
    { name: 'firmware.bin', addr: 0x10000, path: b.dir + 'firmware.bin' },
  ];
}

const USB = { 0x1a86: 'CH34x', 0x10c4: 'CP210x', 0x0403: 'FTDI', 0x303a: 'Espressif' };

let fwCache = {};
let fwMeta = null;

let devLogStarted = false;

function devLog(msg, kind = '') {
  const box = $('devLog');
  if (!devLogStarted) { box.innerHTML = ''; devLogStarted = true; }
  const d = document.createElement('div');
  if (kind) d.className = kind;
  d.textContent = msg;
  box.append(d);
  while (box.children.length > 160) box.firstElementChild.remove();
  box.scrollTop = box.scrollHeight;
  $('logLatest').textContent = msg;
  $('logLatest').title = msg;
  if (kind === 'err') setLogOpen(true);
}

function setLogOpen(on) {
  $('logBox').classList.toggle('open', on);
  $('logHead').setAttribute('aria-expanded', on ? 'true' : 'false');
  if (on) {
    requestAnimationFrame(() => {
      const box = $('devLog');
      box.scrollTop = box.scrollHeight;
    });
  }
}

$('logHead').addEventListener('click', (e) => {
  if (e.target.closest('#btnLogClear')) return;
  setLogOpen(!$('logBox').classList.contains('open'));
});
$('logHead').addEventListener('keydown', (e) => {
  if (e.key === 'Enter' || e.key === ' ') {
    e.preventDefault();
    setLogOpen(!$('logBox').classList.contains('open'));
  }
});

$('btnLogClear').addEventListener('click', () => {
  $('devLog').innerHTML = '<span class="dim">No activity yet.</span>';
  $('logLatest').textContent = 'Ready';
  devLogStarted = false;
});

function syncGainSlider() {
  const el = $('gain');
  if (!el) return;
  el.style.setProperty('--attr-min', el.min || -12);
  el.style.setProperty('--attr-max', el.max || 18);
  el.style.setProperty('--control-value', el.value);
}

function setMiniVariant(variant) {
  state.miniVariant = variant === 'buttons' ? 'buttons' : 'encoder';
  try { localStorage.setItem('mxp.miniInput', state.miniVariant); } catch (e) {}
  const btns = state.miniVariant === 'buttons';
  document.querySelectorAll('#miniWiringVariants button').forEach((b) => {
    const on = b.dataset.variant === state.miniVariant;
    b.classList.toggle('is-on', on);
    b.setAttribute('aria-selected', on ? 'true' : 'false');
  });
  const img = $('miniWiringImg');
  if (img) {
    img.src = btns ? 'assets/mx-player-mini-wiring-buttons.webp' : 'assets/mx-player-mini-wiring-encoder.webp';
    img.alt = btns
      ? 'Wiring diagram: ESP32-WROOM-32 with a 1.8-inch ST7735 TFT, microSD module, MAX98357A amplifier and three push buttons'
      : 'Wiring diagram: ESP32-WROOM-32 with a 1.8-inch ST7735 TFT, microSD module, MAX98357A amplifier and EC11 rotary encoder';
  }
  updateFirmwareRows();
}

function setDiagramTab(key) {
  state.diagramTab = key === 'mini' ? 'mini' : 's3';
  const isMini = state.diagramTab === 'mini';
  document.querySelectorAll('#wiringTabs button').forEach((b) => {
    const on = b.dataset.diagram === state.diagramTab;
    b.classList.toggle('is-on', on);
    b.setAttribute('aria-selected', on ? 'true' : 'false');
  });
  if ($('btnWiringS3')) $('btnWiringS3').hidden = isMini;
  if ($('btnWiringMini')) $('btnWiringMini').hidden = !isMini;
  if ($('miniVariantRow')) $('miniVariantRow').hidden = !isMini;
  if (isMini) setMiniVariant(state.miniVariant);
}

function updateFirmwareRows() {
  const board = state.connectedBoard || (state.w <= 160 ? 'mini' : 's3');
  const active = board === 'mini' ? miniKey() : 's3';
  document.querySelectorAll('#fwTargets .fw-row').forEach((row) => {
    row.classList.toggle('active', row.dataset.board === active);
  });
  const tag = $('fwAutoTag');
  if (tag) {
    tag.textContent = state.connectedBoard
      ? (state.connectedBoard === 'mini' ? 'Auto: Mini' : 'Auto: S3')
      : 'Auto';
  }
}

function applyDetectedBoard(key, sourceLabel) {
  if (key !== 's3' && key !== 'mini') return;
  state.connectedBoard = key;
  const targetW = key === 'mini' ? 160 : 320;
  const targetH = key === 'mini' ? 128 : 240;
  if (state.w !== targetW || state.h !== targetH) {
    setTargetSize(targetW, targetH);
  }
  setDiagramTab(key);
  updateFirmwareRows();
}

function updateMatchBoardHint() {
  const btn = $('btnMatchBoard');
  const txt = $('matchBoardText');
  if (!btn || !txt) return;
  const b = state.connectedBoard;
  const cur = state.w <= 160 ? 'mini' : 's3';
  if (!b || b === cur) {
    btn.hidden = true;
    return;
  }
  btn.hidden = false;
  txt.textContent = b === 'mini'
    ? 'Board is 1.8" Mini — switch to 160×128'
    : 'Board is 2.8" S3 — switch to 320×240';
}

function setTargetSize(w, h) {
  state.w = w;
  state.h = h;
  document.querySelectorAll('.seg[data-field="size"] button').forEach((b) => {
    b.classList.toggle('is-on', b.dataset.value === w + 'x' + h);
  });
  const hadDone = state.jobs.some((j) => j.status === 'done');
  invalidateAll();
  state.jobs.forEach((j) => {
    if (j.status !== 'working') {
      j.out = estimate(j);
      renderRow(j);
    }
  });
  save();
  setDiagramTab(w <= 160 ? 'mini' : 's3');
  sync();
  if (state.sel) {
    if (video.videoWidth) drawPreview();
    else drawPoster();
  }
  if (hadDone) setStatus('Display changed — convert again');
}

function enableDialogLightDismiss(dlg) {
  if (!dlg || 'closedBy' in HTMLDialogElement.prototype) return;
  dlg.addEventListener('click', (event) => {
    if (event.target !== dlg) return;
    const rect = dlg.getBoundingClientRect();
    const inside = (
      rect.top <= event.clientY && event.clientY <= rect.top + rect.height &&
      rect.left <= event.clientX && event.clientX <= rect.left + rect.width
    );
    if (!inside) dlg.close();
  });
}

const wiringDialog = $('wiringDialog');
enableDialogLightDismiss(wiringDialog);
function openWiringLightbox(src, title) {
  if ($('wiringDialogImg')) $('wiringDialogImg').src = src;
  if ($('wiringDialogTitle')) $('wiringDialogTitle').textContent = title;
  if (typeof wiringDialog.showModal === 'function') wiringDialog.showModal();
  else wiringDialog.setAttribute('open', '');
}
$('btnWiringS3')?.addEventListener('click', () => {
  openWiringLightbox('assets/mx-player-wiring.webp', 'Wiring Diagram — 2.8" ESP32-S3');
});
$('btnWiringMini')?.addEventListener('click', () => {
  const btns = state.miniVariant === 'buttons';
  openWiringLightbox(
    btns ? 'assets/mx-player-mini-wiring-buttons.webp' : 'assets/mx-player-mini-wiring-encoder.webp',
    btns ? 'Wiring Diagram — 1.8" ESP32 Mini (Buttons)' : 'Wiring Diagram — 1.8" ESP32 Mini (Encoder)');
});
$('btnWiringClose').addEventListener('click', () => wiringDialog.close());

document.querySelectorAll('#wiringTabs button').forEach((btn) => {
  btn.addEventListener('click', () => setDiagramTab(btn.dataset.diagram));
});
document.querySelectorAll('#miniWiringVariants button').forEach((btn) => {
  btn.addEventListener('click', () => setMiniVariant(btn.dataset.variant));
});
// Clicking a 1.8" firmware row picks that build (and its diagram).
document.querySelectorAll('#fwTargets .fw-row[data-board^="mini"]').forEach((row) => {
  row.addEventListener('click', () => {
    setMiniVariant(row.dataset.board === 'mini-buttons' ? 'buttons' : 'encoder');
    if (state.w > 160 && !state.connectedBoard) setTargetSize(160, 128);
    setDiagramTab('mini');
  });
});

const confirmDialog = $('confirmDialog');
enableDialogLightDismiss(confirmDialog);
function askConfirm(title, text, okLabel = 'Delete') {
  if (!confirmDialog || typeof confirmDialog.showModal !== 'function') {
    return Promise.resolve(confirm(text));
  }
  $('confirmTitle').textContent = title;
  $('confirmText').textContent = text;
  $('confirmOkBtn').textContent = okLabel;
  return new Promise((resolve) => {
    const onClose = () => {
      confirmDialog.removeEventListener('close', onClose);
      resolve(confirmDialog.returnValue === 'ok');
    };
    confirmDialog.returnValue = 'cancel';
    confirmDialog.addEventListener('close', onClose);
    confirmDialog.showModal();
  });
}

$('btnMatchBoard')?.addEventListener('click', () => {
  if (state.connectedBoard === 'mini') setTargetSize(160, 128);
  else if (state.connectedBoard === 's3') setTargetSize(320, 240);
});

const devTerminal = {
  clean: () => {},
  writeLine: (line) => {
    if (typeof line === 'string' && line.trim()) {
      if (/^(Writing at 0x|Hash of data verified|Compressed)/.test(line)) return; // too chatty
      devLog(line, /error|fail/i.test(line) ? 'err' : 'dim');
    }
  },
  write: () => {},
};

function envCheck() {
  const el = $('devEnv');
  const has = 'serial' in navigator;
  if (!has) {
    el.textContent = 'Serial not supported';
    el.className = 'env err';
    el.title = 'Use Chrome or Edge on http://127.0.0.1 or https';
  } else if (!window.isSecureContext) {
    el.textContent = 'Open via 127.0.0.1 or https';
    el.className = 'env err';
  } else {
    el.textContent = 'Serial available';
    el.className = 'env ok';
  }
  $('btnFlash').disabled = !has;
  $('btnConnect').disabled = !has;
}

const latin1 = (u8) => {
  let s = '';
  for (let i = 0; i < u8.length; i += 0x8000) {
    s += String.fromCharCode.apply(null, u8.subarray(i, i + 0x8000));
  }
  return s;
};

async function loadFirmware(key = 's3') {
  if (fwCache[key]) return fwCache[key];
  const bins = [];
  for (const b of binsFor(key)) {
    const res = await fetch(b.path, { cache: 'no-store' });
    if (!res.ok) throw new Error('missing ' + b.path);
    const u8 = new Uint8Array(await res.arrayBuffer());
    bins.push({ data: latin1(u8), address: b.addr, fileName: b.name, size: u8.length });
  }
  fwCache[key] = bins;
  return bins;
}

function fmtBuilt(s) {
  if (!s) return '';
  const d = new Date(String(s).replace(' ', 'T'));
  if (isNaN(d.getTime())) return String(s);
  const day = d.toLocaleDateString(undefined, { day: 'numeric', month: 'short' });
  const time = d.toLocaleTimeString(undefined, { hour: '2-digit', minute: '2-digit' });
  return 'built ' + day + ', ' + time;
}

async function initFirmware() {
  try {
    const [bins, miniBins, metaRes, miniMetaRes, btnMetaRes] = await Promise.all([
      loadFirmware('s3'),
      loadFirmware('mini').catch(() => null),
      fetch('flash/manifest.json', { cache: 'no-store' }).catch(() => null),
      fetch('flash/mini/manifest.json', { cache: 'no-store' }).catch(() => null),
      fetch('flash/mini-buttons/manifest.json', { cache: 'no-store' }).catch(() => null),
    ]);
    fwMeta = metaRes && metaRes.ok ? await metaRes.json() : null;
    const miniMeta = miniMetaRes && miniMetaRes.ok ? await miniMetaRes.json() : null;
    const btnMeta = btnMetaRes && btnMetaRes.ok ? await btnMetaRes.json() : null;
    if ($('fwVerMiniBtn')) $('fwVerMiniBtn').textContent = btnMeta && btnMeta.version ? 'v' + btnMeta.version : 'missing';
    const total = bins.reduce((a, b) => a + b.size, 0);
    if ($('fwNote')) $('fwNote').textContent = fwMeta && fwMeta.version ? fwMeta.version : 'Ready';
    if ($('fwVerS3')) $('fwVerS3').textContent = fwMeta && fwMeta.version ? 'v' + fwMeta.version : 'ready';
    if ($('fwVerMini')) $('fwVerMini').textContent = miniMeta && miniMeta.version ? 'v' + miniMeta.version : (miniBins ? 'ready' : 'missing');
    updateFirmwareRows();
    state.fwReady = true;
    devLog('firmware ready · S3 ' + fmtBytes(total) + (miniBins ? ' · mini ' + fmtBytes(miniBins.reduce((a, b) => a + b.size, 0)) : ''), 'dim');
  } catch (err) {
    if ($('fwNote')) $('fwNote').textContent = 'Missing';
    devLog('firmware: ' + err.message, 'err');
  }
}

async function openBoard(preferGranted = true) {
  let port = null;
  if (preferGranted) {
    try {
      const granted = await navigator.serial.getPorts();
      if (granted.length === 1) {
        port = granted[0];
        devLog('using the last port…', 'dim');
      }
    } catch (e) {}
  }
  if (!port) {
    devLog('choose the board port…');
    port = await navigator.serial.requestPort();
  }

  let lastErr = null;
  // esptool always syncs at the ROM baud (115200), then switches the stub to
  // `baudrate`. Retry once at 115200 for adapters that choke on 921600.
  for (const baud of [921600, 115200]) {
    try {
      const transport = new Transport(port, false);
      const loader = new ESPLoader({
        transport,
        baudrate: baud,
        terminal: devTerminal,
        enableTracing: false,
      });

      // loader.main() opens the port itself. Do NOT call port.open() before
      // this: Web Serial throws "port already open" and the flash never starts.
      devLog('syncing with the bootloader…' + (baud !== 921600 ? ' (115200 link)' : ''));
      const chip = await loader.main();

      $('devChip').textContent = chip;
      $('devGrid').hidden = false;
      $('connPill').classList.add('on');
      if ($('connPillText')) $('connPillText').textContent = chip;
      $('devPort').textContent = (USB[port.getInfo().usbVendorId] || 'USB') + ' · ' + baud;
      const bkey = boardKeyForChip(chip);
      if ($('devProfile')) $('devProfile').textContent = BOARDS[bkey].label;
      applyDetectedBoard(bkey, chip);
      devLog('connected: ' + chip, 'ok');

      try {
        await loader.flashId();
        const kb = await loader.getFlashSize();
        if (kb) {
          $('devSize').textContent = (kb / 1024).toFixed(0) + ' MB';
          devLog('flash: ' + (kb / 1024).toFixed(0) + ' MB', 'ok');
        }
      } catch (e) {
        devLog('flash size not read: ' + e.message, 'dim');
      }

      return { port, transport, loader, baud };
    } catch (err) {
      lastErr = err;
      // a failed sync usually leaves the port open; close before the retry
      try { await port.close(); } catch (e) {}
      devLog('no sync at ' + baud + ': ' + ((err && err.message) || err), 'dim');
      await new Promise((r) => setTimeout(r, 250));
    }
  }
  throw lastErr || new Error('could not sync');
}

async function closeBoard(b) {
  // Transport.disconnect() cancels the reader and closes the port.
  try { await b.transport.disconnect(); } catch (e) {}
}

// ---------------------------------------------------------------- device link
const sleepMs = (ms) => new Promise((r) => setTimeout(r, ms));

// One port, one reader, kept open for listing, playing, deleting and uploads.
// Flashing is the only operation that closes it (esptool needs the port).
const link = {
  port: null, reader: null, writer: null, open: false, baud: 0,
  buf: '', listeners: new Set(), gen: 0,

  async pickPort() {
    try {
      const granted = await navigator.serial.getPorts();
      if (granted.length === 1) return granted[0];
    } catch (e) {}
    return navigator.serial.requestPort();
  },

  async connect() {
    if (this.open) return null;
    const port = await this.pickPort();
    let lastErr = null;

    for (const baud of [921600, 115200]) {
      try {
        await port.open({ baudRate: baud });
        this.port = port;
        this.writer = port.writable.getWriter();
        this.reader = port.readable.getReader();
        this.open = true;
        this.baud = baud;
        this.buf = '';
        this.readLoop();

        const lines = await this.collect('ls', /^END$/, 1800);
        if (lines.some((l) => l.startsWith('LS '))) return lines;

        await this.close();
      } catch (e) {
        lastErr = e;
        await this.close();
      }
      await sleepMs(250);
    }
    throw lastErr || new Error('the device did not answer');
  },

  readLoop() {
    // Each loop owns one reader and one generation: after a reopen (baud
    // change) the old loop must never read from the new reader.
    const reader = this.reader;
    const gen = ++this.gen;
    (async () => {
      const dec = new TextDecoder();
      try {
        while (this.open && this.gen === gen) {
          const { value, done } = await reader.read();
          if (done) break;
          this.buf += dec.decode(value, { stream: true });
          let i;
          while ((i = this.buf.indexOf('\n')) >= 0) {
            const line = this.buf.slice(0, i).replace(/\r$/, '');
            this.buf = this.buf.slice(i + 1);
            for (const fn of [...this.listeners]) {
              try { fn(line); } catch (e) {}
            }
          }
          if (this.buf.length > 8192) this.buf = this.buf.slice(-1024);
        }
      } catch (e) {}
    })();
  },

  onLine(fn) {
    this.listeners.add(fn);
    return () => this.listeners.delete(fn);
  },

  async writeText(s) {
    if (!this.open || !this.writer) throw new Error('device is not connected');
    await this.writer.write(new TextEncoder().encode(s));
  },

  async collect(cmd, endRe, timeout = 3000) {
    const lines = [];
    let off = () => {};
    const done = new Promise((resolve) => {
      off = this.onLine((line) => {
        lines.push(line);
        if (endRe.test(line)) { off(); resolve(); }
      });
    });
    try {
      await this.writeText(cmd + '\n');
      await Promise.race([done, sleepMs(timeout)]);
    } finally {
      off();
    }
    return lines;
  },

  // Same port, new baud rate. Listeners survive, so an upload in progress
  // keeps its handlers.
  async reopen(baud) {
    const port = this.port;
    if (!port) throw new Error('device is not connected');
    this.open = false;
    this.gen++;
    try { await this.reader?.cancel(); } catch (e) {}
    try { this.reader?.releaseLock(); } catch (e) {}
    try { this.writer?.releaseLock(); } catch (e) {}
    try { await port.close(); } catch (e) {}
    await port.open({ baudRate: baud, bufferSize: 65536 });
    this.port = port;
    this.writer = port.writable.getWriter();
    this.reader = port.readable.getReader();
    this.open = true;
    this.baud = baud;
    this.buf = '';
    this.readLoop();
  },

  async close() {
    this.open = false;
    this.gen++;
    this.listeners.clear();
    try { await this.reader?.cancel(); } catch (e) {}
    try { this.reader?.releaseLock(); } catch (e) {}
    try { this.writer?.releaseLock(); } catch (e) {}
    try { await this.port?.close(); } catch (e) {}
    this.reader = null;
    this.writer = null;
    this.port = null;
    this.baud = 0;
  },
};

function parseLs(lines) {
  let info = null;
  const files = [];
  for (const l of lines) {
    if (l.startsWith('LS ')) {
      const p = l.split(' ');
      info = { count: Number(p[1]) || 0, capMB: Number(p[2]) || 0, freeMB: Number(p[3]) || 0 };
    } else if (l.startsWith('F\t')) {
      const p = l.split('\t');
      files.push({ idx: Number(p[1]), size: Number(p[2]), name: p.slice(3).join('\t') });
    }
  }
  return { info, files };
}

function applyCard(info, files) {
  state.devFiles = files || [];
  const on = link.open;
  // capMB 0 = the board answered but has no card mounted (hot-plug wait)
  state.noCard = !!(on && info && !info.capMB);
  if (info && $('cardFreeText')) {
    const cap = info.capMB || 0;
    const free = info.freeMB || 0;
    const usedPct = cap > 0 ? Math.min(100, Math.max(0, Math.round(((cap - free) / cap) * 100))) : 0;
    $('cardFreeText').textContent = cap ? free + ' MB free' : '—';
    $('cardSizeText').textContent = cap ? cap + ' MB total' : '—';
    $('cardMeterFill').style.width = usedPct + '%';
  }
  if ($('cardSummary')) $('cardSummary').hidden = !on;
  if ($('cardCount')) {
    const c = (files || []).length;
    $('cardCount').textContent = c + (c === 1 ? ' video' : ' videos');
  }
  $('devList').hidden = !on;
  if ($('btnRefresh')) $('btnRefresh').disabled = !on;
  $('cardState').textContent = !on ? 'Offline' : state.noCard ? 'No SD card' : 'Online';
  $('cardState').style.color = !on ? '' : state.noCard ? 'var(--bad)' : 'var(--good)';
  renderDevList(files || []);
  sync();
}

// The board announces hot-plug events ("CARD 0" / "CARD 1 <n>") without
// being asked; keep the card panel in step without a manual refresh.
let cardEvtTimer = 0;
function onCardEvent(line) {
  if (!line.startsWith('CARD ')) return;
  if (line.startsWith('CARD 0')) {
    devLog('SD card removed from the board', 'err');
    applyCard({ count: 0, capMB: 0, freeMB: 0 }, []);
    setStatus('SD card removed — insert a card; the board loads it automatically', 'err');
    return;
  }
  devLog('SD card inserted', 'ok');
  clearTimeout(cardEvtTimer);
  cardEvtTimer = setTimeout(() => { if (!state.uploading) refreshCard(); }, 300);
}

function renderDevList(files) {
  const box = $('devList');
  if (!link.open) {
    box.innerHTML = '';
    return;
  }
  if (!files.length) {
    box.innerHTML = '<span class="devlist-empty">No videos on the card.</span>';
    return;
  }
  box.innerHTML = files.map((f) => (
    '<div class="devrow">' +
      '<span class="dn" title="' + esc(f.name) + '">' + esc(f.name) + '</span>' +
      '<span class="ds">' + fmtBytes(f.size) + '</span>' +
      '<button data-play="' + f.idx + '" title="Play on the device" aria-label="Play this video on the device"><svg viewBox="0 0 24 24"><path d="M8 5v14l11-7z"/></svg></button>' +
      '<button data-del="' + f.idx + '" title="Delete from the card" aria-label="Delete this video from the card"><svg viewBox="0 0 24 24"><path d="M6 6l12 12M18 6L6 18"/></svg></button>' +
    '</div>'
  )).join('');
}

async function connectDevice(silent = false) {
  if (!('serial' in navigator)) return;
  if (link.open) { await disconnectDevice(); return; }

  $('btnConnect').disabled = true;
  $('cardState').textContent = 'connecting…';
  $('cardState').style.color = '';
  try {
    const lines = await link.connect();
    link.onLine(onCardEvent);
    const { info, files } = parseLs(lines || []);
    applyCard(info, files);

    const infoLines = await link.collect('info', /^INFO /, 1500);
    const inf = infoLines.find((l) => l.startsWith('INFO '));
    if (inf) {
      const p = inf.split(' ');
      $('devPort').textContent = 'USB · ' + Math.round(link.baud / 1000) + 'k';
      $('devChip').textContent = p[1] || '—';
      $('devSize').textContent = p[2] ? p[2] + ' MB' : '—';
      const detectedKey = (p[5] === 'mini' || !/ESP32-S3/i.test(p[1] || '')) ? 'mini' : 's3';
      if (p[6] === 'buttons' || p[6] === 'encoder') setMiniVariant(p[6]);
      if ($('devProfile')) $('devProfile').textContent = BOARDS[detectedKey === 'mini' ? miniKey() : 's3'].label;
      $('devGrid').hidden = false;
      if ($('fwNote')) $('fwNote').textContent = p[3] || '';
      state.fwOk = verAtLeast(p[3] || '0', '1.2.1');
      if (!state.fwOk) {
        devLog('firmware ' + (p[3] || '?') + ' cannot verify USB uploads — flash 1.2.1', 'err');
      }
      $('connPill').classList.add('on');
      if ($('connPillText')) $('connPillText').textContent = p[1] || 'Connected';
      applyDetectedBoard(detectedKey, p[1] || 'Board');
    }

    const bc = $('btnConnect');
    if (bc.querySelector('span')) bc.querySelector('span').textContent = 'Disconnect';
    else bc.textContent = 'Disconnect';
    $('btnRefresh').disabled = false;
    devLog('device online: ' + files.length + ' video(s) on the card', 'ok');
    if (!silent) setStatus('Device connected · ' + files.length + ' video(s)');
  } catch (err) {
    $('cardState').textContent = 'Offline';
    $('cardState').style.color = 'var(--bad)';
    devLog('connect failed: ' + ((err && err.message) || err), 'err');
    if (!silent) setStatus('Connect failed: ' + ((err && err.message) || err), 'err');
  } finally {
    $('btnConnect').disabled = false;
    sync();
  }
}

async function disconnectDevice() {
  await link.close();
  state.devFiles = [];
  state.fwOk = false;
  state.connectedBoard = null;
  const bc = $('btnConnect');
  if (bc.querySelector('span')) bc.querySelector('span').textContent = 'Connect board';
  else bc.textContent = 'Connect board';
  $('btnRefresh').disabled = true;
  if ($('cardSummary')) $('cardSummary').hidden = true;
  $('devList').hidden = true;
  $('cardState').textContent = 'Offline';
  $('cardState').style.color = '';
  $('connPill').classList.remove('on');
  if ($('connPillText')) $('connPillText').textContent = 'No device';
  $('devGrid').hidden = true;
  $('devPort').textContent = '—';
  $('devChip').textContent = '—';
  $('devSize').textContent = '—';
  if ($('devProfile')) $('devProfile').textContent = '—';
  if ($('fwNote')) $('fwNote').textContent = fwMeta && fwMeta.version ? fwMeta.version : '—';
  if ($('autoHint')) $('autoHint').textContent = 'Auto-selects firmware, screen size and wiring diagram from the connected board.';
  updateFirmwareRows();
  updateMatchBoardHint();
  renderDevList([]);
  sync();
  setStatus('Device disconnected');
}

async function refreshCard() {
  if (!link.open) return;
  $('btnRefresh').disabled = true;
  try {
    const lines = await link.collect('ls', /^END$/, 2500);
    const { info, files } = parseLs(lines);
    if (!info) throw new Error('no answer');
    applyCard(info, files);
    setStatus(files.length + ' video(s) on the card');
  } catch (err) {
    devLog('list failed: ' + ((err && err.message) || err), 'err');
    setStatus('Could not list the card', 'err');
  } finally {
    $('btnRefresh').disabled = !link.open;
  }
}

async function playDeviceFile(idx) {
  if (!link.open) return;
  try {
    await link.writeText('quit\n');
    await sleepMs(120);
    const lines = await link.collect('play ' + idx, /^(play\[|ERR)/, 2500);
    if (lines.some((l) => /^play\[/.test(l))) setStatus('Playing on the device');
    else setStatus('The device did not start the clip', 'err');
  } catch (err) {
    setStatus('Play failed: ' + ((err && err.message) || err), 'err');
  }
}

async function deleteDeviceFile(idx) {
  if (!link.open) return;
  const f = state.devFiles.find((x) => x.idx === idx);
  const okConfirm = await askConfirm(
    'Delete video?',
    'Remove "' + (f ? f.name : 'this video') + '" permanently from the microSD card?',
    'Delete'
  );
  if (!okConfirm) return;
  try {
    await link.writeText('quit\n');
    await sleepMs(120);
    const lines = await link.collect('rm ' + idx, /^OK rm /, 3000);
    const ok = lines.some((l) => /^OK rm \d+ 1$/.test(l));
    devLog((ok ? 'deleted ' : 'delete failed: ') + (f ? f.name : idx), ok ? 'ok' : 'err');
    setStatus(ok ? 'Deleted from the card' : 'Delete failed', ok ? '' : 'err');
    await refreshCard();
  } catch (err) {
    setStatus('Delete failed: ' + ((err && err.message) || err), 'err');
  }
}

function upProgress(p) {
  const pct = Math.max(0, Math.min(100, Math.round(p * 100)));
  $('upFill').style.width = pct + '%';
  $('upPct').textContent = pct + '%';
}

// ---------------------------------------------------------------------
//  Fast link: 921600 baud caps uploads near 90 KB/s. Firmware 1.3+ can
//  switch the UART to 2 Mbaud for the transfer; most USB bridges (CH34x,
//  CH9102, CP2102N) handle it. Anything that fails falls back to 921600
//  by itself (the board reverts after 3 s without a "ping"), and a
//  bridge that failed once is remembered so it is never retried.
// ---------------------------------------------------------------------
const BASE_BAUD = 921600;
const FAST_BAUD = 2000000;

function fastKey() {
  try {
    const i = link.port.getInfo() || {};
    return 'mxp.fastlink.' + (i.usbVendorId || 0).toString(16) + ':' + (i.usbProductId || 0).toString(16);
  } catch (e) { return 'mxp.fastlink.unknown'; }
}

async function startFastLink() {
  if (!link.open || link.baud !== BASE_BAUD || link.noFast) return false;
  let info = {};
  try { info = link.port.getInfo() || {}; } catch (e) {}
  if (info.usbVendorId === 0x303a) return false;              // native USB: baud is irrelevant
  if (localStorage.getItem(fastKey()) === 'no') return false;

  const ack = await link.collect('baud ' + FAST_BAUD, /^(OK baud|ERR)/, 1200);
  if (!ack.some((l) => l.startsWith('OK baud'))) {
    link.noFast = true;                                         // older firmware
    return false;
  }
  try {
    await sleepMs(40);
    await link.reopen(FAST_BAUD);
    const pong = await link.collect('\nping', /^PONG/, 1200);
    if (pong.some((l) => l.startsWith('PONG'))) {
      devLog('fast link: ' + (FAST_BAUD / 1e6) + ' Mbaud', 'ok');
      return true;
    }
  } catch (e) {}

  // The bridge could not do it: remember, go back, wait for the board's revert.
  localStorage.setItem(fastKey(), 'no');
  devLog('fast link not supported by this USB bridge; using 921600', '');
  try { await link.reopen(BASE_BAUD); } catch (e) {}
  await sleepMs(3300);
  await link.collect('\nping', /^PONG/, 1200);
  return false;
}

async function endFastLink() {
  if (!link.open || link.baud === BASE_BAUD) return;
  try {
    await link.collect('baud ' + BASE_BAUD, /^OK baud/, 1000);
    await sleepMs(40);
    await link.reopen(BASE_BAUD);
    await link.collect('\nping', /^PONG/, 1000);
  } catch (e) {
    devLog('could not restore 921600: ' + ((e && e.message) || e), 'err');
  }
}

function upErrText(e) {
  const code = String(e).replace(/^ERR /, '').trim();
  return ({
    nocard: 'no SD card in the board',
    space: 'not enough free space on the card',
    open: 'the card refused to create the file (write-protected or full?)',
    write: 'writing to the card failed',
    crc: 'checksum mismatch — the transfer was corrupted, try again',
    timeout: 'the transfer stalled',
    memory: 'the board is out of memory',
  })[code] || code;
}

async function uploadOne(job) {
  const name = aviName(job.outName);
  const buf = new Uint8Array(await job.blob.arrayBuffer());
  const size = buf.length;
  const crc = crc32(buf);

  let ready = false;
  let win = 16384;            // firmware before 1.3 does not announce one
  let error = '';
  let finished = false;
  let acked = 0;
  let lastAckAt = Date.now();
  let wake = null;               // resolves the sender as soon as an ack lands
  const poke = () => { if (wake) { const w = wake; wake = null; w(); } };

  let sent = 0;
  // At 2 Mbaud a reply line is now and then garbled ("P 290816P 294912").
  // Take every "P <n>" found anywhere in a line, but only values that can be
  // real: never more than was sent, and on a block boundary or the end.
  const off = link.onLine((l) => {
    if (l.startsWith('READY')) {
      const p = l.split(' ');
      if (Number(p[2]) >= 4096) win = Number(p[2]);
      ready = true;
    } else if (l.includes('OK put') || /^LAST OK/.test(l)) {
      finished = true;
    } else if (/^ERR /.test(l) || /^LAST ERR/.test(l)) {
      error = l.replace(/^LAST /, ''); finished = true;
    } else {
      for (const m of l.matchAll(/P (\d+)/g)) {
        const n = Number(m[1]);
        if (n > acked && n <= sent && (n % 512 === 0 || n === size)) {
          acked = n;
          lastAckAt = Date.now();
          upProgress(Math.min(1, acked / size));
        }
      }
    }
    poke();
  });

  const t0 = Date.now();
  try {
    await link.writeText('put ' + size + ' ' + crc + ' ' + name + '\n');
    // 8 s: the board may first stop a playing clip or finish a card write
    while (!ready && !error && Date.now() - t0 < 8000) await sleepMs(20);
    if (!ready) throw new Error(error ? upErrText(error) : 'device refused the upload');

    // Never more than `win` bytes un-acknowledged: the board acks each
    // block once it is on the card, so its UART buffer cannot overflow.
    const CHUNK = Math.min(4096, Math.floor(win / 3));
    while (sent < size) {
      const len = Math.min(CHUNK, size - sent);
      while (!error && sent + len - acked > win) {
        if (Date.now() - lastAckAt > 10000) throw new Error('the board stopped acknowledging');
        await new Promise((r) => { wake = r; setTimeout(r, 40); });
      }
      if (error) throw new Error(upErrText(error));
      await link.writer.write(buf.subarray(sent, sent + len));
      sent += len;
    }

    // Wait for "OK put". If the last ack is in but that line got lost, ask.
    const t1 = Date.now();
    let asked = 0;
    while (!finished && Date.now() - t1 < 90000) {
      await sleepMs(30);
      if (acked >= size && Date.now() - lastAckAt > 1500 * (asked + 1) && asked < 5) {
        asked++;
        await link.writeText('\nlast\n');
      }
    }
    if (error) throw new Error(upErrText(error));
    if (!finished) throw new Error('no acknowledgement from the device');
    upProgress(1);
    const secs = Math.max(0.001, (Date.now() - t0) / 1000);
    devLog('uploaded ' + name + ' · ' + fmtBytes(size) + ' in ' + secs.toFixed(1) + ' s (' +
           Math.round(size / 1024 / secs) + ' KB/s)', 'ok');
  } finally {
    off();
  }
}

async function uploadToCard() {
  const done = state.jobs.filter((j) => j.blob);
  if (!link.open || !done.length || state.uploading) return;

  state.uploading = true;
  $('upBar').hidden = false;
  upProgress(0);
  $('btnSend').disabled = true;
  setStatus('Uploading ' + done.length + ' clip(s) over USB…', 'busy');
  sync();

  try {
    await link.writeText('quit\n');
    await sleepMs(150);
    await startFastLink();
    for (let i = 0; i < done.length; i++) {
      setStatus('Uploading ' + (i + 1) + ' of ' + done.length + ' · ' + done[i].outName, 'busy');
      try {
        await uploadOne(done[i]);
      } catch (err) {
        if (link.baud === BASE_BAUD) throw err;
        // Lost bytes on the fast link: finish at the safe speed and keep it.
        devLog('fast link failed (' + ((err && err.message) || err) + '); retrying at 921600', 'err');
        try { localStorage.setItem(fastKey(), 'no'); } catch (e) {}
        await sleepMs(8500);                       // board gives up on the broken transfer
        await endFastLink();
        if (link.baud !== BASE_BAUD) {             // board already back at 921600 or lost
          try { await link.reopen(BASE_BAUD); } catch (e) {}
          await sleepMs(300);
        }
        await link.collect('\nping', /^PONG/, 1500);
        upProgress(0);
        await uploadOne(done[i]);
      }
    }
    await endFastLink();
    await refreshCard();
    setStatus('Uploaded ' + done.length + ' clip(s) to the card');
  } catch (err) {
    setStatus('Upload failed: ' + ((err && err.message) || err), 'err');
    devLog('upload failed: ' + ((err && err.message) || err), 'err');
  } finally {
    await endFastLink();
    state.uploading = false;
    $('upBar').hidden = true;
    sync();
  }
}

$('btnConnect').addEventListener('click', () => connectDevice(false));
$('btnRefresh').addEventListener('click', refreshCard);
$('btnSend').addEventListener('click', uploadToCard);

$('devList').addEventListener('click', (e) => {
  const p = e.target.closest('[data-play]');
  const d = e.target.closest('[data-del]');
  if (p) playDeviceFile(Number(p.dataset.play));
  else if (d) deleteDeviceFile(Number(d.dataset.del));
});


async function flashBoard() {
  const erase = $('chkErase').checked;
  let erased = false;
  $('btnFlash').disabled = true;
  $('chkErase').disabled = true;
  $('flashBar').hidden = false;
  $('flashFill').style.width = '0%';
  $('flashPct').textContent = '0%';
  setStatus('Preparing firmware…', 'busy');
  devLog('--- flash MX Player ---');

  const wasLinked = link.open;
  if (link.open) await disconnectDevice();   // esptool needs the port

  let board = null;
  try {
    board = await openBoard();
    const chip = ($('devChip').textContent || '').trim();
    const key = boardKeyForChip(chip) === 'mini' ? miniKey() : 's3';
    const files = await loadFirmware(key);
    devLog('board: ' + chip + ' → flashing ' + BOARDS[key].label + ' firmware', 'ok');
    devLog('firmware: ' + files.map((f) => f.fileName + ' ' + fmtBytes(f.size)).join(', '), 'dim');

    // Images are already loaded here, so a failed download never leaves the
    // board erased.
    if (erase) {
      devLog('erasing the whole flash, this can take up to a minute…');
      setStatus('Erasing flash… keep the board connected', 'busy');
      $('flashPct').textContent = '…';
      erased = true;               // from here on the old firmware may be gone
      await board.loader.eraseFlash();
      devLog('flash erased', 'ok');
      $('flashPct').textContent = '0%';
    }

    const verify = true;
    devLog('writing ' + files.length + ' images…');

    await board.loader.writeFlash({
      fileArray: files,
      flashSize: 'keep',
      flashMode: 'keep',
      flashFreq: 'keep',
      eraseAll: false,
      compress: true,
      reportProgress(fi, written, total) {
        const pct = Math.min(99, Math.round(((fi + written / total) / files.length) * 100));
        $('flashFill').style.width = pct + '%';
        $('flashPct').textContent = pct + '%';
        setStatus('Writing firmware… ' + pct + '%', 'busy');
      },
      calculateMD5Hash: verify
        ? (data) => CryptoJS.MD5(CryptoJS.enc.Latin1.parse(data)).toString()
        : undefined,
    });

    $('flashFill').style.width = '100%';
    $('flashPct').textContent = '100%';
    devLog('write complete, resetting the board', 'ok');
    setStatus('Firmware flashed, board restarting');
    $('chkErase').checked = false;   // one-time choice
    try { await board.loader.hardReset(); } catch (e) {}
  } catch (err) {
    if (err && err.name === 'NotFoundError') {
      devLog('cancelled', 'dim');
      setStatus('No port selected');
    } else {
      devLog('failed: ' + (err.message || err), 'err');
      setStatus('Flash failed: ' + ((err && err.message) || err), 'err');
      if (erased) {
        devLog('the board was erased and has no complete firmware. Click Flash firmware again; hold BOOT if it does not sync', 'err');
        setStatus('Flash failed after erasing. Click Flash firmware again', 'err');
      }
      // leave the board running the old app instead of stuck in the loader
      if (board) { try { await board.loader.hardReset(); } catch (e) {} }
    }
  } finally {
    if (board) await closeBoard(board);
    $('flashBar').hidden = true;
    $('chkErase').disabled = false;
    envCheck();
    // The board resets after flashing and takes a moment to boot the app.
    // Retry a few times so the Card panel switches to the board by itself.
    setTimeout(async () => {
      for (let i = 0; i < 4 && !link.open; i++) {
        await connectDevice(true);
        if (link.open) break;
        await sleepMs(1200);
      }
    }, 2400);
  }
}

$('btnFlash').addEventListener('click', flashBoard);

// ---------------------------------------------------------------- inputs
const pickFiles = () => $('fileInput').click();
$('screenEmpty').addEventListener('click', pickFiles);
$('screenEmpty').addEventListener('keydown', (e) => {
  if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); pickFiles(); }
});
$('btnAdd').addEventListener('click', pickFiles);
$('fileInput').addEventListener('change', (e) => {
  addFiles(e.target.files);
  e.target.value = '';
});

function hasFiles(e) {
  const t = e.dataTransfer;
  return !!t && Array.from(t.types || []).includes('Files');
}

let dragDepth = 0;
document.addEventListener('dragenter', (e) => {
  if (!hasFiles(e)) return;
  e.preventDefault();
  dragDepth++;
  $('dropVeil').classList.add('on');
});
document.addEventListener('dragover', (e) => {
  if (hasFiles(e)) e.preventDefault();
});
document.addEventListener('dragleave', (e) => {
  if (!hasFiles(e)) return;
  dragDepth = Math.max(0, dragDepth - 1);
  if (!dragDepth) $('dropVeil').classList.remove('on');
});
document.addEventListener('drop', (e) => {
  dragDepth = 0;
  $('dropVeil').classList.remove('on');
  if (!hasFiles(e)) return;
  e.preventDefault();
  addFiles(e.dataTransfer.files);
});

$('btnClear').addEventListener('click', () => {
  if (state.busy) return;
  state.jobs.forEach((j) => URL.revokeObjectURL(j.url));
  state.jobs = [];
  state.sel = null;
  video.pause();
  video.removeAttribute('src');
  video.load();
  $('rows').innerHTML = '';
  canvas.dataset.on = '';
  $('screenEmpty').hidden = false;
  $('btnPlay').disabled = true;
  sync();
  setStatus('Queue cleared');
});

document.querySelectorAll('.seg').forEach((seg) => {
  seg.addEventListener('click', (e) => {
    const btn = e.target.closest('button');
    if (!btn) return;
    seg.querySelectorAll('button').forEach((b) => b.classList.toggle('is-on', b === btn));
    const f = seg.dataset.field;
    const raw = btn.dataset.value;
    const v = Number(raw);
    if (f === 'size') {
      const [sw, sh] = raw.split('x').map(Number);
      if (sw && sh) { setTargetSize(sw, sh); return; }
    } else if (f === 'audio') state.audio = v === 1;
    else if (f === 'crop') state.crop = v === 1;
    else if (f === 'bars') state.bars = v === 1;
    else state[f] = v;
    const hadDone = state.jobs.some((j) => j.status === 'done');
    invalidateAll();
    state.jobs.forEach((j) => {
      if (j.status !== 'working') {
        j.out = estimate(j);
        renderRow(j);
      }
    });
    sync();
    if ((f === 'crop' || f === 'bars') && state.sel) {
      if (video.videoWidth) drawPreview();
      else drawPoster();
    }
    if (hadDone) setStatus('Settings changed — convert again');
    save();
  });
});

$('gain').addEventListener('input', (e) => {
  state.gain = Number(e.target.value);
  const hadDone = state.jobs.some((j) => j.status === 'done');
  invalidateAll();
  state.jobs.forEach((j) => {
    if (j.status !== 'working') {
      j.out = estimate(j);
      renderRow(j);
    }
  });
  sync();
  if (hadDone) setStatus('Settings changed — convert again');
  save();
});

$('zipName').addEventListener('input', () => {
  state.zipName = $('zipName').value;
  save();
});
$('zipName').addEventListener('change', () => {
  const v = sanitize($('zipName').value).replace(/\.zip$/i, '') || 'mxplayer';
  $('zipName').value = v;
  state.zipName = v;
  save();
});

document.addEventListener('keydown', (e) => {
  const tag = (e.target && e.target.tagName || '').toLowerCase();
  if (tag === 'input' || tag === 'textarea') return;
  if (e.code === 'Space' && state.sel) {
    e.preventDefault();
    $('btnPlay').click();
  } else if ((e.key === 'Delete' || e.key === 'Backspace') && state.sel) {
    e.preventDefault();
    removeJob(state.sel);
  }
});

// ---------------------------------------------------------------- persist
function save() {
  try {
    localStorage.setItem('mxp.web', JSON.stringify({
      fps: state.fps,
      q: state.q,
      audio: state.audio,
      gain: state.gain,
      w: state.w,
      h: state.h,
      crop: state.crop,
      bars: state.bars,
      zipName: $('zipName').value,
    }));
  } catch (e) {}
}

function load() {
  try {
    const s = JSON.parse(localStorage.getItem('mxp.web') || 'null');
    if (!s) return;
    if (s.fps) state.fps = s.fps;
    if (s.q) state.q = s.q;
    if (typeof s.audio === 'boolean') state.audio = s.audio;
    if (typeof s.gain === 'number') state.gain = s.gain;
    if (typeof s.crop === 'boolean') state.crop = s.crop;
    if (typeof s.bars === 'boolean') state.bars = s.bars;
    if (s.w && s.h) { state.w = s.w; state.h = s.h; }
    if (s.zipName) $('zipName').value = s.zipName;

    document.querySelectorAll('.seg[data-field="fps"] button').forEach((b) => b.classList.toggle('is-on', Number(b.dataset.value) === state.fps));
    document.querySelectorAll('.seg[data-field="q"] button').forEach((b) => b.classList.toggle('is-on', Number(b.dataset.value) === state.q));
    document.querySelectorAll('.seg[data-field="audio"] button').forEach((b) => b.classList.toggle('is-on', (Number(b.dataset.value) === 1) === state.audio));
    document.querySelectorAll('.seg[data-field="crop"] button').forEach((b) => b.classList.toggle('is-on', (Number(b.dataset.value) === 1) === state.crop));
    document.querySelectorAll('.seg[data-field="bars"] button').forEach((b) => b.classList.toggle('is-on', (Number(b.dataset.value) === 1) === state.bars));
    document.querySelectorAll('.seg[data-field="size"] button').forEach((b) => b.classList.toggle('is-on', b.dataset.value === state.w + 'x' + state.h));
    $('gain').value = state.gain;
  } catch (e) {}
}

// ---------------------------------------------------------------- boot

load();
state.diagramTab = state.w <= 160 ? 'mini' : 's3';
setDiagramTab(state.diagramTab);
sync();
envCheck();
setStatus('Loading converter…', 'busy');

ensureFFmpeg()
  .then(() => {
    state.engine = 'ready';
    sync();
    setStatus('Converter ready');
    devLog('converter ready', 'ok');
  })
  .catch((err) => {
    state.engine = 'error';
    sync();
    setStatus('Converter unavailable: ' + ((err && err.message) || err), 'err');
  });

initFirmware();

// If a board was already granted permission (plugged in before or now),
// switch the Card panel to it without waiting for a click.
async function autoConnect() {
  if (!('serial' in navigator) || link.open) return;
  try {
    const ports = await navigator.serial.getPorts();
    if (!ports.length) return;
  } catch (e) { return; }
  await connectDevice(true);
}
if ('serial' in navigator) {
  navigator.serial.addEventListener('connect', () => setTimeout(autoConnect, 600));
  setTimeout(autoConnect, 1800);
}

// exposed for console use and automated checks
window.__rd = {
  state, addFiles, convertAll, downloadZip, loadFirmware, initFirmware,
  openBoard, flashBoard, parseTime, commitTrim, ffmpegCmd, video,
  link, connectDevice, refreshCard, uploadToCard, downloadJob,
};

if ($('btnReframeReset')) $('btnReframeReset').addEventListener('click', resetFraming);
