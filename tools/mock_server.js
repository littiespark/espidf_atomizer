'use strict';
// 网页调试用的假设备: 在电脑上提供 main/www 里的网页和一套模拟的 /api 接口,
// 不需要连接硬件. 只用于检查页面布局和交互, 不代表固件的真实行为.
//
//   node tools/mock_server.js [端口, 默认 8080]
//
// 调试开关 (GET): /mock/water?ok=0|1   模拟缺水 / 恢复
//                 /mock/offline?s=10   接下来 10 秒不应答 (模拟断线)
//                 /mock/sensor?ok=0|1  拔掉 / 插上温湿度传感器;  /mock/rh?v=40  设定湿度
//                 /mock/auth?on=1|0    模拟经路由器访问 (要管理口令 testkey123) / 从热点访问

const http = require('http');
const fs = require('fs');
const path = require('path');

const WWW = path.join(__dirname, '..', 'main', 'www');
const PORT = Number(process.argv[2]) || 8080;
const boot = Date.now();
const GPIOS = [14, 13, 12, 11];
const LIM = { freq_min_hz: 90000, freq_max_hz: 200000, duty_min_pct: 5, duty_max_pct: 50,
  power_max_pct: 100, timer_max_min: 1440, burst_period_ms: 100 };
const MODES = ['status', 'off', 'solid', 'breathe', 'rainbow', 'aurora', 'ocean', 'candle', 'sunset'];

const ch = GPIOS.map(() => ({ on: false, freq: 108000, duty: 30, power: 100, timer: 0, deadline: 0, reason: 'none' }));
const water = { ok: true, guard: true, trips: 0, last: null };
const led = { mode: 'status', color: '#20A0FF', brightness: 24 };
const wifi = { saved: [], ssid: '', connected: false, try: { state: 'idle', ssid: '', reason: 0, message: '' }, scan: 'idle', scanAt: 0 };
let saveUntil = 0;
let offlineUntil = 0;
const ADMIN_KEY = 'testkey123';

// ---- 自动运行. 时间加快 20 倍: 这里的 1 分钟只有 3 秒 ----
const MIN = 3000;
const auto = { mode: 'off', phase: 'idle', last_end: 'none', phase_left_s: 0, ends_in_s: 0, channels: process.env.ATOMIZER_DEMO === '1' ? 15 : 1,
  target_rh: 55, hyst_rh: 3, cycle_on_min: 5, cycle_off_min: 10, clean_hours: 20, save_failed: false, schedule_on: false,
  slots: [0, 1, 2, 3].map(() => ({ on: false, mode: 'cycle', days: 127, start_min: 480, end_min: 540 })),
  presets: [[25, 480], [60, 0], [100, 60]].map(([p, t]) => GPIOS.map(() => ({ duty_pct: 0, power_pct: p, timer_min: t }))),
  used_s: [75600, 0, 0, 0], sweep: { active: false, ch: 0, freq_hz: 0, from_hz: 0, to_hz: 0 } };
