'use strict';
// 雾化器管理界面. 所有外部文字 (WiFi 名称等) 都用 textContent 写入, 不拼 HTML.

const $ = (id) => document.getElementById(id);
const POLL_MS = 1000;
const POLL_HIDDEN_MS = 5000;
const REQUEST_TIMEOUT_MS = 5000;
const TIMER_PRESETS = [0, 5, 10, 15, 30, 60, 120];
const LED_NAMES = {
  status: '状态指示', off: '关闭', solid: '单色常亮', breathe: '呼吸', rainbow: '彩虹',
  aurora: '极光', ocean: '海浪', candle: '烛光', sunset: '日落',
};
const STOP_TEXT = { none: '—', user: '手动关闭', timer: '定时结束', water: '缺水停机', fault: '驱动错误', auto: '自动暂停' };

let st = null;              // 最近一次 /api/status
let sysInfo = null;         // 最近一次 /api/system
let online = false;
let lastOkAt = 0;
let epoch = 0;              // 每次提交加一: 提交前发出的状态请求回来时作废
let polling = false;
let pollTimer = null;
const locks = new Set();    // 正在编辑或提交中的控件, 状态刷新时跳过
const homeCards = [];
const mistCards = [];
let ledModesBuilt = false;
let scanTimer = null;
let connectShown = 'idle';

// ---- 小工具 ----------------------------------------------------------------

function el(tag, cls, text) {
  const e = document.createElement(tag);
  if (cls) e.className = cls;
  if (text !== undefined) e.textContent = text;
  return e;
}
function setText(node, text) {
  if (node.textContent !== text) node.textContent = text;
}
function setChip(node, text, kind) {
  setText(node, text);
  const cls = 'state' + (kind && kind !== 'off' ? ' is-' + kind : '');
  if (node.className !== cls) node.className = cls;
}
// 顶部状态条: 图标后面的文字
function setBar(node, text, kind) {
  setText(node.lastElementChild, text);
  const cls = 'state' + (kind && kind !== 'ok' ? ' is-' + kind : '');
  if (node.className !== cls) node.className = cls;
}
function setTile(node, text, kind) {
  setText(node, text);
  const cls = 'tile-num' + (kind ? ' is-' + kind : '');
  if (node.className !== cls) node.className = cls;
}
function setHidden(node, hidden) {
  if (node.hidden !== hidden) node.hidden = hidden;
}
function fmtDuration(s) {
  s = Math.max(0, Math.floor(s));
  const d = Math.floor(s / 86400), h = Math.floor(s % 86400 / 3600), m = Math.floor(s % 3600 / 60);
  if (d) return d + ' 天 ' + h + ' 小时';
  if (h) return h + ' 小时 ' + m + ' 分';
  if (m) return m + ' 分 ' + (s % 60) + ' 秒';
  return s + ' 秒';
}
function fmtUptime(s) {
  const d = Math.floor(s / 86400);
  const p = (n) => String(n).padStart(2, '0');
  const t = p(Math.floor(s % 86400 / 3600)) + ':' + p(Math.floor(s % 3600 / 60)) + ':' + p(s % 60);
  return d ? d + ' 天 ' + t : t;
}
function fmtClock(s) {
  const h = Math.floor(s / 3600), m = Math.floor(s % 3600 / 60), x = s % 60;
  const mm = String(m).padStart(2, '0'), ss = String(x).padStart(2, '0');
  return h ? h + ':' + mm + ':' + ss : mm + ':' + ss;
}
function fmtBytes(n) {
  if (n === null || n === undefined) return '未知';
  if (n >= 1048576) return (n / 1048576).toFixed(n % 1048576 ? 2 : 0) + ' MB';
  if (n >= 1024) return (n / 1024).toFixed(1) + ' KB';
  return n + ' B';
}
function fmtKhz(hz) {
  return String(Math.round(hz) / 1000);
}
function fmtTimer(min) {
  if (!min) return '不定时';
  return min % 60 === 0 ? (min / 60) + ' 小时' : min + ' 分钟';
}
function rssiQuality(rssi) {
  if (rssi >= -55) return { bars: 4, text: '优' };
  if (rssi >= -65) return { bars: 3, text: '良' };
  if (rssi >= -75) return { bars: 2, text: '一般' };
  return { bars: 1, text: '弱' };
}
function utf8Length(text) {
  return new TextEncoder().encode(text).length;
}

let toastTimer = null;
function toast(text, isError) {
  const t = $('toast');
  t.textContent = text;
  t.className = 'toast' + (isError ? ' is-err' : '');
  t.hidden = false;
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => { t.hidden = true; }, isError ? 4500 : 2200);
}

let modalResolve = null;
function confirmDialog(title, text, okLabel) {
  $('modalTitle').textContent = title;
  $('modalText').textContent = text;
  $('modalOk').textContent = okLabel || '确定';
  $('modal').hidden = false;
  $('modalCancel').focus();
  return new Promise((resolve) => { modalResolve = resolve; });
}
function closeModal(result) {
  $('modal').hidden = true;
  if (modalResolve) {
    const r = modalResolve;
    modalResolve = null;
    r(result);
  }
}

// ---- 管理口令 --------------------------------------------------------------
// 仅升级固件时使用口令。

let adminKey = '';
try { adminKey = localStorage.getItem('adminKey') || ''; } catch (e) { /* 无痕模式: 只在本次生效 */ }

function storeKey(key) {
  adminKey = key;
  try {
    if (key) localStorage.setItem('adminKey', key);
    else localStorage.removeItem('adminKey');
  } catch (e) { /* 存不了就只在本次生效 */ }
}

let keyResolve = null;
function askKey(wrong) {
  $('keyText').textContent = wrong ? '口令不对, 请重新输入. 注意区分相似的字符.'
    : '升级固件需要口令. 用串口命令 admin 查看, 共 10 个字符.';
  $('keyText').className = wrong ? 'is-err' : '';
  $('keyInput').value = '';
  $('keyModal').hidden = false;
  $('keyInput').focus();
  return new Promise((resolve) => { keyResolve = resolve; });
}
function closeKeyModal(value) {
  $('keyModal').hidden = true;
  $('keyInput').value = '';
  if (keyResolve) {
    const r = keyResolve;
    keyResolve = null;
    r(value);
  }
}

// ---- 请求 ------------------------------------------------------------------

// 需要口令时弹窗询问, 输对了再重发原来的请求; 取消则按失败处理.
async function api(method, path, body) {
  let wrong = false;
  for (;;) {
    try {
      const data = await apiOnce(method, path, body);
      return data;
    } catch (e) {
      if (e.code !== 'auth_required' && e.code !== 'bad_key') throw e;
      if (e.code === 'bad_key' && adminKey) wrong = true;
      storeKey('');
      const key = await askKey(wrong);
      if (key === null) throw new Error('没有输入管理口令, 升级已取消');
      storeKey(key);
      wrong = true;
    }
  }
}

async function apiOnce(method, path, body) {
  const ctl = new AbortController();
  const timer = setTimeout(() => ctl.abort(), REQUEST_TIMEOUT_MS);
  try {
    const opt = { method, signal: ctl.signal, cache: 'no-store' };
    if (method === 'POST') {
      opt.headers = { 'Content-Type': 'application/json', 'X-Requested-With': 'wuhuaqi' };
      if (adminKey && path === '/api/auth/check') opt.headers['X-Admin-Key'] = adminKey;
      opt.body = JSON.stringify(body || {});
    }
    const res = await fetch(path, opt);
    let data = null;
    try { data = await res.json(); } catch (e) { /* 不是 JSON */ }
    if (!res.ok || !data || data.ok === false) {
      const err = new Error((data && data.message) || ('请求失败 (' + res.status + ')'));
      err.code = data && data.error;
      throw err;
    }
    return data;
  } catch (e) {
    if (e.name === 'AbortError') throw new Error('设备没有响应');
    if (e instanceof TypeError) throw new Error('连接不上设备');
    throw e;
  } finally {
    clearTimeout(timer);
  }
}

// 提交一次修改, 然后等读到修改后的实际状态才返回.
// 调用方在这之后才解除控件的锁定, 所以滑块不会先跳回旧值再跳到新值.
async function submit(path, body, okText) {
  epoch++;
  let result = null;
  try {
    result = await api('POST', path, body);
    if (okText) toast(okText);
  } catch (e) {
    toast(e.message, true);
  }
  try {
    const data = await apiOnce('GET', '/api/status');
    epoch++;                // 这之前发出的轮询结果作废
    st = data;
    lastOkAt = Date.now();
    setOnline(true);
    render();
  } catch (e) {
    epoch++;
    refreshNow();           // 读不到就交给轮询, 由它负责显示离线
  }
  return result;
}

function setOnline(isOnline) {
  online = isOnline;
  document.body.classList.toggle('stale', !isOnline);
  setChip($('footState'), isOnline ? '在线 · 自动刷新' : '离线 · 正在重试', isOnline ? 'ok' : 'danger');
  setHidden($('bnOffline'), isOnline || !st);
  if (!isOnline) {
    if (speed) resetMotor();
    if (st) {
      const ago = Math.round((Date.now() - lastOkAt) / 1000);
      setText($('bnOfflineText'), '下面是 ' + fmtDuration(ago) + '前的数据, 不是实时状态. 正在重试…');
    } else {
      setText($('devSub'), '连接不上设备, 正在重试…');
    }
  }
}

async function poll() {
  if (polling || otaBusy) return;     // 升级上传期间设备顾不上别的请求, 不去打扰
  polling = true;
  const startEpoch = epoch;
  let again = false;
  try {
    const data = await api('GET', '/api/status');
    if (startEpoch !== epoch) {
      again = true;           // 读取期间有修改提交, 这份可能是旧的
    } else {
      st = data;
      lastOkAt = Date.now();
      setOnline(true);
      render();
    }
  } catch (e) {
    setOnline(false);
  } finally {
    polling = false;
    clearTimeout(pollTimer);
    pollTimer = setTimeout(poll, again ? 0 : (document.hidden ? POLL_HIDDEN_MS : (st?.engine?.run && !$("page-mist").hidden && !st.engine.waiting ? 300 : POLL_MS)));
  }
}
function refreshNow() {
  clearTimeout(pollTimer);
  poll();
}

async function loadSystem() {
  try {
    sysInfo = await api('GET', '/api/system');
    renderSystem();
  } catch (e) { /* 下次再试; 在线状态由 poll 负责 */ }
}

// ---- 构建通道卡片 (只建一次) ------------------------------------------------

function buildHomeCard(c) {
  const card = el('article', 'card');
  const head = el('div', 'ch-head');
  const chip = el('span', 'state', '—');
  head.append(el('h2', '', c.name), chip);
  const rows = {};
  const table = (pairs) => {
    const kv = el('dl', 'kv');
    pairs.forEach(([key, label]) => {
      const dd = el('dd', '', '—');
      kv.append(el('dt', '', label), dd);
      rows[key] = dd;
    });
    return kv;
  };
  const bar = el('div', 'bar');
  const fill = el('i');
  bar.append(fill);
  card.append(head, el('div', 'ch-gpio', 'GPIO ' + c.gpio),
    table([['sw', '开关设定'], ['freq', '频率'], ['duty', '占空比'], ['power', '设定功率']]), bar,
    table([['timer', '定时时长'], ['remain', '剩余时间'], ['reason', '停机原因']]));
  $('homeChannels').append(card);
  return { card, chip, rows, bar, fill };
}

