// Copyright 2026 The open-dlight Authors
// SPDX-License-Identifier: Apache-2.0
//
// Embedded zero-dependency mobile/desktop Web Remote UI served directly from
// the ESP32 (`GET /` on port 3380) and over Tailscale HTTPS reverse-proxy.

#pragma once

namespace open_dlight::web_ui {

inline constexpr const char kWebRemoteHtml[] = R"HTML(<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1,viewport-fit=cover">
<meta name="apple-mobile-web-app-capable" content="yes">
<meta name="theme-color" content="#0b0f17">
<title>open-dlight Remote</title>
<style>
:root{
  --bg:#0b0f17;--card:#141b26;--border:#233044;--text:#eef3fb;--muted:#8fa1b8;
  --accent:#ffb86c;--ok:#3fb950;
}
*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}
body{
  margin:0;background:radial-gradient(circle at 50% -10%,#1c273b 0%,var(--bg) 60%);
  color:var(--text);font-family:-apple-system,BlinkMacSystemFont,"Segoe UI",Roboto,sans-serif;
  min-height:100dvh;display:flex;justify-content:center;padding:18px 14px 36px;
}
.wrap{width:100%;max-width:440px;display:flex;flex-direction:column;gap:14px}
.hdr{display:flex;align-items:center;justify-content:space-between;padding:2px 4px}
.brand{font-weight:700;font-size:1.1rem;letter-spacing:-.01em}
.badge{
  font-size:.73rem;color:var(--muted);background:var(--card);border:1px solid var(--border);
  padding:4px 9px;border-radius:999px;font-variant-numeric:tabular-nums;
}
.hero{
  background:var(--card);border:1px solid var(--border);border-radius:22px;padding:22px 18px;
  display:flex;flex-direction:column;align-items:center;gap:16px;position:relative;overflow:hidden;
}
.orb-ring{
  width:132px;height:132px;border-radius:50%;display:flex;align-items:center;justify-content:center;
  border:2px solid rgba(255,255,255,.12);cursor:pointer;transition:transform .14s ease,box-shadow .28s ease,background .28s ease;
  user-select:none;
}
.orb-ring:active{transform:scale(.95)}
.pwr-lbl{font-weight:700;font-size:1.05rem;letter-spacing:.06em;text-shadow:0 1px 6px rgba(0,0,0,.55)}
.pwr-btn{
  background:#1f2a3c;color:var(--text);border:1px solid var(--border);border-radius:999px;
  padding:9px 22px;font-size:.86rem;font-weight:700;cursor:pointer;letter-spacing:.02em;
  transition:background .15s,border-color .15s,transform .12s;
}
.pwr-btn.is-on{border-color:var(--accent);background:#28344b}
.pwr-btn:active{transform:scale(.96)}
.stats{display:flex;gap:10px;flex-wrap:wrap;justify-content:center;font-size:.82rem;color:var(--muted)}
.stats b{color:var(--text);font-variant-numeric:tabular-nums}
.card{background:var(--card);border:1px solid var(--border);border-radius:18px;padding:16px}
.sec-title{font-size:.76rem;text-transform:uppercase;letter-spacing:.08em;color:var(--muted);margin:0 0 12px;font-weight:600}
.slider-row{display:flex;flex-direction:column;gap:7px;margin-bottom:14px}
.slider-row:last-child{margin-bottom:0}
.slider-top{display:flex;justify-content:space-between;font-size:.88rem;font-weight:500}
.slider-top span:last-child{font-variant-numeric:tabular-nums;color:var(--accent);font-weight:600}
input[type=range]{
  -webkit-appearance:none;appearance:none;width:100%;height:12px;border-radius:999px;outline:none;
  background:#222e42;touch-action:manipulation;
}
#kelvinRange{background:linear-gradient(90deg,#ff9e44 0%,#fff1db 55%,#cfe6ff 100%)}
input[type=range]::-webkit-slider-thumb{
  -webkit-appearance:none;width:26px;height:26px;border-radius:50%;background:#fff;
  border:2px solid #0b0f17;box-shadow:0 2px 8px rgba(0,0,0,.45);cursor:pointer;
}
.grid{display:grid;grid-template-columns:repeat(2,1fr);gap:9px}
button.pill{
  background:#1b2433;color:var(--text);border:1px solid var(--border);border-radius:12px;
  padding:11px 10px;font-size:.84rem;font-weight:600;cursor:pointer;text-align:left;
  display:flex;flex-direction:column;gap:2px;transition:background .15s,border-color .15s;
}
button.pill small{color:var(--muted);font-weight:400;font-size:.72rem}
button.pill:hover,button.pill.active{border-color:var(--accent);background:#232e42}
button.pill:active{transform:scale(.98)}
.pres-row{display:flex;gap:8px;align-items:center;margin-top:10px}
input[type=text]{
  flex:1;background:#0e141f;color:var(--text);border:1px solid var(--border);
  border-radius:10px;padding:9px 11px;font-size:.86rem;
}
button.action{
  background:var(--accent);color:#10151e;border:none;border-radius:10px;padding:9px 14px;
  font-weight:700;font-size:.84rem;cursor:pointer;
}
.chk{display:flex;align-items:center;justify-content:space-between;font-size:.88rem}
.toast{font-size:.76rem;color:var(--muted);text-align:center;min-height:1.1em}
</style>
</head>
<body>
<div class="wrap">
  <div class="hdr">
    <div class="brand">Google dLight</div>
    <div class="badge" id="fwBadge">open-dlight · connecting…</div>
  </div>

  <div class="hero">
    <div class="orb-ring" id="orb" title="Tap to toggle power">
      <span class="pwr-lbl" id="pwrLbl">OFF</span>
    </div>
    <button type="button" class="pwr-btn" id="pwrBtn">Turn On</button>
    <div class="stats">
      <span>Bright <b id="stBri">--%</b></span> ·
      <span>Temp <b id="stKel">----K</b></span> ·
      <span>Mode <b id="stWave">steady</b></span>
    </div>
  </div>

  <div class="card">
    <p class="sec-title">Tunable White Spectrum</p>
    <div class="slider-row">
      <div class="slider-top"><span>Brightness</span><span id="briVal">50%</span></div>
      <input type="range" id="briRange" min="1" max="100" value="50">
    </div>
    <div class="slider-row">
      <div class="slider-top"><span>Warm 2600K ↔ Cool 6000K</span><span id="kelVal">4000K</span></div>
      <input type="range" id="kelvinRange" min="2600" max="6000" step="50" value="4000">
    </div>
  </div>

  <div class="card">
    <p class="sec-title">Scenes &amp; 50 Hz Waveforms</p>
    <div class="grid">
      <button class="pill" data-scene='{"on":true,"color_temp_kelvin":5200,"brightness_pct":85,"waveform":"none"}'>Focus 5200K<small>85% crisp daylight</small></button>
      <button class="pill" data-scene='{"on":true,"color_temp_kelvin":4000,"brightness_pct":70,"waveform":"none"}'>Reading 4000K<small>70% balanced neutral</small></button>
      <button class="pill" data-scene='{"on":true,"color_temp_kelvin":2700,"brightness_pct":45,"waveform":"none"}'>Cozy 2700K<small>45% warm evening</small></button>
      <button class="pill" data-scene='{"waveform":"sunrise","color_temp_kelvin":4600,"brightness_pct":85,"period_ms":8000,"cycles":1}'>Sunrise Ramp<small>2600K → 4600K bloom</small></button>
      <button class="pill" data-scene='{"waveform":"breathe","color_temp_kelvin":2900,"brightness_pct":72,"period_ms":3200,"cycles":0}'>Warm Breathe<small>2900K calm ambient</small></button>
      <button class="pill" data-scene='{"waveform":"candle","color_temp_kelvin":2600,"brightness_pct":52,"period_ms":1800,"cycles":0}'>Candle Ember<small>2600K organic glow</small></button>
      <button class="pill" data-scene='{"waveform":"double_pulse","color_temp_kelvin":6000,"brightness_pct":95,"period_ms":900,"cycles":1}'>Cool Chime<small>6000K 2-tap alert</small></button>
      <button class="pill" data-scene='{"waveform":"breathe","color_temp_kelvin":4800,"brightness_pct":85,"period_ms":1600,"cycles":3}'>5m Meeting<small>4800K 3-breath cue</small></button>
    </div>
  </div>

  <div class="card">
    <p class="sec-title">Sit-to-Wake Presence (BLE + Android Wi-Fi)</p>
    <label class="chk">
      <span>Auto-wake with Sunrise when nearby</span>
      <input type="checkbox" id="presEn">
    </label>
    <div class="pres-row">
      <input type="text" id="phoneIp" placeholder="Android LAN IP (optional, e.g. 192.0.2.50)">
      <button class="action" id="presSave">Save</button>
    </div>
    <div class="stats" style="margin-top:10px;justify-content:flex-start" id="presMeta">Presence: --</div>
  </div>

  <div class="toast" id="toast">Ready</div>
</div>
<script>
(() => {
  const $ = id => document.getElementById(id);
  let curOn = false, dragging = false, debounceTimer = null;

  function kelvinToRgb(k) {
    const t = (k - 2600) / 3400;
    const r = Math.round(255 - t * 38);
    const g = Math.round(168 + t * 67);
    const b = Math.round(88 + t * 167);
    return `${r},${g},${b}`;
  }

  function renderState(s) {
    curOn = !!s.on;
    const bri = s.brightness_pct ?? 50;
    const kel = s.color_temp_kelvin ?? 4000;
    const wf = s.waveform || 'none';
    $('pwrLbl').textContent = curOn ? 'ON' : 'OFF';
    $('pwrBtn').textContent = curOn ? 'Turn Off' : 'Turn On';
    $('pwrBtn').classList.toggle('is-on', curOn);
    $('stBri').textContent = bri + '%';
    $('stKel').textContent = kel + 'K';
    $('stWave').textContent = wf === 'none' ? 'steady' : wf;
    if (!dragging) {
      $('briRange').value = Math.max(1, bri);
      $('kelvinRange').value = kel;
      $('briVal').textContent = bri + '%';
      $('kelVal').textContent = kel + 'K';
    }
    const rgb = kelvinToRgb(kel);
    const alpha = curOn ? (0.28 + 0.65 * (bri / 100)) : 0.06;
    const spread = curOn ? Math.round(18 + 46 * (bri / 100)) : 0;
    $('orb').style.background = curOn
      ? `radial-gradient(circle, rgba(${rgb},${alpha}) 0%, rgba(${rgb},.12) 72%, transparent 100%)`
      : '#101621';
    $('orb').style.boxShadow = curOn ? `0 0 ${spread}px rgba(${rgb},${alpha * 0.85})` : 'none';
  }

  async function postState(patch, msg) {
    try {
      const r = await fetch('api/state', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify(patch)
      });
      if (!r.ok) throw new Error('HTTP ' + r.status);
      renderState(await r.json());
      if (msg) $('toast').textContent = msg;
    } catch (e) {
      $('toast').textContent = 'Connection error: ' + e.message;
    }
  }

  async function refresh() {
    try {
      const [ri, rp] = await Promise.all([fetch('api/info'), fetch('api/presence')]);
      if (ri.ok) {
        const info = await ri.json();
        $('fwBadge').textContent = `v${info.version} · ${info.running_partition}`;
        renderState(info);
      }
      if (rp.ok) {
        const p = await rp.json();
        if (document.activeElement !== $('phoneIp')) {
          $('presEn').checked = !!p.enabled;
          $('phoneIp').value = p.phone_ip || '';
        }
        $('presMeta').textContent =
          `Status: ${p.present ? 'Present' : 'Away'} · BLE packets: ${p.ble_adv_seen_count ?? 0}`;
      }
    } catch (_) {
      $('fwBadge').textContent = 'offline · retrying…';
    }
  }

  function togglePower() {
    clearTimeout(debounceTimer);
    dragging = false;
    postState({on: !curOn, waveform: 'none'}, curOn ? 'Turned off' : 'Turned on');
  }
  $('orb').addEventListener('click', togglePower);
  $('pwrBtn').addEventListener('click', togglePower);

  function scheduleSliderSend() {
    $('briVal').textContent = $('briRange').value + '%';
    $('kelVal').textContent = $('kelvinRange').value + 'K';
    clearTimeout(debounceTimer);
    debounceTimer = setTimeout(() => {
      postState({
        on: true,
        brightness_pct: Number($('briRange').value),
        color_temp_kelvin: Number($('kelvinRange').value),
        waveform: 'none'
      });
    }, 110);
  }

  for (const el of [$('briRange'), $('kelvinRange')]) {
    el.addEventListener('pointerdown', () => { dragging = true; });
    el.addEventListener('pointerup', () => { dragging = false; scheduleSliderSend(); });
    el.addEventListener('input', scheduleSliderSend);
    el.addEventListener('change', () => { dragging = false; scheduleSliderSend(); });
  }
  window.addEventListener('pointerup', () => { dragging = false; });
  window.addEventListener('pointercancel', () => { dragging = false; });

  document.querySelectorAll('button.pill').forEach(btn => {
    btn.addEventListener('click', () => {
      const patch = JSON.parse(btn.dataset.scene);
      postState(patch, 'Applied ' + btn.firstChild.textContent.trim());
    });
  });

  $('presSave').addEventListener('click', async () => {
    try {
      const r = await fetch('api/presence', {
        method: 'POST',
        headers: {'Content-Type': 'application/json'},
        body: JSON.stringify({enabled: $('presEn').checked, phone_ip: $('phoneIp').value.trim()})
      });
      if (!r.ok) throw new Error('HTTP ' + r.status);
      $('toast').textContent = 'Saved Sit-to-Wake settings';
      refresh();
    } catch (e) {
      $('toast').textContent = 'Save failed: ' + e.message;
    }
  });
  $('presEn').addEventListener('change', () => $('presSave').click());

  refresh();
  setInterval(() => { if (!dragging) refresh(); }, 2500);
})();
</script>
</body>
</html>
)HTML";

}  // namespace open_dlight::web_ui