const sensor = { ok: true, rh: 48, temp: 24.6 };
let clock = 'none';
const events = [];
let seq = 0;
let runAt = 0;
let sweepNext = 0, sweepStep = 0, sweepDwell = 0;
let posts = 0;
function log(type, c, arg, detail) {
  events.unshift({ seq: ++seq, uptime_s: uptime(), type, ch: c, arg, detail: detail || '' });
  events.length = Math.min(events.length, 60);
}
const enabled = (i) => (auto.channels >> i) & 1;
function turnOff(c, reason) {
  if (c.on || c.auto) log('off', ch.indexOf(c), 0, reason);
  c.on = false; c.reason = reason; if (reason !== 'auto') c.auto = false;
}
function finish(end) {
  if (auto.mode === 'off') return;
  ch.forEach((c) => { if (c.auto) { turnOff(c, 'auto'); c.auto = false; } });
  auto.mode = 'off'; auto.phase = 'idle'; auto.last_end = end;
  log('auto_end', -1, 0, end);
}
function sweepEnd(mark) {
  const s = auto.sweep;
  if (!s.active) return false;
  s.active = false;
  if (mark) ch[s.ch].freq = s.freq_hz; else if (ch[s.ch].on) turnOff(ch[s.ch], 'user');
  return true;
}
function autoTick() {
  const s = auto.sweep;
  if (s.active && !ch[s.ch].on) sweepEnd(false);
  if (s.active && Date.now() >= sweepNext) {
    if (s.freq_hz + sweepStep > s.to_hz) sweepEnd(false);
    else { s.freq_hz += sweepStep; sweepNext = Date.now() + sweepDwell; }
  }
  if(!engine.gear) sensor.rh += ch.some((c) => c.on) ? 0.05 : (sensor.rh > 45 ? -0.03 : 0);
  if (auto.mode === 'off') return;
  if (!ch.some((c) => c.auto)) return finish(blocked() ? 'water' : 'channels');
  let want = false;
  auto.phase = 'resting';
  if (auto.mode === 'cycle') {
    const on = auto.cycle_on_min * MIN, period = on + auto.cycle_off_min * MIN, t = (Date.now() - runAt) % period;
    want = t < on;
    auto.phase_left_s = Math.floor(((want ? on : period) - t) * 60 / MIN);
  } else if (!sensor.ok) auto.phase = 'no_sensor';
  else want = ch.some((c) => c.auto && c.on) ? sensor.rh < auto.target_rh : sensor.rh <= auto.target_rh - auto.hyst_rh;
  if (want) auto.phase = 'misting';
  ch.forEach((c, i) => {
    if (!c.auto || c.on === want) return;
    if (want) { c.on = true; c.reason = 'none'; log('on', i, 1); } else turnOff(c, 'auto');
  });
}
const needStart = (res) => {
  if (engine.run) { fail(res,409,'engine_busy','请先停止四缸引擎'); return false; }
  if (blocked()) { fail(res, 409, 'water_low', '缺水或探头开路, 缺水保护已禁止开启. 请加水后重试'); return false; }
  if (!auto.channels) { fail(res, 409, 'not_enabled', '通道没有标记为已接雾化片, 不能开启'); return false; }
  return true;
};

const uptime = () => Math.floor((Date.now() - boot) / 1000);
const blocked = () => water.guard && !water.ok;
const actualFreq = (f) => Math.round(80e6 / Math.round(80e6 / f));

const engine = {demo:true,gear:false,waiting:false,low:50,high:60,min_rpm:800,max_rpm:8000,run:false,rpm:0,pulse:12,slow:false,cruise:false,throttle:0,slot:0};
let lease=0, cycle=0, lastTick=Date.now();
function endMotor(){
  engine.gear=false; engine.waiting=false; engine.run=false; engine.cruise=false; engine.rpm=0;
  ch.forEach(c=>turnOff(c,'user'));
}
function tick() {
  if (engine.run) {
    if (!water.ok || (!engine.gear && !engine.cruise && Date.now()>lease) || (engine.gear && !sensor.ok) || auto.channels!==15 || ch.some(c=>!c.on)) endMotor();
    else {
      const limit=Math.floor(30000/engine.pulse);
      if (engine.gear) {
        engine.waiting=sensor.rh>=engine.high || (engine.waiting && sensor.rh>engine.low);
        const demand=Math.min(1,Math.max(0,(engine.high-sensor.rh)/(2*(engine.high-engine.low))));
        engine.throttle=Math.round(100*demand);
        const high=Math.min(engine.max_rpm,limit);
        const low=engine.min_rpm;
        engine.target=Math.floor(low+(high-low)*demand);
        if (engine.waiting) engine.rpm=0;
      }
      const target=engine.gear?(engine.waiting?0:engine.target):engine.slow?60+Math.round(engine.throttle*2.4):800+Math.round((limit-800)*engine.throttle/100);
      engine.rpm=Math.min(engine.rpm,limit);
      engine.rpm+=Math.max(-300,Math.min(400,target-engine.rpm));
      const now=Date.now();
      cycle=(cycle+engine.rpm*Math.min(100,now-lastTick)/30000)%4;
      lastTick=now;
      engine.slot=Math.floor(cycle);
    }
  }
  ch.forEach((c) => {
    if ((c.on || c.auto) && blocked()) { turnOff(c, 'water'); water.trips++; water.last = uptime(); }
    if (c.on && c.deadline && Date.now() >= c.deadline) turnOff(c, 'timer');
  });
  autoTick();
}
setInterval(tick, 100);