// 拖动过程中实时下发. 同一时刻只有一个请求在路上, 中间来不及发的值直接跳过, 只发最新的,
// 所以设备慢的时候也不会越积越多. bodyOf(v) 给出请求内容.
const LIVE_MS = 80;
function liveSender(path, bodyOf) {
  let next = null, running = null, used = false;
  const loop = async () => {
    while (next !== null) {
      const v = next;
      next = null;
      try {
        const r = await apiOnce('POST', path, bodyOf(v));
        if (r.channel && st) st.channels[r.channel.ch] = r.channel;
      } catch (e) {
        next = null;            // 先不打扰, 松手时的正式提交会给出原因
        return;
      }
      await new Promise((r) => setTimeout(r, LIVE_MS));
    }
  };
  return {
    push(v) {
      if (!st || !online) return;
      used = true;
      next = v;
      if (!running) running = loop().finally(() => { running = null; });
    },
    // 等路上的请求结束, 保证最终值最后到达. 返回这次拖动有没有发过.
    async stop() {
      next = null;
      if (running) await running;
      const was = used;
      used = false;
      return was;
    },
  };
}

// 滑块 + 数字框. current() 给出固件里的当前值 (界面单位), send(v) 提交, live 可省.
function bindPair(o) {
  const commit = async (value) => {
    const sent = o.live ? await o.live.stop() : false;
    if (!Number.isFinite(value) || value < o.min || value > o.max) {
      toast(o.label + '应在 ' + o.min + ' ~ ' + o.max + ' 之间', true);
      locks.delete(o.key);
      render();
      return;
    }
    if (value === o.current() && !sent) {
      locks.delete(o.key);
      render();
      return;
    }
    await o.send(value);          // 提交期间保持锁定, 旧状态不会盖掉新值
    locks.delete(o.key);
    render();
  };
  o.range.addEventListener('input', () => {
    locks.add(o.key);
    o.num.value = o.range.value;
    if (!o.live) return;
    o.live.push(Number(o.range.value));
    dragging.add(o.key);
    renderSave();
  });
  o.range.addEventListener('change', async () => {
    await commit(Number(o.range.value));
    dragging.delete(o.key);     // 提交完, 读到新状态后才离开"调节中", 不会先闪一下"已保存"
    renderSave();
  });
  o.num.addEventListener('focus', () => locks.add(o.key));
  o.num.addEventListener('input', () => locks.add(o.key));
  enterConfirms(o.num, () => commitNum());     // blur 已经提交过时, 这次会因为锁或 busy 而跳过
  // 离开输入框或按回车时提交. 两个事件可能先后都来, 第二次因为锁已释放而跳过.
  const commitNum = () => {
    if (!locks.has(o.key) || o.busy) return;
    o.busy = true;
    commit(o.num.value === '' ? NaN : o.round(Number(o.num.value))).finally(() => { o.busy = false; });
  };
  o.num.addEventListener('blur', commitNum);
  o.num.addEventListener('change', commitNum);
}

// 触屏上的滑块: 只有明显横着拖才改数值. 上下划是滚动页面, 点一下也不改.
// 手机上浏览器自带的滑块一碰就跳到手指的位置, 所以触屏时 (style.css 的 pointer: coarse)
// 滑块本身不接收触摸, 由外面这一层处理. 数值按拖动的距离变化, 从哪里按下都不会跳.
const DRAG_START_PX = 10;
function touchRange(range) {
  const wrap = el('div', 'range-wrap');
  range.replaceWith(wrap);
  wrap.append(range);
  // 用鼠标拖一圈又回到原来的值时, 浏览器不发 change, 这里补一个, 否则控件会一直锁着.
  let dirty = false;
  range.addEventListener('input', () => { dirty = true; });
  range.addEventListener('change', () => { dirty = false; });
  document.addEventListener('pointerup', () => {
    if (dirty && !g) setTimeout(() => { if (dirty) range.dispatchEvent(new Event('change', { bubbles: true })); }, 50);
  });
  let g = null;                 // 当前手势
  const set = (value) => {
    const old = range.value;
    range.value = value;        // 浏览器会按 min / max / step 取整
    if (range.value !== old) range.dispatchEvent(new Event('input', { bubbles: true }));
  };
  wrap.addEventListener('pointerdown', (e) => {
    if (e.target === range || !e.isPrimary || range.disabled || range.closest('.stale')) return;
    g = { id: e.pointerId, x: e.clientX, y: e.clientY, from: Number(range.value), drag: false };
  });
  wrap.addEventListener('pointermove', (e) => {
    if (!g || e.pointerId !== g.id) return;
    if (!g.drag) {
      const dx = Math.abs(e.clientX - g.x), dy = Math.abs(e.clientY - g.y);
      if (dy >= DRAG_START_PX && dy >= dx) { g = null; return; }     // 是在滚动页面
      if (dx < DRAG_START_PX || dx < dy * 1.5) return;
      g.drag = true;
      g.x = e.clientX;          // 从这里开始算距离, 数值不会突然跳一下
      try { wrap.setPointerCapture(e.pointerId); } catch (err) { /* 手指已经离开 */ }
    }
    const min = Number(range.min), max = Number(range.max);
    const width = Math.max(1, range.clientWidth - 26);                // 26 = 圆钮宽度
    set(Math.min(max, Math.max(min, g.from + (e.clientX - g.x) / width * (max - min))));
  });
  const finish = (e, cancelled) => {
    if (!g || e.pointerId !== g.id) return;
    const done = g;
    g = null;
    if (!done.drag) return;
    if (cancelled) set(done.from);          // 手势被系统打断: 恢复原值
    range.dispatchEvent(new Event('change', { bubbles: true }));
  };
  wrap.addEventListener('pointerup', (e) => finish(e, false));
  wrap.addEventListener('pointercancel', (e) => finish(e, true));
}

// 手机键盘右下角显示"完成"而不是"下一项", 按下就确认并收起键盘.
// confirm: 直接提交, 不只依赖 blur 事件.
function enterConfirms(input, confirm) {
  input.enterKeyHint = 'done';
  input.addEventListener('keydown', (e) => {
    if (e.key !== 'Enter') return;
    e.preventDefault();
    input.blur();
    if (confirm) confirm();
  });
}

// 一行: 左边名称, 右边可以直接输入的数值; 下面是整行宽的滑块.
function pairField(card, id, label, unit, min, max, step) {
  const field = el('div', 'field');
  const head = el('div', 'field-head');
  const left = el('div');
  const lab = el('label', '', label);
  const hint = el('small', '', '');
  left.append(lab, hint);
  const box = el('div', 'num-box');
  const num = el('input');
  num.type = 'number';
  num.inputMode = 'decimal';
  num.id = id;
  lab.htmlFor = id;
  box.append(num, el('span', '', unit));
  head.append(left, box);
  const range = el('input', 'range');
  range.type = 'range';
  range.setAttribute('aria-label', label);
  [range, num].forEach((x) => { x.min = min; x.max = max; x.step = step; });
  field.append(head, range);
  touchRange(range);
  card.append(field);
  return { range, num, hint };
}

function buildMistCard(c, limits) {
  const ch = c.ch;
  const card = el('article', 'card mist-row');
  const fold = el('details', 'mist-fold');
  fold.setAttribute('name', 'mist-channel');
  const head = el('summary');
  const stateB = el('span', 'mist-status');
  head.append(el('strong', '', '通道 ' + c.name), stateB);
  const sw = el('input', 'switch');
  sw.type = 'checkbox';
  sw.setAttribute('aria-label', c.name + ' 开关');
  const panel = el('div', 'mist-body');
  panel.append(el('div', 'ch-gpio', 'GPIO ' + c.gpio));
  fold.append(head, panel);
  card.append(fold, sw);

  const fMin = limits.freq_min_hz / 1000, fMax = limits.freq_max_hz / 1000;
  const freq = pairField(panel, 'freq' + ch, '频率', 'kHz', fMin, fMax, 0.1);
  const duty = pairField(panel, 'duty' + ch, '占空比', '%', limits.duty_min_pct, limits.duty_max_pct, 1);
  const power = pairField(panel, 'power' + ch, '功率', '%', 0, limits.power_max_pct, 1);

  const tField = el('div', 'field');
  const tLabel = el('label', '', '定时关闭');
  const tPair = el('div', 'pair pair-timer');
  const sel = el('select', 'input');
  sel.id = 'timer' + ch;
  tLabel.htmlFor = sel.id;
  TIMER_PRESETS.forEach((m) => {
    const opt = el('option', '', fmtTimer(m));
    opt.value = String(m);
    sel.append(opt);
  });
  const custom = el('option', '', '自定义…');
  custom.value = 'custom';
  sel.append(custom);
  const tNum = el('input', 'input');
  tNum.type = 'number';
  tNum.inputMode = 'numeric';
  tNum.min = 1;
  tNum.max = limits.timer_max_min;
  tNum.step = 1;
  tNum.placeholder = '分钟';
  tNum.setAttribute('aria-label', c.name + ' 自定义定时 (分钟)');
  tNum.hidden = true;
  tPair.append(tNum, sel);      // 数字框在前: 隐藏时样式让下拉框占满整行
  tField.append(tLabel, tPair);
  panel.append(tField);

  const foot = el('div', 'ch-foot');
  const remainB = el('b', '', '--:--');
  const reasonB = el('b', '', '—');
  const f1 = el('span', '', '剩余时间: ');
  f1.append(remainB);
  const f2 = el('span', '', '停机原因: ');
  f2.append(reasonB);
  foot.append(f1, f2);
  panel.append(foot);
  $('mistChannels').append(card);

  const cur = () => st.channels[ch];
  const send = (body, okText) => submit('/api/channel', Object.assign({ ch }, body), okText);

  sw.addEventListener('change', async () => {
    locks.add('sw' + ch);
    await send({ on: sw.checked });
    locks.delete('sw' + ch);
    render();
  });
  const live = (key, scale) => liveSender('/api/channel', (v) => ({ ch, [key]: Math.round(v * scale) }));
  bindPair({ key: 'freq' + ch, live: live('freq_hz', 1000), label: '频率', range: freq.range, num: freq.num, min: fMin, max: fMax,
    round: (v) => Math.round(v * 1000) / 1000, current: () => cur().freq_hz / 1000,
    send: (v) => send({ freq_hz: Math.round(v * 1000) }) });
  bindPair({ key: 'duty' + ch, live: live('duty_pct', 1), label: '占空比', range: duty.range, num: duty.num,
    min: limits.duty_min_pct, max: limits.duty_max_pct, round: Math.round,
    current: () => cur().duty_pct, send: (v) => send({ duty_pct: v }) });
  bindPair({ key: 'power' + ch, live: live('power_pct', 1), label: '功率', range: power.range, num: power.num,
    min: 0, max: limits.power_max_pct, round: Math.round,
    current: () => cur().power_pct, send: (v) => send({ power_pct: v }) });

  const timerKey = 'timer' + ch;
  const sendTimer = async (min) => {
    await send({ timer_min: min });
    locks.delete(timerKey);
    render();
  };
  sel.addEventListener('change', () => {
    locks.add(timerKey);
    if (sel.value === 'custom') {
      tNum.hidden = false;
      tNum.value = cur().timer_min || '';
      tNum.focus();
    } else {
      tNum.hidden = true;
      sendTimer(Number(sel.value));
    }
  });
  tNum.addEventListener('focus', () => locks.add(timerKey));
  enterConfirms(tNum);
  tNum.addEventListener('blur', () => {
    if (!locks.has(timerKey)) return;
    const v = Number(tNum.value);
    if (tNum.value === '' || !Number.isInteger(v) || v < 1 || v > limits.timer_max_min) {
      if (tNum.value !== '') toast('定时应为 1 ~ ' + limits.timer_max_min + ' 分钟的整数', true);
      locks.delete(timerKey);
      render();
      return;
    }
    if (v === cur().timer_min) {
      locks.delete(timerKey);
      render();
      return;
    }
    sendTimer(v);
  });

  return { card, sw, freq, duty, power, sel, tNum, stateB, remainB, reasonB };
}

function buildLedModes(modes) {
  const box = $('ledModes');
  modes.forEach((name) => {
    const b = el('button', 'btn', LED_NAMES[name] || name);
    b.type = 'button';
    b.dataset.mode = name;
    b.addEventListener('click', () => submit('/api/led', { mode: name }));
    box.append(b);
  });
  ledModesBuilt = true;
}

// ---- 渲染 ------------------------------------------------------------------

function stateInfo(c) {
  switch (c.state) {
    case 'running': return { text: '运行中', kind: 'ok' };
    case 'zero_power': return { text: '已开启, 功率为 0', kind: 'warn' };
    case 'resting': return { text: '自动运行, 暂停中', kind: 'warn' };
    case 'disabled': return { text: '未接雾化片', kind: 'off' };
    case 'blocked': return { text: '缺水, 禁止开启', kind: 'danger' };
    default: return { text: '已关闭', kind: 'off' };
  }
}

function setIfFree(key, input, value) {
  if (locks.has(key) || document.activeElement === input) return;
  const text = String(value);
  if (input.value !== text) input.value = text;
}

function renderChannels() {
  const blocked = st.water.blocked;
  st.channels.forEach((c, i) => {
    if (!homeCards[i]) homeCards[i] = buildHomeCard(c);
    if (!mistCards[i]) mistCards[i] = buildMistCard(c, st.limits);
    const info = stateInfo(c);
    const active = c.on || c.automatic;
    const remain = !active ? '--:--' : (c.remaining_s ? fmtClock(c.remaining_s) : '不定时');
    const reason = c.on ? '—' : (STOP_TEXT[c.stop_reason] || c.stop_reason);

    const h = homeCards[i];
    setChip(h.chip, info.text, info.kind);
    setText(h.rows.sw, c.on ? '开启' : '关闭');
    setText(h.rows.freq, fmtKhz(c.freq_actual_hz) + ' kHz');
    setText(h.rows.duty, c.duty_pct + ' %');
    setText(h.rows.power, c.power_pct + ' %');
    setText(h.rows.timer, fmtTimer(c.timer_min));
    setText(h.rows.remain, remain);
    setText(h.rows.reason, reason);
    h.fill.style.width = c.power_pct + '%';
    h.bar.classList.toggle('idle', c.state !== 'running');

    const m = mistCards[i];
    if (!c.enabled) m.card.querySelector('details').open = false;
    m.card.inert = !c.enabled;              // 没接雾化片的通道: 变灰, 不能操作
    m.card.classList.toggle('is-unused', !c.enabled);
    homeCards[i].card.classList.toggle('is-unused', !c.enabled);
    if (!locks.has('sw' + i)) {
      m.sw.checked = c.on;
      m.sw.disabled = blocked && !c.on;     // 缺水时不能开, 但已开的总能关
    }
    const khz = c.freq_hz / 1000;
    setIfFree('freq' + i, m.freq.range, khz);
    setIfFree('freq' + i, m.freq.num, khz);
    setText(m.freq.hint, '实际 ' + fmtKhz(c.freq_actual_hz) + ' kHz');
    setIfFree('duty' + i, m.duty.range, c.duty_pct);
    setIfFree('duty' + i, m.duty.num, c.duty_pct);
    setIfFree('power' + i, m.power.range, c.power_pct);
    setIfFree('power' + i, m.power.num, c.power_pct);
    setText(m.power.hint, c.power_pct === 0 ? '0% 时不输出' : '');
    if (!locks.has('timer' + i) && document.activeElement !== m.sel && document.activeElement !== m.tNum) {
      const preset = TIMER_PRESETS.includes(c.timer_min);
      m.sel.value = preset ? String(c.timer_min) : 'custom';
      setHidden(m.tNum, preset);
      if (!preset) m.tNum.value = c.timer_min;
    }
    setText(m.stateB, info.text);
    m.stateB.dataset.kind = info.kind;
    setText(m.remainB, remain);
    setText(m.reasonB, reason);
  });

  const total = st.channels.length;
  const wired = st.channels.filter((c) => c.enabled).length;
  const onCount = st.channels.filter((c) => c.on).length;
  const runCount = st.channels.filter((c) => c.state === 'running').length;
  setTile($('tRun'), runCount + ' / ' + total, blocked ? 'danger' : '');
  setText($('tRunSub'), blocked ? '缺水停机' : (onCount === runCount ? '当前运行' : '已开启 ' + onCount + ' 路') + ' · 已接 ' + wired + ' 路');
  setText($('mRun'), runCount + ' / ' + total);
  $('allOn').disabled = blocked || wired === 0;
}

function agoText(uptimeAtEvent) {
  const ago = Math.max(0, st.sys.uptime_s - uptimeAtEvent);
  return fmtDuration(ago) + '前 (上电后 ' + fmtDuration(uptimeAtEvent) + ')';
}

// 设备在参数停止变化 2 秒后才写入存储. 拖动期间还没到保存这一步, 所以显示"调节中".
const dragging = new Set();     // 正在拖动的通道参数
function renderSave() {
  if (st.save === 'error') setChip($('saveChip'), '保存失败', 'danger');
  else if (dragging.size) setChip($('saveChip'), '调节中', 'off');
  else if (st.save === 'pending') setChip($('saveChip'), '正在保存…', 'off');
  else setChip($('saveChip'), '参数已保存', 'ok');
}

function renderWater() {
  const w = st.water;
  setBar($('sbWater'), w.level_ok ? '水位正常' : '缺水', w.level_ok ? 'ok' : 'danger');
  setTile($('tWater'), w.level_ok ? '水位正常' : '缺水', w.level_ok ? 'ok' : 'danger');
  setText($('tWaterSub'), w.protection ? '缺水保护已启用' : '缺水保护已关闭');
  setChip($('wChip'), w.blocked ? '保护已触发' : (w.protection ? '正常' : '保护已关闭'),
    w.blocked ? 'danger' : (w.protection ? 'ok' : 'warn'));
  setText($('wLevel'), w.level_ok ? '有水' : '缺水或探头开路');
  setText($('wGuard'), w.protection ? '已启用' : '已关闭');
  setText($('wBlocked'), w.blocked ? '是' : '否');
  setText($('wCan'), w.can_start ? '允许' : '禁止 (缺水)');
  setText($('wLast'), w.last_trip_uptime_s === null ? '上电以来没有'
    : agoText(w.last_trip_uptime_s) + ', 共 ' + w.trip_count + ' 次');

  setHidden($('bnWater'), !w.blocked);
  setHidden($('bnGuard'), w.protection);
  setText($('bnGuardText'), (w.level_ok ? '' : '当前检测为缺水. ') +
    '无水运行会烧坏雾化片. 重启设备后保护会自动恢复.');
  if (!locks.has('guard')) $('guardSw').checked = w.protection;

  renderSave();
  setHidden($('bnSave'), st.save !== 'error' && !st.auto.save_failed);
}

function hexToRgb(hex) {
  const n = parseInt(hex.slice(1), 16);
  return [(n >> 16) & 255, (n >> 8) & 255, n & 255];
}
function rgbToHex(r, g, b) {
  return '#' + [r, g, b].map((v) => v.toString(16).padStart(2, '0')).join('').toUpperCase();
}

function renderLed() {
  const l = st.led;
  if (!ledModesBuilt) buildLedModes(l.modes);
  const name = LED_NAMES[l.mode] || l.mode;
  const pct = Math.round(l.brightness * 100 / l.brightness_max);

  setChip($('hLedOn'), l.alarm ? '缺水报警 (红闪)' : (l.on ? '已开启' : '已关闭'), l.alarm ? 'danger' : (l.on ? 'ok' : 'off'));
  setText($('hLedTitle'), 'WS2812' + (l.gpio !== undefined ? ' · GPIO' + l.gpio : ''));
  setText($('hLedMode'), name);
  setText($('hLedColor'), l.color);
  setText($('hLedBright'), pct + ' % (' + l.brightness + ' / ' + l.brightness_max + ')');
  const dot = $('hLedSwatch');
  dot.style.background = l.on ? l.color : '';
  dot.style.boxShadow = l.on ? '0 0 0 7px ' + l.color + '33, 0 0 18px ' + l.color + '88' : '';
  $('lSwatch').style.background = l.color;
  $('lSwatch').style.opacity = String(0.25 + 0.75 * l.brightness / l.brightness_max);
  setChip($('lChip'), l.alarm ? '缺水报警' : (l.on ? name : '已关闭'), l.alarm ? 'danger' : (l.on ? 'ok' : 'off'));
  setHidden($('lAlarm'), !l.alarm);
  document.querySelectorAll('#ledModes .btn').forEach((b) => {
    b.classList.toggle('active', b.dataset.mode === l.mode);
  });

  if (!locks.has('ledColor')) {
    const [r, g, b] = hexToRgb(l.color);
    setIfFree('ledColor', $('ledPicker'), l.color.toLowerCase());
    setIfFree('ledColor', $('ledHex'), l.color);
    setIfFree('ledColor', $('ledR'), r);
    setIfFree('ledColor', $('ledG'), g);
    setIfFree('ledColor', $('ledB'), b);
  }
  setIfFree('ledBright', $('ledBright'), pct);
  if (!locks.has('ledBright')) setText($('lBrightVal'), pct + ' %');
}

function isIp(text) {
  return /^\d{1,3}(\.\d{1,3}){3}$/.test(text);
}
function fillUrls(node, w) {
  const urls = [];
  if (w.ap_on) {
    urls.push('http://' + w.ap_domain);
    if (isIp(w.ap_ip)) urls.push('http://' + w.ap_ip);
  }
  if (w.sta_connected) {
    if (w.mdns_host) urls.push('http://' + w.mdns_host);
    if (isIp(w.sta_ip)) urls.push('http://' + w.sta_ip);
  }
  const key = urls.join(' ');
  if (node.dataset.key === key) return;
  node.dataset.key = key;
  node.textContent = urls.length ? '' : '—';
  urls.forEach((u) => {
    const a = el('a', '', u);
    a.href = u + '/';
    node.append(a);
  });
}