function turnOn(c) {
  if (!c.on) log('on', ch.indexOf(c), 0);
  c.auto = false;
  c.on = true;
  c.reason = 'none';
  c.deadline = c.timer ? Date.now() + c.timer * 60000 : 0;
}

function channelJson(c, i) {
  return { ch: i, name: 'P' + (i + 1), gpio: GPIOS[i], on: c.on, enabled: !!enabled(i), automatic: !!c.auto, output: c.on && (engine.run ? !engine.waiting && [0,2,3,1][engine.slot]===i && cycle%1 < engine.pulse*engine.rpm/30000 : c.power>0),
    state: engine.waiting?'resting':engine.run?'running':!c.on ? (!enabled(i) ? 'disabled' : blocked() ? 'blocked' : c.auto ? 'resting' : 'off') : (c.power === 0 ? 'zero_power' : 'running'),
    freq_hz: c.freq, freq_actual_hz: actualFreq(c.freq), duty_pct: c.duty, power_pct: c.power,
    timer_min: c.timer, remaining_s: c.on && c.deadline ? Math.ceil((c.deadline - Date.now()) / 1000) : 0,
    stop_reason: c.reason };
}
function waterJson() {
  return { sensor: 'digital', level_ok: water.ok, protection: water.guard, blocked: blocked(),
    can_start: !blocked(), trip_count: water.trips, last_trip_uptime_s: water.last };
}
function ledJson() {
  return { mode: led.mode, color: led.color, brightness: led.brightness, brightness_max: 255, gpio: 48,
    on: led.mode !== 'off' && led.brightness > 0, alarm: blocked(), modes: MODES };
}
function wifiJson() {
  const sta = wifi.connected;
  return { started: true, mode: sta ? 'AP+STA' : 'AP', sta_configured: !!wifi.ssid, sta_connected: sta,
    saved_ssids: wifi.saved, sta_ssid: wifi.ssid, sta_ip: sta ? '192.168.1.57' : '', rssi: sta ? -58 : null, retry_in_s: 0,
    ap_on: true, ap_ssid: 'Wuhuaqi-A1B2', ap_ip: '192.168.4.1', ap_clients: 1, ap_off_in_s: sta ? 90 : 0,
    ap_domain: 'wuhuaqi.com', mdns_host: sta ? 'wuhuaqi.local' : '', connect: wifi.try };
}
function memJson() {
  return { uptime_s: uptime(), heap_free: 231544, heap_min_free: 198320, psram_free: 8123456 };
}