function renderWifi() {
  const w = st.wifi;
  let label = '未启动', kind = 'off';
  if (w.started) {
    if (w.sta_connected) { label = '已连接路由器'; kind = 'ok'; }
    else if (w.sta_configured) { label = '正在连接路由器'; kind = 'warn'; }
    else { label = '热点配网'; kind = 'warn'; }
  }
  setBar($('sbNet'), w.sta_connected ? 'WiFi 已连接' : label, kind);
  setTile($('tNet'), !w.started ? '未启动' : (w.sta_connected ? '已连接' : (w.sta_configured ? '连接中' : '热点配网')),
    w.sta_connected ? 'ok' : (w.started ? 'warn' : 'danger'));
  setText($('tNetSub'), w.started ? w.mode + ' 模式' : '—');
  setChip($('nChip'), label, kind);
  setChip($('netChip'), label, kind);
  setText($('devSub'), (sysInfo ? sysInfo.chip : 'ESP32-S3') + ' · 设备管理中心');

  const mode = w.started ? w.mode : '—';
  const ssid = w.sta_configured ? w.sta_ssid : '没有保存';
  const ip = w.sta_connected ? w.sta_ip : '—';
  let rssi = '—';
  if (w.sta_connected && w.rssi !== null) {
    rssi = w.rssi + ' dBm (' + rssiQuality(w.rssi).text + ')';
  }
  let ap = '已关闭';
  if (w.ap_on) {
    ap = w.ap_ssid + ', ' + w.ap_clients + ' 台设备';
    if (w.ap_off_in_s) ap += ', ' + w.ap_off_in_s + ' 秒后关闭';
  }
  let state = '没有保存的路由器';
  if (w.sta_connected) state = '已连接';
  else if (w.sta_configured) state = w.retry_in_s ? ('未连接, ' + w.retry_in_s + ' 秒后重试') : '正在连接…';

  setText($('nMode'), mode); setText($('pMode'), mode);
  setText($('nSsid'), ssid); setText($('pSsid'), ssid);
  const joined = w.sta_connected ? w.sta_ssid : '';
  setHidden($('joinedWifi'), !joined);
  setText($('joinedWifi'), '✓  ' + joined + ' · 已连接');
  const listKey = JSON.stringify([joined, w.saved_ssids]);
  if (listKey !== wifiListKey && nearby) renderScan(nearby);
  wifiListKey = listKey;
  if (!$('page-net').hidden && online && !autoScanned) {
    autoScanned = true;
    $('scanBtn').click();
  }
  setText($('pSaved'), (w.saved_ssids || []).join('、') || '暂无');
  setText($('nIp'), ip); setText($('pIp'), ip);
  setText($('nRssi'), rssi); setText($('pRssi'), rssi);
  setText($('nAp'), ap); setText($('pAp'), ap);
  setText($('pState'), state);
  fillUrls($('nUrls'), w);
  fillUrls($('pUrls'), w);
  $('wClear').disabled = !w.sta_configured;

  setChip($('keyChip'), adminKey ? '本浏览器已保存' : '尚未输入', adminKey ? 'ok' : 'warn');
  $('keyForget').disabled = !adminKey;

  // 配网结果
  const c = w.connect;
  const box = $('wResult');
  if (c.state === 'idle') {
    if (connectShown !== 'idle') box.hidden = true;
  } else if (c.state === 'connecting') {
    box.className = 'result is-warn';
    box.textContent = '正在连接 "' + c.ssid + '"… 设备会暂时离开原来的网络. 如果页面断开, 请连接热点 ' +
      w.ap_ssid + ' 后打开 http://' + w.ap_domain + ' 查看结果.';
    box.hidden = false;
  } else if (c.state === 'success') {
    box.className = 'result is-ok';
    let text = '已连接 "' + c.ssid + '", 配置已保存.';
    if (w.sta_connected && isIp(w.sta_ip)) {
      text += ' 新地址: http://' + w.sta_ip + (w.mdns_host ? ' 或 http://' + w.mdns_host : '') + '.';
    }
    if (w.ap_off_in_s) text += ' 热点将在 ' + w.ap_off_in_s + ' 秒后关闭, 请把手机接回路由器再用新地址访问.';
    box.textContent = text;
    box.hidden = false;
  } else {
    box.className = 'result is-danger';
    box.textContent = '连接 "' + c.ssid + '" 失败: ' + (c.message || '原因未知') +
      (c.reason > 0 ? ' (原因码 ' + c.reason + ')' : '') + '. 原来保存的配置没有改动.';
    box.hidden = false;
  }
  connectShown = c.state;
}

function renderSystem() {
  if (!sysInfo) return;
  const s = sysInfo;
  setText($('otaVer'), s.firmware);
  setText($('otaPart'), s.app_partition || '未知');
  if (!otaBusy) setChip($('otaChip'), s.ota_max_size ? '可以升级' : '不支持', s.ota_max_size ? 'ok' : 'off');
  setText($('sChip'), s.chip + ' (' + s.cores + ' 核, 版本 v' + Math.floor(s.chip_revision / 100) + '.' +
    (s.chip_revision % 100) + ')');
  setText($('sIdf'), s.idf);
  setText($('sFlash'), fmtBytes(s.flash_size));
  setText($('sPsram'), s.psram_size ? fmtBytes(s.psram_size) : '未检测到');
  setText($('otaProject'), s.project || '未知');
  const known = s.app_size !== null && s.app_partition_size !== null;
  const used = known ? s.app_size * 100 / s.app_partition_size : 0;
  setText($('otaSize'), s.app_size !== null ? fmtBytes(s.app_size) : '未知');
  setText($('otaCap'), s.app_partition_size !== null ? fmtBytes(s.app_partition_size) : '未知');
  $('otaUsed').style.width = used + '%';
  setText($('otaUsedText'), known ? '分区已用 ' + used.toFixed(1) + ' %' : '分区占用未知');
  setText($('sReset'), s.reset_reason);
}

function render() {
  renderMotor();
  if (!st) return;
  renderChannels();
  renderWater();
  renderLed();
  renderWifi();
  renderAuto();
  if (st.engine && st.engine.run) {
    for (const id of ['runHumidity','runCycle','swStart']) $(id).disabled=true;
  }
  // 运行时间和内存每秒随状态更新; 其余系统信息来自 /api/system.
  setText($('sUp'), fmtDuration(st.sys.uptime_s));
  setText($('tUp'), fmtUptime(st.sys.uptime_s));
  setText($('sHeap'), fmtBytes(st.sys.heap_free));
  setText($('sHeapMin'), fmtBytes(st.sys.heap_min_free));
  setText($('sPsramFree'), sysInfo && !sysInfo.psram_size ? '不适用' : fmtBytes(st.sys.psram_free));
}

// ---- 全局控件 --------------------------------------------------------------

async function setGuard(enabled) {
  if (!enabled) {
    const yes = await confirmDialog('关闭缺水保护?',
      '关闭后, 即使没有水也能开启雾化.\n无水运行会让雾化片干烧, 几秒钟就可能永久损坏.\n只在没有安装水位探头, 并且有人看守时才这样做. 重启设备后保护会自动恢复.',
      '仍要关闭');
    if (!yes) return false;
  }
  await submit('/api/water/protection', enabled ? { enabled: true } : { enabled: false, confirm: true },
    enabled ? '缺水保护已启用' : '缺水保护已关闭');
  return true;
}

function bindGlobal() {
  $('homeAllOff').addEventListener('click', () => submit('/api/channels/all', { on: false }, '已全部关闭'));
  $('allOff').addEventListener('click', () => submit('/api/channels/all', { on: false }, '已全部关闭'));
  $('allOn').addEventListener('click', () => submit('/api/channels/all', { on: true }, '已全部开启'));
  $('bnGuardBtn').addEventListener('click', () => setGuard(true));
  $('guardSw').addEventListener('change', async () => {
    locks.add('guard');
    await setGuard($('guardSw').checked);
    locks.delete('guard');
    render();
  });

  $('keyOk').addEventListener('click', () => {
    const v = $('keyInput').value.trim();
    if (v) closeKeyModal(v);
  });
  $('keyCancel').addEventListener('click', () => closeKeyModal(null));
  $('keyInput').addEventListener('keydown', (e) => {
    if (e.key === 'Enter') $('keyOk').click();
  });
  $('keyForget').addEventListener('click', () => {
    storeKey('');
    toast('已忘记口令');
    render();
  });

  $('modalOk').addEventListener('click', () => closeModal(true));
  $('modalCancel').addEventListener('click', () => closeModal(false));
  $('modal').addEventListener('click', (e) => { if (e.target === $('modal')) closeModal(false); });
  document.addEventListener('keydown', (e) => {
    if (e.key === 'Escape' && !$('modal').hidden) closeModal(false);
    if (e.key === 'Escape' && !$('keyModal').hidden) closeKeyModal(null);
  });
}

// ---- 自动运行 --------------------------------------------------------------

const MODE_TEXT = { off: '未启动', humidity: '恒湿', cycle: '循环喷雾', spray: '一直喷' };
const END_TEXT = { user: '手动停止', water: '缺水', channels: '各路都已关闭', limit: '连续喷 2 小时仍没达到目标湿度', schedule: '计划时间到' };
const PRESET_TEXT = ['睡眠', '日常', '强力'];
const DAY_TEXT = ['日', '一', '二', '三', '四', '五', '六'];
const autoUi = { built: false, slots: [], picks: [], presets: [], clean: [], fields: [] };
let logSeq = -1;
let logBusy = false;
let clockTried = false;

const isEnabled = (i) => (st.auto.channels >> i) & 1;
const hhmm = (min) => String(Math.floor(min / 60)).padStart(2, '0') + ':' + String(min % 60).padStart(2, '0');
function saveConfig(body) {
  return submit('/api/auto/config', body);
}

// 一项设置: 滑块 + 数字框, 松手后保存.
function configField(box, key, label, unit, min, max) {
  const f = pairField(box, 'cfg-' + key, label, unit, min, max, 1);
  bindPair({ key: 'cfg-' + key, label, range: f.range, num: f.num, min, max, round: Math.round,
    current: () => st.auto[key], send: (v) => saveConfig({ [key]: v }) });
  autoUi.fields.push({ key, f });
}

function buildSlot(i) {
  const root = el('div', 'slot');
  const head = el('div', 'slot-head');
  const on = el('input', 'switch');
  on.type = 'checkbox';
  on.setAttribute('aria-label', '启用计划 ' + (i + 1));
  head.append(el('span', '', '计划 ' + (i + 1)), on);
  const time = (label) => {
    const x = el('input', 'input');
    x.type = 'time';
    x.setAttribute('aria-label', label);
    return x;
  };
  const start = time('开始时间'), end = time('结束时间');
  const mode = el('select', 'input');
  mode.setAttribute('aria-label', '运行方式');
  ['humidity', 'cycle', 'spray'].forEach((m) => {
    const o = el('option', '', MODE_TEXT[m]);
    o.value = m;
    mode.append(o);
  });
  const days = el('div', 'picks');
  const dayBtns = DAY_TEXT.map((t, d) => {
    const b = el('button', 'pick', t);
    b.type = 'button';
    b.setAttribute('aria-label', '星期' + t);
    b.addEventListener('click', () => send({ days: st.auto.slots[i].days ^ (1 << d) }));
    days.append(b);
    return b;
  });
  const send = async (change) => {
    if (change.days === 0) { toast('至少选一天', true); return; }
    locks.add('slot' + i);
    await submit('/api/auto/schedule', Object.assign({ index: i }, st.auto.slots[i], change));
    locks.delete('slot' + i);
    render();
  };
  const toMin = (v) => Number(v.slice(0, 2)) * 60 + Number(v.slice(3, 5));
  on.addEventListener('change', () => send({ on: on.checked }));
  mode.addEventListener('change', () => send({ mode: mode.value }));
  [[start, 'start_min'], [end, 'end_min']].forEach(([x, key]) => {
    x.addEventListener('blur', () => {
      if (x.value && toMin(x.value) !== st.auto.slots[i][key]) send({ [key]: toMin(x.value) });
      else render();
    });
  });
  root.append(head, start, end, mode, days);
  $('slots').append(root);
  return { root, on, start, end, mode, dayBtns };
}

function buildAuto() {
  autoUi.built = true;
  const rh = $('cfgHumidity'), cy = $('cfgCycle');
  configField(rh, 'target_rh', '目标湿度', '%', 30, 80);
  configField(rh, 'hyst_rh', '回差', '%', 2, 10);
  configField(cy, 'cycle_on_min', '每次喷', '分钟', 1, 240);
  configField(cy, 'cycle_off_min', '每次停', '分钟', 1, 240);
  configField($('cleanCfg'), 'clean_hours', '提醒间隔', '小时', 0, 500);
  for (let i = 0; i < st.auto.slots.length; i++) autoUi.slots.push(buildSlot(i));

  st.channels.forEach((c, i) => {
    const b = el('button', 'pick', c.name);
    b.type = 'button';
    b.addEventListener('click', async () => {
      if (!isEnabled(i) && !await confirmDialog('启用 ' + c.name + '?',
        '确认 ' + c.name + ' 已经接好雾化片并且接触到水.\n没接雾化片就输出, 会损坏驱动板上的 MOS 管.', '已接好')) return;
      saveConfig({ channels: st.auto.channels ^ (1 << i) });
    });
    $('chPicks').append(b);
    autoUi.picks.push(b);

    const row = el('div', 'row');
    const used = el('span', '', '—');
    const done = el('button', 'btn btn-small', '已清洗');
    done.type = 'button';
    done.addEventListener('click', async () => {
      if (await confirmDialog(c.name + ' 已清洗?', '运行时长会从 0 重新累计.', '已清洗')) {
        submit('/api/cleaned', { ch: i }, c.name + ' 已重新计时');
      }
    });
    row.append(el('b', '', c.name), used, done);
    $('cleanRows').append(row);
    autoUi.clean.push({ row, used });

    const o = el('option', '', c.name);
    o.value = String(i);
    $('swCh').append(o);
  });

  PRESET_TEXT.forEach((name, i) => {
    const card = el('article', 'card');
    const desc = el('div');
    const row = el('div', 'btn-row');
    const start = el('button', 'btn btn-primary', '启动');
    const save = el('button', 'btn', '用当前参数覆盖');
    start.type = save.type = 'button';
    start.addEventListener('click', () => submit('/api/preset', { index: i, action: 'start' }, '已启动: ' + name));
    save.addEventListener('click', async () => {
      if (await confirmDialog('更新"' + name + '"?', '用各通道现在的占空比, 功率和定时覆盖它. 频率不包含在内.', '保存')) {
        submit('/api/preset', { index: i, action: 'save' }, '已保存到: ' + name);
      }
    });
    row.append(start, save);
    card.append(el('h2', '', name), desc, row);
    $('presets').append(card);
    autoUi.presets.push({ desc, start });
  });
}

function autoText(a) {
  if (a.mode === 'off') return { text: '未启动', kind: 'off' };
  const name = MODE_TEXT[a.mode];
  if (a.phase === 'no_sensor') return { text: name + ', 传感器断开, 已暂停', kind: 'danger' };
  return a.phase === 'misting' ? { text: name + ', 正在喷', kind: 'ok' }
    : { text: name + (a.mode === 'humidity' ? ', 湿度已够' : ', 间歇中'), kind: 'warn' };
}

function renderAuto() {
  const a = st.auto, s = st.sensor;
  if (!autoUi.built) buildAuto();
  const rh = s.valid ? s.rh_pct.toFixed(1) + ' %' : '未接';
  const temp = s.valid ? s.temp_c.toFixed(1) + ' °C' : '—';
  setTile($('tRh'), rh, s.valid ? '' : 'warn');
  setText($('tTemp'), s.valid ? '温度 ' + temp + ' · ' + s.model : '没有读到温湿度传感器');
  setText($('aRh'), rh);
  setText($('aTemp'), temp);

  const info = autoText(a);
  setTile($('tAuto'), MODE_TEXT[a.mode], a.mode === 'off' ? '' : info.kind);
  let sub = a.last_end !== 'none' ? '上次结束: ' + (END_TEXT[a.last_end] || a.last_end) : '每日计划' + (a.schedule_on ? '已打开' : '已关闭');
  if (a.mode === 'cycle') sub = (a.phase === 'misting' ? '再喷 ' : '再停 ') + fmtClock(a.phase_left_s);
  if (a.mode === 'humidity') sub = '目标 ' + a.target_rh + ' %';
  if (a.ends_in_s) sub += ' · ' + fmtDuration(a.ends_in_s) + '后结束';
  setText($('tAutoSub'), sub);
  setChip($('aChip'), info.text, info.kind);
  setText($('aInfo'), sub);
  const none = a.channels === 0;
  $('aStop').disabled = a.mode === 'off';
  setText($('runHumidity'), a.mode === 'humidity' ? '运行中' : '启动');
  setText($('runCycle'), a.mode === 'cycle' ? '运行中' : '启动');
  $('runHumidity').disabled = none || a.mode === 'humidity' || !s.valid || st.water.blocked;
  $('runCycle').disabled = none || a.mode === 'cycle' || st.water.blocked;
  setText($('noteHumidity'), s.valid ? '到 ' + a.target_rh + ' % 停, 降到 ' + (a.target_rh - a.hyst_rh) + ' % 再喷.'
    : '要先接好温湿度传感器才能启动.');
  autoUi.fields.forEach(({ key, f }) => {
    setIfFree('cfg-' + key, f.range, a[key]);
    setIfFree('cfg-' + key, f.num, a[key]);
  });

  // 每日计划
  const c = st.clock;
  if (!locks.has('sched')) $('schedSw').checked = a.schedule_on;
  setChip($('clkChip'), c.source === 'none' ? '设备还没有校时, 计划不会启动'
    : '设备时间 ' + new Date(c.epoch * 1000).toLocaleTimeString('zh-CN', { timeZone: 'Asia/Shanghai', hour12: false }) +
      (c.source === 'network' ? ' (网络校时)' : ' (手机校时)'), c.source === 'none' ? 'warn' : 'ok');
  setHidden($('clkBtn'), c.source === 'network');
  a.slots.forEach((x, i) => {
    const u = autoUi.slots[i];
    if (locks.has('slot' + i)) return;
    u.on.checked = x.on;
    u.root.classList.toggle('is-off', !x.on);
    setIfFree('slot' + i, u.start, hhmm(x.start_min));
    setIfFree('slot' + i, u.end, hhmm(x.end_min));
    setIfFree('slot' + i, u.mode, x.mode);
    u.dayBtns.forEach((b, d) => b.classList.toggle('active', !!(x.days & (1 << d))));
  });
  // 无网络时用手机时间校时。
  if (c.source === 'none' && !clockTried && st.sys.uptime_s > 20) {
    clockTried = true;
    apiOnce('POST', '/api/clock', { epoch: Math.round(Date.now() / 1000) }).catch(() => {});
  }

  // 雾化页: 启用的通道, 一键模式, 扫频, 清洗
  autoUi.picks.forEach((b, i) => {
    b.classList.toggle('active', !!isEnabled(i));
    b.setAttribute('aria-pressed', String(!!isEnabled(i)));
  });
  autoUi.presets.forEach((u, i) => {
    const lines = a.presets[i].map((p, ch) => ({ p, ch })).filter((x) => isEnabled(x.ch)).map(({ p, ch }) =>
      st.channels[ch].name + ': 功率 ' + p.power_pct + ' %' + (p.duty_pct ? ', 占空比 ' + p.duty_pct + ' %' : '') +
      ', ' + fmtTimer(p.timer_min));
    const key = lines.join('|');
    if (u.desc.dataset.key !== key) {
      u.desc.dataset.key = key;
      u.desc.replaceChildren(...(lines.length ? lines : ['没有启用的通道']).map((t) => el('p', 'note', t)));
    }
    u.start.disabled = none || st.water.blocked;
  });
  const sw = a.sweep;
  setHidden($('swForm'), sw.active);
  if (sw.active && $('swRun').hidden) $('sweepFold').open = true;
  setHidden($('swRun'), !sw.active);
  setChip($('swChip'), sw.active ? '正在扫 ' + st.channels[sw.ch].name : '未开始', sw.active ? 'ok' : 'off');
  if (sw.active) {
    setText($('swFreq'), fmtKhz(sw.freq_hz) + ' kHz');
    $('swFill').style.width = (sw.freq_hz - sw.from_hz) * 100 / (sw.to_hz - sw.from_hz) + '%';
  }
  Array.from($('swCh').options).forEach((o, i) => { o.disabled = o.hidden = !isEnabled(i); });
  if ($('swCh').selectedOptions[0] && $('swCh').selectedOptions[0].disabled && !none) {
    $('swCh').value = String(st.channels.findIndex((x, i) => isEnabled(i)));
  }
  $('swStart').disabled = none || st.water.blocked || a.mode !== 'off';

  const due = [];
  autoUi.clean.forEach((u, i) => {
    const hours = a.used_s[i] / 3600;
    const over = !!isEnabled(i) && a.clean_hours > 0 && hours >= a.clean_hours;
    if (over) due.push(st.channels[i].name);
    setHidden(u.row, !isEnabled(i));
    setText(u.used, '已运行 ' + hours.toFixed(1) + ' 小时');
    u.used.classList.toggle('due', over);
  });
  setHidden($('bnClean'), !due.length);
  setText($('bnCleanText'), due.join(', ') + ' 运行已超过 ' + a.clean_hours + ' 小时. 清洗后在雾化控制页点"已清洗".');

  if (!$('page-auto').hidden && st.event_seq !== logSeq) loadLog();
}

const LOG_TEXT = {
  boot: (e) => '设备启动: ' + e.detail,
  on: (e) => 'P' + (e.ch + 1) + (e.arg ? ' 自动打开' : ' 打开'),
  off: (e) => 'P' + (e.ch + 1) + ' 停止: ' + (STOP_TEXT[e.detail] || e.detail),
  guard: (e) => '缺水保护' + (e.arg ? '已启用' : '已关闭'),
  auto_start: (e) => '自动运行开始: ' + (MODE_TEXT[e.detail] || e.detail),
  auto_end: (e) => '自动运行结束: ' + (END_TEXT[e.detail] || e.detail),
  sensor: (e) => '温湿度传感器' + (e.arg ? '已接上' : '断开'),
  schedule_skip: (e) => '计划 ' + (e.arg + 1) + ' 跳过: 条件不满足或已在运行',
  preset: (e) => '一键模式: ' + (PRESET_TEXT[e.arg] || e.arg),
  cleaned: (e) => 'P' + (e.ch + 1) + ' 标记为已清洗',
};
async function loadLog() {
  if (logBusy) return;
  logBusy = true;
  try {
    const data = await apiOnce('GET', '/api/events');
    logSeq = data.events.length ? data.events[0].seq : 0;
    const rows = data.events.map((e) => {
      const row = el('div', 'log-row');
      const text = LOG_TEXT[e.type] ? LOG_TEXT[e.type](e) : e.type;
      // 有实际时间就显示几点, 没有就显示上电后多久.
      const when = st.clock.epoch ? new Date((st.clock.epoch - st.sys.uptime_s + e.uptime_s) * 1000)
        .toLocaleString('zh-CN', { timeZone: 'Asia/Shanghai', hour12: false, month: '2-digit', day: '2-digit',
          hour: '2-digit', minute: '2-digit', second: '2-digit' }) : '上电后 ' + fmtUptime(e.uptime_s);
      row.append(el('span', '', text), el('time', '', when));
      return row;
    });
    $('log').replaceChildren(...(rows.length ? rows : [el('p', 'note', '还没有记录')]));
  } catch (e) { /* 下次状态刷新时再试 */ } finally {
    logBusy = false;
  }
}

function bindAuto() {
  const run = (mode, text) => submit('/api/auto/run', { mode }, text);
  $('runHumidity').addEventListener('click', () => run('humidity', '恒湿已启动'));
  $('runCycle').addEventListener('click', () => run('cycle', '循环喷雾已启动'));
  $('aStop').addEventListener('click', () => run('off', '自动运行已停止'));
  $('schedSw').addEventListener('change', async () => {
    locks.add('sched');
    await submit('/api/auto/schedule', { enabled: $('schedSw').checked });
    locks.delete('sched');
    render();
  });
  $('clkBtn').addEventListener('click', () =>
    submit('/api/clock', { epoch: Math.round(Date.now() / 1000) }, '已校时'));
  ['swFrom', 'swTo', 'swStep', 'swDwell'].forEach((id) => enterConfirms($(id)));
  $('swStart').addEventListener('click', () => {
    const hz = (id) => Math.round(Number($(id).value) * 1000);
    const from = hz('swFrom'), to = hz('swTo'), step = hz('swStep'), dwell = hz('swDwell');
    if (!(from >= 90000 && to <= 200000 && from < to)) { toast('频率范围应在 90 ~ 200 kHz, 且从小到大', true); return; }
    if (!(step >= 100 && step <= 5000 && (to - from) / step <= 120)) { toast('每次加 0.1 ~ 5 kHz, 总共不超过 120 步', true); return; }
    if (!(dwell >= 1000 && dwell <= 10000)) { toast('停留时间应为 1 ~ 10 秒', true); return; }
    submit('/api/sweep', { action: 'start', ch: Number($('swCh').value), from_hz: from, to_hz: to, step_hz: step, dwell_ms: dwell });
  });
  $('swMark').addEventListener('click', () => submit('/api/sweep', { action: 'mark' }, '已保存这个频率'));
  $('swStop').addEventListener('click', () => submit('/api/sweep', { action: 'stop' }));
}