function send(res, status, obj) {
  res.writeHead(status, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
  res.end(JSON.stringify(obj));
}
const fail = (res, status, error, message) => send(res, status, { ok: false, error, message });
const isInt = (v, min, max) => Number.isInteger(v) && v >= min && v <= max;

const post = {
  '/api/channel'(b, res) {
    if (!isInt(b.ch, 0, 3)) return fail(res, 400, 'bad_channel', 'ch 必填, 取值 0~3');
    if ('on' in b && typeof b.on !== 'boolean') return fail(res, 400, 'bad_on', 'on 必须是 true 或 false');
    if ('freq_hz' in b && !isInt(b.freq_hz, LIM.freq_min_hz, LIM.freq_max_hz)) return fail(res, 400, 'bad_freq', 'freq_hz 必须是 90000~200000 的整数');
    if ('duty_pct' in b && !isInt(b.duty_pct, 5, 50)) return fail(res, 400, 'bad_duty', 'duty_pct 必须是 5~50 的整数');
    if ('power_pct' in b && !isInt(b.power_pct, 0, 100)) return fail(res, 400, 'bad_power', 'power_pct 必须是 0~100 的整数');
    if ('timer_min' in b && !isInt(b.timer_min, 0, 1440)) return fail(res, 400, 'bad_timer', 'timer_min 必须是 0~1440 的整数');
    const c = ch[b.ch];
    posts++;
    if (b.on === false) turnOff(c, 'user');
    if ('freq_hz' in b) c.freq = b.freq_hz;
    if ('duty_pct' in b) c.duty = b.duty_pct;
    if ('power_pct' in b) c.power = b.power_pct;
    if ('timer_min' in b) { c.timer = b.timer_min; if (c.on) c.deadline = c.timer ? Date.now() + c.timer * 60000 : 0; }
    if (Object.keys(b).some((k) => k !== 'ch' && k !== 'on')) saveUntil = Date.now() + 2000;
    if (b.on === true) {
      if (blocked()) return fail(res, 409, 'water_low', '缺水或探头开路, 缺水保护已禁止开启. 请加水后重试');
      if (!enabled(b.ch)) return fail(res, 409, 'not_enabled', '通道没有标记为已接雾化片, 不能开启');
      turnOn(c);
    }
    send(res, 200, { ok: true, channel: channelJson(c, b.ch) });
  },
  '/api/engine'(b,res) {
    if (!isInt(b.action,0,2) || (b.action && (!isInt(b.pulse,10,30) || !isInt(b.throttle,0,100) ||
        typeof b.slow!=='boolean' || typeof b.cruise!=='boolean'))) return fail(res,400,'bad_engine','引擎参数无效');
    if (b.gear && (b.action!==1 || !sensor.ok || b.slow || b.cruise ||
        !isInt(b.low,30,79) || !isInt(b.high,b.low+1,80) ||
        !isInt(b.min_rpm,800,Math.floor(30000/b.pulse)-1) || !isInt(b.max_rpm,b.min_rpm+1,8000)))
      return fail(res,400,'bad_gear','检查传感器和参数范围');
    if (b.action===2 && engine.gear) return fail(res,409,'busy','请先退出自动挡');
    if (b.action===0) { if(engine.run) endMotor(); }
    else {
      if(!water.ok || auto.channels!==15 || (b.action===1 ? auto.mode!=="off" || auto.sweep.active || ch.some(c=>c.on || c.auto) : !engine.run))
        return fail(res,409,'busy','请确认有水、四路已接且未被占用');
      if(b.action===1){ ch.forEach(turnOn); engine.rpm=b.slow?60:200; cycle=0; lastTick=Date.now(); }
      Object.assign(engine,{run:true,slow:b.slow,throttle:b.throttle,cruise:b.cruise,pulse:b.pulse});
      if(b.gear) Object.assign(engine,{gear:true,low:b.low,high:b.high,min_rpm:b.min_rpm,max_rpm:b.max_rpm});
      lease=Date.now()+3000;
    }
    send(res,200,{ok:true});
  },
  '/api/channels/all'(b, res) {
    if (engine.run && b.on===false) endMotor();
    if (typeof b.on !== 'boolean') return fail(res, 400, 'bad_on', 'on 必填');
    if (b.on && blocked()) return fail(res, 409, 'water_low', '缺水或探头开路, 缺水保护已禁止开启. 请加水后重试');
    if (b.on && !needStart(res)) return undefined;
    ch.forEach((c, i) => { if (!b.on) turnOff(c, 'user'); else if (enabled(i)) turnOn(c); });
    send(res, 200, { ok: true });
  },
  '/api/water/protection'(b, res) {
    if (typeof b.enabled !== 'boolean') return fail(res, 400, 'bad_enabled', 'enabled 必填');
    if (!b.enabled && b.confirm !== true) return fail(res, 400, 'confirm_required', '关闭缺水保护必须同时带 "confirm":true');
    water.guard = b.enabled;
    send(res, 200, { ok: true });
  },
  '/api/led'(b, res) {
    if ('mode' in b && !MODES.includes(b.mode)) return fail(res, 400, 'bad_mode', '没有这个灯光模式');
    if ('color' in b && !/^#?[0-9a-fA-F]{6}$/.test(b.color)) return fail(res, 400, 'bad_color', 'color 必须是 #RRGGBB');
    if ('brightness' in b && !isInt(b.brightness, 0, 255)) return fail(res, 400, 'bad_brightness', 'brightness 必须是 0~255 的整数');
    if ('mode' in b) led.mode = b.mode;
    if ('color' in b) led.color = '#' + b.color.replace('#', '').toUpperCase();
    if ('brightness' in b) led.brightness = b.brightness;
    send(res, 200, Object.assign(ledJson(), { ok: true, saved: true }));
  },
  '/api/auto/run'(b, res) {
    if (!['humidity', 'cycle', 'off'].includes(b.mode)) return fail(res, 400, 'bad_mode', 'mode 必须是 humidity, cycle 或 off');
    if (b.mode === 'off') { finish('user'); return send(res, 200, { ok: true }); }
    if (b.mode === 'humidity' && !sensor.ok) return fail(res, 409, 'no_sensor', '没有读到温湿度传感器, 不能启动恒湿');
    if (!needStart(res)) return undefined;
    finish('user');
    ch.forEach((c, i) => { c.auto = !!enabled(i); });
    Object.assign(auto, { mode: b.mode, last_end: 'none' });
    runAt = Date.now();
    log('auto_start', -1, 0, b.mode);
    autoTick();
    return send(res, 200, { ok: true });
  },
  '/api/auto/config'(b, res) {
    const lim = { channels: [0, 15], target_rh: [30, 80], hyst_rh: [2, 10], cycle_on_min: [1, 240], cycle_off_min: [1, 240], clean_hours: [0, 500] };
    const keys = Object.keys(lim).filter((k) => k in b);
    if (!keys.length || keys.some((k) => !isInt(b[k], lim[k][0], lim[k][1]))) return fail(res, 400, 'bad_value', '参数超范围');
    keys.forEach((k) => { auto[k] = b[k]; });
    ch.forEach((c, i) => { if (!enabled(i) && (c.on || c.auto)) turnOff(c, 'user'); });
    return send(res, 200, { ok: true });
  },
  '/api/auto/schedule'(b, res) {
    if (typeof b.enabled === 'boolean') { auto.schedule_on = b.enabled; return send(res, 200, { ok: true }); }
    if (!isInt(b.index, 0, 3) || typeof b.on !== 'boolean' || !isInt(b.days, 1, 127) || !isInt(b.start_min, 0, 1439) ||
      !isInt(b.end_min, 0, 1439)) return fail(res, 400, 'bad_slot', '计划的内容不完整或超范围, 至少选一天');
    if (b.start_min === b.end_min) return fail(res, 400, 'bad_slot', '开始和结束时间不能相同, 模式必须有效');
    auto.slots[b.index] = { on: b.on, mode: b.mode, days: b.days, start_min: b.start_min, end_min: b.end_min };
    return send(res, 200, { ok: true });
  },
  '/api/preset'(b, res) {
    if (!isInt(b.index, 0, 2)) return fail(res, 400, 'bad_preset', 'index 应为 0~2');
    if (b.action === 'save') {
      auto.presets[b.index] = ch.map((c) => ({ duty_pct: c.duty, power_pct: c.power, timer_min: c.timer }));
      return send(res, 200, { ok: true });
    }
    if (!needStart(res)) return undefined;
    finish('user');
    log('preset', -1, b.index);
    ch.forEach((c, i) => {
      if (!enabled(i)) return;
      const p = auto.presets[b.index][i];
      if (p.duty_pct) c.duty = p.duty_pct;
      c.power = p.power_pct;
      c.timer = p.timer_min;
      turnOn(c);
    });
    return send(res, 200, { ok: true });
  },
  '/api/cleaned'(b, res) { auto.used_s[b.ch] = 0; log('cleaned', b.ch, 0); send(res, 200, { ok: true }); },
  '/api/sweep'(b, res) {
    if (b.action !== 'start') {
      return sweepEnd(b.action === 'mark') || b.action === 'stop' ? send(res, 200, { ok: true })
        : fail(res, 409, 'not_sweeping', '扫频已经结束, 没有可以保存的频率');
    }
    if (auto.mode !== 'off') return fail(res, 409, 'auto_running', '请先停止自动运行');
    if (!needStart(res)) return undefined;
    if (!enabled(b.ch)) return fail(res, 409, 'not_enabled', '通道没有标记为已接雾化片, 不能开启');
    turnOn(ch[b.ch]);
    sweepStep = b.step_hz; sweepDwell = b.dwell_ms; sweepNext = Date.now() + b.dwell_ms;
    auto.sweep = { active: true, ch: b.ch, freq_hz: b.from_hz, from_hz: b.from_hz, to_hz: b.to_hz };
    return send(res, 200, { ok: true });
  },
  '/api/clock'(b, res) { if (clock === 'none') clock = 'browser'; send(res, 200, { ok: true }); },
  '/api/auth/check'(b, res) { send(res, 200, { ok: true }); },
  '/api/wifi/scan'(b, res) {
    wifi.scan = 'scanning';
    wifi.scanAt = Date.now();
    send(res, 202, { ok: true });
  },
  '/api/wifi/connect'(b, res) {
    if (typeof b.ssid !== 'string' || !b.ssid || Buffer.byteLength(b.ssid) > 32) return fail(res, 400, 'bad_credentials', '名称应为 1~32 字节');
    wifi.try = { state: 'connecting', ssid: b.ssid, reason: 0, message: '' };
    setTimeout(() => {
      if (b.password === 'wrongpass') {
        wifi.try = { state: 'failed', ssid: b.ssid, reason: 15, message: '密码错误' };
      } else {
        wifi.try = { state: 'success', ssid: b.ssid, reason: 0, message: '' };
        wifi.saved = [b.ssid, ...wifi.saved.filter(x => x !== b.ssid)].slice(0,5);
        wifi.ssid = b.ssid;
        wifi.connected = true;
      }
    }, 3000);
    send(res, 202, { ok: true });
  },
  '/api/wifi/clear'(b, res) {
    if (b.confirm !== true) return fail(res, 400, 'confirm_required', '清除 WiFi 必须带 "confirm":true');
    wifi.saved = [];
    wifi.ssid = '';
    wifi.connected = false;
    wifi.try = { state: 'idle', ssid: '', reason: 0, message: '' };
    send(res, 200, { ok: true });
  },
};

let otaPart = 'ota_0';
let mockFw = 'MOCK';

const get = {
  '/api/status': () => ({ ok: true, device: '雾化器', engine, firmware: 'MOCK', channels: ch.map(channelJson), limits: LIM,
    water: waterJson(), led: ledJson(), wifi: wifiJson(), sys: memJson(), auto, event_seq: seq,
    sensor: { model: 'SHT4x', valid: sensor.ok, temp_c: sensor.ok ? sensor.temp : null, rh_pct: sensor.ok ? Math.round(sensor.rh * 10) / 10 : null },
    clock: { source: clock, epoch: clock === 'none' ? 0 : Math.floor(Date.now() / 1000) },
    save: Date.now() < saveUntil ? 'pending' : 'saved', auth_required: false }),
  '/api/events': () => ({ ok: true, events }),
  '/api/system': () => Object.assign(memJson(), { ok: true, chip: 'ESP32-S3', chip_revision: 2, cores: 2,
    firmware: mockFw, idf: 'v6.0.2', flash_size: 16777216, psram_size: 8388608, app_size: 1153000,
    app_partition_size: 6291456, reset_reason: otaPart === 'ota_0' ? '上电' : '软件重启',
    app_partition: otaPart, project: 'espidf_atomizer', ota_max_size: 6291456 }),
  '/api/channels': () => ({ ok: true, channels: ch.map(channelJson), limits: LIM, save: 'saved' }),
  '/api/water': () => Object.assign(waterJson(), { ok: true }),
  '/api/led': () => Object.assign(ledJson(), { ok: true }),
  '/api/wifi/status': () => Object.assign(wifiJson(), { ok: true }),
  '/api/wifi/scan/results': () => {
    if (wifi.scan === 'scanning' && Date.now() - wifi.scanAt > 2000) wifi.scan = 'done';
    return { ok: true, state: wifi.scan, results: wifi.scan !== 'done' ? [] : [
      { ssid: 'Lab-5G', rssi: -48, channel: 6, auth: 'WPA2', secure: true },
      { ssid: '<img src=x onerror=alert(1)>', rssi: -63, channel: 1, auth: 'WPA2/WPA3', secure: true },
      { ssid: '访客网络', rssi: -71, channel: 11, auth: '开放', secure: false },
      { ssid: 'Far-Away', rssi: -84, channel: 3, auth: 'WPA2', secure: true }] };
  },
};

const TYPES = { '.html': 'text/html; charset=utf-8', '.css': 'text/css; charset=utf-8',
  '.js': 'application/javascript; charset=utf-8' };

log('boot', -1, 1, '上电');

http.createServer((req, res) => {
  const url = new URL(req.url, 'http://x');
  const p = url.pathname;
  if (p === '/mock/water') { water.ok = url.searchParams.get('ok') !== '0'; return send(res, 200, waterJson()); }
  if (p === '/mock/sensor') { sensor.ok = url.searchParams.get('ok') !== '0'; log('sensor', -1, sensor.ok ? 1 : 0); return send(res, 200, sensor); }
  if (p === '/mock/rh') { sensor.rh = Number(url.searchParams.get('v')); return send(res, 200, sensor); }
  if (p === '/mock/posts') return send(res, 200, { posts });
  if (p === '/mock/offline') { offlineUntil = Date.now() + 1000 * Number(url.searchParams.get('s') || 10); return send(res, 200, { ok: true }); }
  if (p.startsWith('/api/') && Date.now() < offlineUntil) return req.socket.destroy();

  // 模拟无线升级: 收完文件, 检查第一个字节, 然后"重启" 6 秒.
  if (req.method === 'POST' && p === '/api/ota') {
    if (req.headers['x-requested-with'] !== 'wuhuaqi') return fail(res, 403, 'bad_client', '缺少 X-Requested-With 请求头');
    if (!String(req.headers['content-type']).startsWith('application/octet-stream')) return fail(res, 415, 'bad_type', '请求体的 Content-Type 不对');
    if (req.headers['x-admin-key'] !== ADMIN_KEY) return fail(res, 401, 'bad_key', '管理口令不对');
    let size = 0;
    let first = -1;
    req.on('data', (d) => {         // 放慢接收, 接近真机的上传速度, 能看清进度条
      if (first < 0) first = d[0];
      size += d.length;
      req.pause();
      setTimeout(() => req.resume(), 250);
    });
    req.on('end', () => {
      if (first !== 0xE9) return fail(res, 400, 'bad_image', '不是 ESP 固件文件 (请选 build 目录下的 espidf_atomizer.bin)');
      ch.forEach((c) => { c.on = false; });
      send(res, 200, { ok: true, partition: otaPart === 'ota_0' ? 'ota_1' : 'ota_0', restart_in_ms: 1500 });
      setTimeout(() => {
        offlineUntil = Date.now() + 6000;
        otaPart = otaPart === 'ota_0' ? 'ota_1' : 'ota_0';
        mockFw = 'MOCK-' + size;
      }, 1500);
    });
    return undefined;
  }
  if (req.method === 'GET' && get[p]) return send(res, 200, get[p]());
  if (req.method === 'POST' && post[p]) {
    if (req.headers['x-requested-with'] !== 'wuhuaqi') return fail(res, 403, 'bad_client', '缺少 X-Requested-With 请求头');
    if (!String(req.headers['content-type']).startsWith('application/json')) return fail(res, 415, 'bad_type', '请求体必须是 application/json');
    if (p === '/api/auth/check') {
      const key = req.headers['x-admin-key'];
      if (!key) return fail(res, 401, 'auth_required', '需要管理口令. 口令用串口命令 admin 查看');
      if (key !== ADMIN_KEY) return fail(res, 401, 'bad_key', '管理口令不对');
    }
    let body = '';
    req.on('data', (d) => { body += d; if (body.length > 512) req.destroy(); });
    req.on('end', () => {
      let obj;
      try { obj = JSON.parse(body); } catch (e) { return fail(res, 400, 'bad_json', '请求体不是合法的 JSON 对象'); }
      if (!obj || typeof obj !== 'object' || Array.isArray(obj)) return fail(res, 400, 'bad_json', '请求体不是合法的 JSON 对象');
      tick();
      post[p](obj, res);
    });
    return;
  }
  if (req.method === 'GET') {
    const name = p === '/' ? 'index.html' : p.slice(1);
    if (['index.html', 'style.css', 'app.js'].includes(name)) {
      res.writeHead(200, { 'Content-Type': TYPES[path.extname(name)], 'Cache-Control': 'no-cache' });
      return res.end(fs.readFileSync(path.join(WWW, name)));
    }
  }
  fail(res, 404, 'not_found', '没有这个地址');
}).listen(PORT, '127.0.0.1', () => console.log('模拟设备: http://127.0.0.1:' + PORT));