// ---- 灯光 ------------------------------------------------------------------

function bindLed() {
  const liveColor = liveSender('/api/led', (v) => ({ color: v.toUpperCase() }));
  const rawBright = (v) => Math.round(Number(v) * st.led.brightness_max / 100);   // 网页用百分比, 固件用 0~255
  const liveBright = liveSender('/api/led', (v) => ({ brightness: rawBright(v) }));
  const sendColor = async (hex) => {
    const sent = await liveColor.stop();
    if (st && (sent || hex.toUpperCase() !== st.led.color.toUpperCase())) {
      await submit('/api/led', { color: hex.toUpperCase() });
    }
    locks.delete('ledColor');
    render();
  };
  const picker = $('ledPicker'), hex = $('ledHex');
  const rgb = [$('ledR'), $('ledG'), $('ledB')];

  picker.addEventListener('input', () => {
    locks.add('ledColor');
    hex.value = picker.value.toUpperCase();
    hexToRgb(picker.value).forEach((v, i) => { rgb[i].value = v; });
    $('lSwatch').style.background = picker.value;
    liveColor.push(picker.value);
  });
  picker.addEventListener('change', () => sendColor(picker.value));

  hex.addEventListener('focus', () => locks.add('ledColor'));
  enterConfirms(hex);
  hex.addEventListener('blur', () => {
    let v = hex.value.trim();
    if (v && v[0] !== '#') v = '#' + v;
    if (!/^#[0-9a-fA-F]{6}$/.test(v)) {
      if (v) toast('颜色应为 #RRGGBB, 例如 #20A0FF', true);
      locks.delete('ledColor');
      render();
      return;
    }
    sendColor(v);
  });

  rgb.forEach((input) => {
    input.addEventListener('focus', () => locks.add('ledColor'));
    enterConfirms(input);
    input.addEventListener('blur', () => {
      // 焦点在三个框之间移动时不提交, 全部离开后一起提交.
      setTimeout(() => {
        if (rgb.includes(document.activeElement)) return;
        const vals = rgb.map((x) => Number(x.value));
        if (rgb.some((x) => x.value === '') || vals.some((v) => !Number.isInteger(v) || v < 0 || v > 255)) {
          toast('RGB 每项应为 0 ~ 255 的整数', true);
          locks.delete('ledColor');
          render();
          return;
        }
        sendColor(rgbToHex(vals[0], vals[1], vals[2]));
      }, 0);
    });
  });

  const bright = $('ledBright');
  touchRange(bright);
  bright.addEventListener('input', () => {
    locks.add('ledBright');
    $('lBrightVal').textContent = bright.value + ' %';
    liveBright.push(bright.value);
  });
  bright.addEventListener('change', async () => {
    const sent = await liveBright.stop();
    const raw = rawBright(bright.value);
    if (sent || raw !== st.led.brightness) await submit('/api/led', { brightness: raw });
    locks.delete('ledBright');
    render();
  });
}

// ---- 网络 ------------------------------------------------------------------

let nearby = null;
let wifiListKey = '';
let autoScanned = false;

function openWifi(ap) {
  $('wifiTitle').textContent = ap ? '加入 ' + ap.ssid : '添加其他网络';
  $('wSsid').value = ap ? ap.ssid : '';
  $('wSsid').closest('.field').hidden = !!ap;
  $('wPass').closest('.field').hidden = !!ap && !ap.secure;
  $('wPass').value = '';
  $('wPass').type = 'password';
  $('wPassShow').textContent = '显示';
  $('wifiModal').hidden = false;
  $(ap ? (ap.secure ? 'wPass' : 'wConnect') : 'wSsid').focus();
}

function closeWifi() {
  $('wifiModal').hidden = true;
  $('wPass').value = '';
}

function renderScan(data) {
  nearby = data;
  const w = st ? st.wifi : {};
  const saved = w.saved_ssids || [];

  const list = $('scanList');
  list.textContent = '';
  if (data.state === 'scanning') {
    list.append(el('p', 'note', '正在扫描…'));
    return;
  }
  if (data.state === 'failed') {
    list.append(el('p', 'note', '扫描失败, 请稍后再试.'));
    return;
  }
  const networks = data.results.filter(a => !w.sta_connected || a.ssid !== w.sta_ssid).sort((a,b) => b.rssi - a.rssi);
  if (!networks.length) {
    list.append(el('p', 'note', '没有发现其他网络'));
    return;
  }
  networks.forEach((ap) => {
    const item = el('button', 'scan-item');
    item.type = 'button';
    const bars = el('span', 'bars');
    const q = rssiQuality(ap.rssi);
    for (let i = 0; i < 4; i++) bars.append(el('i', i < q.bars ? 'on' : ''));
    bars.title = ap.rssi + ' dBm';
    const meta = el('span', 'scan-meta', ap.auth + ' · ' + ap.rssi + ' dBm');
    if (ap.secure) {
      const svg = document.createElementNS('http://www.w3.org/2000/svg', 'svg');
      const use = document.createElementNS('http://www.w3.org/2000/svg', 'use');
      svg.setAttribute('class', 'ico');
      use.setAttribute('href', '#i-lock');
      svg.append(use);
      meta.prepend(svg);
    }
    const known = saved.includes(ap.ssid);
    const label = el('span', 'scan-name', ap.ssid);
    label.append(el('small', 'wifi-sub', known ? '已保存' : ap.secure ? '需要密码' : '开放网络'));
    item.append(bars, label, meta);
    item.addEventListener('click', async () => {
      if (!known) return openWifi(ap);
      item.disabled = true;
      await submit('/api/wifi/connect', { ssid: ap.ssid, saved: true }, '正在连接 ' + ap.ssid);
      item.disabled = false;
    });
    list.append(item);
  });
}

async function pollScan(deadline) {
  clearTimeout(scanTimer);
  let data;
  try {
    data = await api('GET', '/api/wifi/scan/results');
  } catch (e) {
    data = { state: 'scanning', results: [] };
  }
  if (data.state === 'scanning' && Date.now() < deadline) {
    renderScan(data);
    scanTimer = setTimeout(() => pollScan(deadline), 1000);
    return;
  }
  if (data.state === 'scanning') data = { state: 'failed', results: [] };
  renderScan(data);
  $('scanBtn').disabled = false;
}

function bindNet() {
  $('wifiOther').onclick = () => openWifi(null);
  $('wifiCancel').onclick = closeWifi;
  document.addEventListener('keydown', e => {
    if (!$('wifiModal').hidden && e.key === 'Escape') closeWifi();
  });
  $('wPass').onkeydown = e => { if (e.key === 'Enter') $('wConnect').click(); };
  $('scanBtn').addEventListener('click', async () => {
    $('scanBtn').disabled = true;
    renderScan({ state: 'scanning', results: [] });
    try {
      await api('POST', '/api/wifi/scan', {});
      pollScan(Date.now() + 20000);
    } catch (e) {
      toast(e.message, true);
      renderScan({ state: 'failed', results: [] });
      $('scanBtn').disabled = false;
    }
  });

  $('wPassShow').addEventListener('click', () => {
    const show = $('wPass').type === 'password';
    $('wPass').type = show ? 'text' : 'password';
    $('wPassShow').textContent = show ? '隐藏' : '显示';
  });

  $('wConnect').addEventListener('click', async () => {
    const ssid = $('wSsid').value;
    const pass = $('wPass').value;
    const ssidLen = utf8Length(ssid);
    if (ssidLen < 1 || ssidLen > 32) {
      toast('请输入 WiFi 名称 (最长 32 字节)', true);
      return;
    }
    if ($('wSsid').closest('.field').hidden && !$('wPass').closest('.field').hidden && !pass) {
      toast('请输入密码', true);
      return;
    }
    const hexKey = /^[0-9a-fA-F]{64}$/.test(pass);
    if (pass.length !== 0 && !hexKey && (pass.length < 8 || pass.length > 63)) {
      toast('密码应为 8 ~ 63 个字符; 没有密码的 WiFi 请留空', true);
      return;
    }
    $('wConnect').disabled = true;
    const ok = await submit('/api/wifi/connect', { ssid, password: pass }, '已开始连接');
    $('wConnect').disabled = false;
    if (ok) {
      closeWifi();
      $('wPass').value = '';
      $('wPass').type = 'password';
      $('wPassShow').textContent = '显示';
    }
  });

  $('wClear').addEventListener('click', async () => {
    const yes = await confirmDialog('清除已保存的 WiFi?',
      '将删除全部已保存的 WiFi。设备会断开路由器并回到热点配网模式, 需要连接热点 ' + (st ? st.wifi.ap_ssid : '') +
      ' 才能继续访问.\n雾化参数和灯光设置不受影响.', '清除');
    if (yes) submit('/api/wifi/clear', { confirm: true }, '已清除 WiFi');
  });
}

// ---- 页面切换和主题 --------------------------------------------------------

// ---- 无线升级 --------------------------------------------------------------

let otaBusy = false;

function otaResult(text, kind) {
  const box = $('otaResult');
  box.hidden = !text;
  box.textContent = text || '';
  box.className = 'result' + (kind ? ' is-' + kind : '');
}
// 上传占 0 ~ 90 %, 按实际传出的字节算; 校验和重启占最后 10 %, 设备不报告这两步的进度, 只标阶段.
const OTA_UPLOAD_PCT = 90;
// 显示的进度最快每秒走 OTA_BAR_SPEED %: 传得很快时也能看清过程, 而不是一眨眼跳到头.
// 只会比实际慢, 不会比实际快; 上传本来就慢时没有影响.
const OTA_BAR_SPEED = 25;
let otaShown = 0;               // 现在显示的百分比
let otaTarget = null;           // 实际进度 { pct, stage, sub }
let otaTimer = 0;
function otaDraw() {
  const t = otaTarget;
  otaShown = Math.min(t.pct, otaShown + OTA_BAR_SPEED * 0.05);
  const pct = Math.floor(otaShown);
  $('otaFill').style.width = otaShown + '%';
  $('otaTrack').setAttribute('aria-valuenow', pct);
  $('otaTrack').className = 'prog-track' + (pct === 100 ? ' is-ok' : '');
  setText($('otaPct'), pct + ' %');
  // 进度条还没走完上传这一段时, 不提前换成后面阶段的文字.
  if (t.pct < OTA_UPLOAD_PCT || otaShown >= OTA_UPLOAD_PCT) {
    setText($('otaStage'), t.stage);
    setText($('otaSub'), t.sub || '');
  }
}
function otaProgress(pct, stage, sub) {
  clearInterval(otaTimer);
  $('otaBar').hidden = pct === null;
  if (pct === null || pct === 0) otaShown = 0;
  if (pct === null) return;
  otaTarget = { pct, stage, sub };
  otaDraw();
  otaTimer = setInterval(() => {
    otaDraw();
    if (otaShown >= otaTarget.pct) clearInterval(otaTimer);
  }, 50);
}

// 用 XMLHttpRequest 是因为它能报告上传进度. 请求体就是文件本身.
function otaUpload(file) {
  return new Promise((resolve, reject) => {
    const xhr = new XMLHttpRequest();
    xhr.open('POST', '/api/ota');
    xhr.setRequestHeader('Content-Type', 'application/octet-stream');
    xhr.setRequestHeader('X-Requested-With', 'wuhuaqi');
    if (adminKey) xhr.setRequestHeader('X-Admin-Key', adminKey);
    xhr.timeout = 180000;
    xhr.upload.onprogress = (e) => {
      if (!e.lengthComputable) return;
      if (e.loaded >= e.total) otaProgress(OTA_UPLOAD_PCT, '第 2 步: 设备正在校验', '文件大小 ' + fmtBytes(file.size));
      else otaProgress(Math.floor(e.loaded * OTA_UPLOAD_PCT / e.total), '第 1 步: 上传固件',
        '文件大小 ' + fmtBytes(file.size));
    };
    xhr.onload = () => {
      let data = null;
      try { data = JSON.parse(xhr.responseText); } catch (e) { /* 不是 JSON */ }
      if (xhr.status === 200 && data && data.ok) resolve(data);
      else reject(new Error((data && data.message) || ('升级失败 (' + xhr.status + ')')));
    };
    xhr.onerror = () => reject(new Error('上传中断. 设备拒绝了这个文件, 或者网络断开'));
    xhr.ontimeout = () => reject(new Error('上传超时'));
    xhr.send(file);
  });
}

// 等设备重启回来. 返回新的 /api/system, 等不到返回 null.
async function otaWaitReboot() {
  const deadline = Date.now() + 90000;
  await new Promise((r) => setTimeout(r, 4000));
  while (Date.now() < deadline) {
    try {
      return await apiOnce('GET', '/api/system');
    } catch (e) {
      await new Promise((r) => setTimeout(r, 2000));
    }
  }
  return null;
}

async function otaStart() {
  const file = $('otaFile').files[0];
  if (!file || otaBusy) return;
  const max = sysInfo && sysInfo.ota_max_size;
  if (!max) { otaResult('设备不支持无线升级', 'danger'); return; }
  if (file.size > max) { otaResult('文件比应用分区还大 (' + fmtBytes(file.size) + ' / ' + fmtBytes(max) + ')', 'danger'); return; }
  if (file.size < 65536) { otaResult('文件太小, 不是固件', 'danger'); return; }
  const head = new Uint8Array(await file.slice(0, 1).arrayBuffer());
  if (head[0] !== 0xE9) { otaResult('这不是 ESP 固件文件. 请选 build 目录下的 espidf_atomizer.bin', 'danger'); return; }

  const ok = await confirmDialog('升级固件',
    '文件: ' + file.name + ' (' + fmtBytes(file.size) + ')\n当前版本: ' + (sysInfo.firmware || '未知') +
    '\n\n四路雾化会关闭, 设备会重启. 升级过程中不要断电.', '开始升级');
  if (!ok) return;
  // 先用一个小请求确认口令: 口令不对时在这里就问, 不用等整个文件传完才知道.
  try {
    await api('POST', '/api/auth/check', {});
  } catch (e) {
    otaResult(e.message, 'danger');
    return;
  }

  otaBusy = true;
  const before = sysInfo.firmware;
  $('otaBtn').disabled = true;
  $('otaFile').disabled = true;
  setChip($('otaChip'), '正在上传', 'warn');
  otaResult('正在上传, 请不要关闭页面或断电…', 'warn');
  otaProgress(0, '第 1 步: 上传固件', '文件大小 ' + fmtBytes(file.size));
  try {
    await otaUpload(file);
    otaProgress(95, '第 3 步: 设备正在重启', '约需 10 ~ 30 秒');
    setChip($('otaChip'), '正在重启', 'warn');
    otaResult('固件已写入并校验通过, 设备正在重启…', 'warn');
    const info = await otaWaitReboot();
    if (!info) {
      otaResult('设备重启后一直连不上. 如果它换了 IP 地址, 请用新地址重新打开页面.', 'danger');
      setChip($('otaChip'), '连不上', 'danger');
    } else {
      otaResult('升级完成: ' + before + ' → ' + info.firmware + '. 页面即将刷新.', 'ok');
      setChip($('otaChip'), '升级完成', 'ok');
      otaProgress(100, '升级完成', before + ' → ' + info.firmware);
      setTimeout(() => location.reload(), 2500);     // 网页文件也在固件里, 要重新加载
      return;
    }
  } catch (e) {
    otaResult(e.message + '. 原固件没有受影响.', 'danger');
    setChip($('otaChip'), '升级失败', 'danger');
    otaProgress(null);
  }
  otaBusy = false;
  $('otaFile').disabled = false;
  $('otaBtn').disabled = !$('otaFile').files.length;
  poll();
}

$('otaFile').addEventListener('change', () => {
  $('otaBtn').disabled = otaBusy || !$('otaFile').files.length;
  otaResult('', '');
});
$('otaBtn').addEventListener('click', otaStart);

// 把文件拖进卡片等于选择它, 仍然要点"上传并升级"才开始.
// 拖到页面其他地方时什么也不做: 否则浏览器会离开本页去打开这个文件.
function bindOtaDrop() {
  const card = $('otaCard');
  const inside = (e) => card.contains(e.target);
  const hasFile = (e) => e.dataTransfer && Array.from(e.dataTransfer.types).includes('Files');
  document.addEventListener('dragover', (e) => {
    if (!hasFile(e)) return;
    e.preventDefault();
    const ok = inside(e) && !otaBusy;
    e.dataTransfer.dropEffect = ok ? 'copy' : 'none';
    card.classList.toggle('is-drop', ok);
  });
  document.addEventListener('dragleave', (e) => {
    if (!e.relatedTarget) card.classList.remove('is-drop');     // 拖出了窗口
  });
  document.addEventListener('drop', (e) => {
    if (!hasFile(e)) return;
    e.preventDefault();
    card.classList.remove('is-drop');
    if (!inside(e) || otaBusy) return;
    if (e.dataTransfer.files.length !== 1) { toast('一次只能拖入一个文件', true); return; }
    $('otaFile').files = e.dataTransfer.files;
    $('otaFile').dispatchEvent(new Event('change'));
  });
}
bindOtaDrop();

const PAGES = ['home', 'mist', 'auto', 'light', 'net', 'ota'];
// 切换标签不往浏览器历史里加记录: 否则每点一次标签就多一步"返回",
// 手机上一个横向滑动手势就会被带回上一个标签页.
document.querySelectorAll('#tabs a').forEach((a) => {
  a.addEventListener('click', (e) => {
    e.preventDefault();
    location.replace('#' + a.dataset.page);
  });
});
function showPage() {
  const name = PAGES.includes(location.hash.slice(1)) ? location.hash.slice(1) : 'home';
  if (name !== 'net') autoScanned = false;
  PAGES.forEach((p) => { $('page-' + p).hidden = p !== name; });
  $('statusbar').hidden = name === 'home';      // 总览页自己有水位和网络的大字
  document.querySelectorAll('#tabs a').forEach((a) => {
    a.classList.toggle('active', a.dataset.page === name);
  });
  window.scrollTo(0, 0);
  if (st) render();
}

const THEMES = ['auto', 'light', 'dark'];
const THEME_TEXT = { auto: '跟随系统', light: '浅色', dark: '深色' };
function readTheme() {
  try {
    const t = localStorage.getItem('theme');
    return THEMES.includes(t) ? t : 'auto';
  } catch (e) {
    return 'auto';
  }
}
function applyTheme(theme) {
  if (theme === 'auto') document.documentElement.removeAttribute('data-theme');
  else document.documentElement.setAttribute('data-theme', theme);
  $('themeBtn').title = '主题: ' + THEME_TEXT[theme];
  $('themeBtn').setAttribute('aria-label', '切换主题, 当前' + THEME_TEXT[theme]);
}
function bindTheme() {
  let theme = readTheme();
  applyTheme(theme);
  $('themeBtn').addEventListener('click', () => {
    theme = THEMES[(THEMES.indexOf(theme) + 1) % THEMES.length];
    try { localStorage.setItem('theme', theme); } catch (e) { /* 无痕模式: 只在本次生效 */ }
    applyTheme(theme);
    toast('主题: ' + THEME_TEXT[theme]);
  });
}

// 四缸引擎。浏览器仅显示相位和发送油门，不负责 PWM 时序。
const order = [0, 2, 3, 1];
let gear = false, gearLoaded = false;
const gearIds = ['rhLow','rhHigh','rpmLow','rpmHigh'];
function gearValues(){
  return Object.fromEntries(['low','high','min_rpm','max_rpm'].map((k,i)=>[k,Number($(gearIds[i]).value)]));
}
function showGear(m) {
  if (m.run) gear=!!m.gear;
  if (!gearLoaded || m.gear) {
    gearIds.forEach((id,i)=>{ $(id).value=[m.low,m.high,m.min_rpm,m.max_rpm][i]; });
    gearLoaded=true;
  }
  for (const id of gearIds) $(id).disabled=m.run;
  $('autoGear').disabled=$('manualGear').disabled=m.run;
  $('autoGear').setAttribute('aria-pressed',gear);
  $('manualGear').setAttribute('aria-pressed',!gear);
  $('gearPanel').hidden=!gear;
  $('slowRev').hidden=$('holdRev').hidden=$('manualNote').hidden=gear;
  $('demoLabel').hidden=!m.demo;
  if (!gear) return;
  const r=st.sensor;
  if (r.valid && document.activeElement!==$('demoRH')) $('demoRH').value=r.rh_pct;
  setText($('gearRH'),r.valid?r.rh_pct.toFixed(1)+'% RH':'无读数');
  setText($('gearTemp'),r.valid?r.temp_c.toFixed(1)+' °C':'');
  setText($('gearState'),!r.valid?'传感器异常':!m.run?'未启动':m.waiting?'达标待机':'自动加湿');
  $('gas').value=m.run?m.throttle:0;
}
$('demoRH').oninput=()=>{ $('gearRH').textContent=$('demoRH').value+'% RH'; };
$('demoRH').onchange=async()=>{
  if (st.engine.demo) {
    await fetch('/mock/rh?v='+$('demoRH').value);
    refreshNow();
  }
};
$('autoGear').onclick=()=>{gear=true;slowRev=false;marks();renderMotor();};
$('manualGear').onclick=()=>{gear=false;renderMotor();};
let motorDirty = false, motorEditing = false;
let driving = false, slowRev = false, cruise = false, sending = false;
let phase = 0, speed = 0, lastFrame = 0, frame = 0;
const cylinders = Array.from({length:4}, (_, i) => {
  const box = el('div'), bore = el('i'), piston = el('b');
  bore.append(piston);
  box.append(bore, 'P' + (i+1));
  $('pistons').append(box);
  return {box,piston};
});
function rpmLimit() {
  const limit=Math.floor(30000/Number($('pulse').value));
  return slowRev ? 300 : gear ? Math.min(limit,Number($('rpmHigh').value)||limit) : limit;
}
let tickScale=0;
function marks() {
  if (tickScale===rpmLimit()) return;
  tickScale=rpmLimit();
  $('revTicks').replaceChildren();
  for (let i=0; i<=8; i++) {
    const t = document.createElementNS('http://www.w3.org/2000/svg','text');
    t.setAttribute('x',160-108*Math.cos(i*Math.PI/8));
    t.setAttribute('y',147-108*Math.sin(i*Math.PI/8));
    t.setAttribute('font-size','11');
    t.textContent = Math.round(i*tickScale/8);
    $('revTicks').append(t);
  }
}
function drawMotor(now) {
  frame = 0;
  if ($('motorPanel').hidden || $('page-mist').hidden) return;
  const reduced = matchMedia('(prefers-reduced-motion: reduce)').matches;
  if (speed && !reduced) phase = (phase + Math.min(60,now-lastFrame)*(slowRev?Math.min(speed,150):30+150*Math.max(0,Math.min(1,(speed-800)/Math.max(1,rpmLimit()-800))))/30000)%4;
  lastFrame = now;
  cylinders.forEach(({box,piston},i) => {
    const y = 16*(1-Math.cos(phase*Math.PI)*(i===0 || i===3 ? 1 : -1));
    piston.style.transform = 'translateY('+y+'px)';
    box.classList.toggle('firing', speed>0 && order[Math.floor(phase)]===i && phase%1<0.48);
  });
  if (speed && !reduced) frame = requestAnimationFrame(drawMotor);
}
// 同一个线性插值驱动表盘数字和弧长，页面刷新不重启动画。
let gaugeRPM=0, gaugeGoal=-1, gaugeScale=0, gaugeFrame=0;
function updateGauge(goal, scale) {
  if (goal===gaugeGoal && scale===gaugeScale) return;
  cancelAnimationFrame(gaugeFrame);
  const instant=!goal || scale!==gaugeScale || matchMedia('(prefers-reduced-motion: reduce)').matches;
  const from=instant?goal:gaugeRPM;
  const start=performance.now();
  gaugeGoal=goal;
  gaugeScale=scale;
  function paint(now) {
    const fraction=instant?1:Math.max(0,Math.min(1,(now-start)/300));
    gaugeRPM=from+(goal-from)*fraction;
    setText($('revValue'),String(Math.round(gaugeRPM)));
    $('revArc').setAttribute('stroke-dasharray',Math.min(100,100*gaugeRPM/scale)+' 100');
    $('revArc').setAttribute('stroke',gaugeRPM>=scale*0.875?'#fa655a':'#589fff');
    if(fraction<1) gaugeFrame=requestAnimationFrame(paint);
  }
  paint(start);
}
function dashboard() {
  $('gasValue').textContent = $('gas').value+'%';
  $('holdRev').textContent=cruise?'解除定速':'定速巡航';
  $('pulseValue').textContent = $('pulse').value+' ms';
  $('holdRev').setAttribute('aria-pressed',cruise);
  $('slowRev').setAttribute('aria-pressed',slowRev);
  marks();
  const cap=rpmLimit();
  const gap=speed ? Math.max(0,30000/speed-Number($('pulse').value)).toFixed(1)+' ms' : '—';
  setText($('pulseLimit'),'单路轮喷 · 上限 '+cap+' RPM · 理论空闲 '+gap);
  updateGauge(speed,cap);
  $('revState').textContent = 'RPM · '+(gear && st.engine.run ? (st.engine.waiting?'达标待机':'自动挡') : !speed?'已熄火':speed>=cap?'限转':slowRev?'慢动作':cruise?'巡航':'运行中');
  $('fireText').textContent = '1 → 3 → 4 → 2'+(speed?'　每 '+(30000/speed).toFixed(1)+' ms 点火'+(speed>150?' · 动画慢放':''):'　点火顺序');
  if (!frame && !$('motorPanel').hidden) frame=requestAnimationFrame(drawMotor);
}
function renderMotor() {
  if (!st) return;
  const m = st.engine;
  const ready = st.channels.length===4 && st.channels.every(c=>c.enabled);
  setHidden($('engineCard'), !ready || !m);
  if (!ready || !m) {
    if (driving) resetMotor();
    if (!$('motorPanel').hidden) setPanel(false);
    return;
  }
  showGear(m);
  if (!m.run && (driving || cruise)) resetMotor();
  if (m.run && $('motorPanel').hidden) setPanel(true);
  // 已确认巡航时从设备恢复参数，不让后台标签页反复写回旧油门。
  if (m.gear) driving=false;
  if (m.run && !sending && !motorDirty && !motorEditing && (!driving || cruise)) {
    driving = !!m.cruise;
    $('gas').value=m.throttle;
    $('pulse').value=m.pulse;
    cruise=m.cruise;
    slowRev=m.slow;
    marks();
  }
  if (!speed || (m.rpm<=150 && Math.floor(phase)!==m.slot)) phase=m.slot || 0;
  speed=m.run && online ? m.rpm : 0;
  const busy=st.channels.some(c=>c.on || c.automatic) || st.auto.mode!=='off' || st.auto.sweep.active;
  $('ignite').disabled=!m.run && (!ready || !st.water.level_ok || busy);
  $('ignite').textContent=m.run?'立即熄火':'启动引擎';
  $('ignite').classList.toggle('btn-danger',m.run);
  $('gas').disabled=$('holdRev').disabled=!driving;
  if (driving && !frame) frame=requestAnimationFrame(drawMotor);
  $('slowRev').disabled=m.run;
  $('pulse').disabled=m.run && !driving;
  $('motorMode').disabled=m.run;
  $('motorHint').textContent=m.run && cruise ?
    (sending || motorDirty ? '正在同步巡航设置…' : '定速巡航中 · 关闭网页或断网后仍会喷雾，点立即熄火停止。') : m.run?'引擎接管四路，独立功率暂不参与调制。':!st.water.level_ok?'请先加水。':busy?'先停止各通道及自动运行。':slowRev?'慢动作 60～300 RPM':'油门从 800 RPM 线性调至脉宽允许的上限。';
  if (gear) {
    const v=gearValues();
    const invalid=gearIds.some(id=>!$(id).value || !$(id).validity.valid) || v.low>=v.high || v.min_rpm>=rpmLimit();
    $('ignite').disabled ||= !m.run && (!st.sensor.valid || invalid);
    $('ignite').textContent=m.run?'退出自动挡':'启动自动挡';
    $('gas').disabled=true;
    $('motorHint').textContent=invalid?'湿度范围 30～80%，最低转速须低于当前限速，且不低于 800 RPM。':
      !st.sensor.valid || m.sensor_fault?'传感器读数异常，确认恢复后请手动启动。':
      !st.water.level_ok?'请先加水。':!m.run && busy?'请先停止其他运行模式。':
      '达到 '+v.high+'% 停喷，降至 '+v.low+'% 自动点火。断网继续运行，缺水或传感器故障退出。';
  }
  dashboard();
}
function setPanel(open) {
  $('motorPanel').hidden=!open;
  $('motorMode').textContent=open?'返回独立控制':'进入模式';
  $('motorMode').setAttribute('aria-expanded',open);
  $('mistChannels').hidden=open;
  $('allOn').hidden=open;
  dashboard();
}
function resetMotor() {
  driving=false;
  motorDirty=motorEditing=false;
  cruise=false;
  $('gas').value=0;
  speed=phase=0;
  dashboard();
}
function motorBody(action) {
  if(gear && action===1) return {action,gear:true,slow:false,cruise:false,throttle:0,pulse:+$("pulse").value,...gearValues()};
  return {action,throttle:+$('gas').value,pulse:+$('pulse').value,slow:slowRev,cruise};
}
async function stopMotor() {
  resetMotor();
  await submit('/api/engine',{action:0},'已熄火');
}
async function feedMotor() {
  if (gear || !driving || sending || (cruise && !motorDirty)) return;
  if (!cruise && (document.hidden || $('page-mist').hidden || !online)) return stopMotor();
  sending=true;
  motorDirty=false;
  const cmd=motorBody(2);
  try {
    await apiOnce('POST','/api/engine',cmd);
    if (driving && !motorDirty && st.engine.run) {
      Object.assign(st.engine,cmd);
      $('motorHint').textContent=cmd.cruise ? '定速巡航中 · 关闭网页或断网后仍会喷雾，点立即熄火停止。' : '普通模式 · 离开控制页停机。';
    }
  } catch(e) {
    resetMotor();
    toast('更新未确认，设备可能仍在巡航，请核对运行状态',true);
    refreshNow();
  } finally {
    sending=false;
    if (driving && motorDirty) feedMotor();
  }
}
function changeMotor() {
  dashboard();
  if (!driving) return;
  motorDirty=true;
  $('motorHint').textContent='正在同步设置…';
  feedMotor();
}
$('motorMode').onclick=()=>{setPanel($('motorPanel').hidden);renderMotor();};
$('slowRev').onclick=()=>{slowRev=!slowRev; marks(); renderMotor();};
$('ignite').onclick=async()=>{
  if (driving || st.engine.run) return stopMotor();
  $('gas').value=0;
  cruise=false;
  $('ignite').disabled=true;
  const ok=await submit('/api/engine',motorBody(1),'引擎已启动');
  driving=!!ok && st.engine.run && !st.engine.gear;
  renderMotor();
};
$('holdRev').onclick=()=>{cruise=!cruise;if(!cruise)$('gas').value=0;changeMotor();};
function releaseGas() {
  motorEditing=false;
  if (!cruise) $('gas').value=0;
  changeMotor();
}
for (const control of [$('gas'), $('pulse')]) {
  control.onpointerdown=e=>{motorEditing=true;control.setPointerCapture(e.pointerId);};
  control.oninput=()=>{dashboard();if (driving && cruise) motorDirty=true;};
  control.onchange=()=>{motorEditing=false;changeMotor();};
  control.onpointercancel=control.onpointerup=control.onblur=()=>{motorEditing=false;};
}
$('gas').onpointerup=$('gas').onpointercancel=$('gas').onkeyup=$('gas').onblur=releaseGas;
setInterval(feedMotor,250);
function leaveMotor(){
  motorEditing=false;
  if (gear) return;
  if (cruise) {
    if (motorDirty) feedMotor();
    return;
  }
  if(driving && (document.hidden || location.hash!=='#mist')) {
    resetMotor();
    fetch('/api/engine',{method:'POST',headers:{'Content-Type':'application/json','X-Requested-With':'wuhuaqi'},body:'{"action":0}',keepalive:true}).catch(()=>{});
  }
}
window.addEventListener('hashchange',leaveMotor);
document.addEventListener('visibilitychange',leaveMotor);
window.addEventListener('pagehide',()=>{if(driving && !cruise) stopMotor();});
marks();

// 折叠详情时保留同排的状态、开关及停止操作。
function bindSections() {
  const sections = document.querySelectorAll(
    '#page-home .section, #page-auto .section, #page-auto .card-head, ' +
    '#page-light .card-head, #page-net .card-head, #page-ota .card-head');
  sections.forEach((head, i) => {
    const title = head.querySelector('h2');
    if (!title || head.closest('.wifi-card, #otaCard') ||
        head.parentElement.querySelector(':scope > details') || head.querySelector('#lBrightVal')) return;
    let body = head.nextElementSibling;
    if (!body) return;
    if (head.classList.contains('card-head')) {
      const content = el('div','fold-content');
      while (head.nextElementSibling) content.append(head.nextElementSibling);
      head.after(content);
      body = content;
      head.parentElement.classList.add('fold-card');
    } else {
      head.classList.add('fold-section');
    }
    const button = el('button','fold-toggle',title.textContent);
    button.type = 'button';
    if (!body.id) body.id = 'foldBody'+i;
    button.setAttribute('aria-controls', body.id);
    title.replaceChildren(button);
    const expand = open => {
      body.hidden = !open;
      button.setAttribute('aria-expanded', String(open));
    };
    button.onclick = () => expand(body.hidden);
    expand(!!head.querySelector('#wChip, #lChip'));
  });
}
bindSections();

// ---- 启动 ------------------------------------------------------------------

bindTheme();
bindGlobal();
bindLed();
bindAuto();
bindNet();
window.addEventListener('hashchange', showPage);
document.addEventListener('visibilitychange', () => { if (!document.hidden) refreshNow(); });
showPage();
poll();
loadSystem();
setInterval(() => { if (!document.hidden) loadSystem(); }, 15000);
setInterval(() => { if (!online) setOnline(false); }, 1000);
