const EMO_META = {
  happy:['😊','开心'], laughing:['😆','大笑'], funny:['🤪','搞怪'], loving:['🥰','喜爱'],
  cool:['😎','酷'], winking:['😉','眨眼'], surprised:['😮','惊讶'], thinking:['🤔','思考'],
  confused:['😕','疑惑'], sleepy:['😴','犯困'], sad:['😢','难过'], angry:['😠','生气'],
  embarrassed:['😳','害羞'], shocked:['😱','震惊'], confident:['😏','自信'], neutral:['🙂','平静']
};
const PRESET_LABEL = {
  nod_head:'点头', shake_head:'摇头', look_left:'左看', look_right:'右看',
  look_up:'抬头', look_down:'低头', clockwise:'绕圈', dj:'DJ律动', go_play:'撒娇', center:'回正'
};
const MCP_LABEL = {
  lock_screen:'锁定屏幕', sleep_display:'熄屏休眠', wake_display:'唤醒屏幕',
  toggle_play_pause:'播放 / 暂停', next_track:'下一首', prev_track:'上一首',
  mute_toggle:'静音切换', set_volume:'设置音量', take_screenshot:'截取屏幕',
  toggle_dark_mode:'切换深色模式', toggle_dnd:'勿扰模式', open_app:'打开应用',
  open_url:'打开网页', notify:'系统通知', speak_mac:'Mac 播报',
  pomodoro_start:'启动番茄钟', pomodoro_stop:'停止番茄钟', focus_sign:'工位勿扰牌'
};
const SWATCHES = ['#ff6b2b','#f8fafc','#38bdf8','#22c55e','#facc15','#f472b6','#a78bfa','#ef4444'];

let state = {
  minX:15, maxX:165, minY:78, maxY:110, x:90, y:94,
  autoHead:true, yLocked:true, wifiEnabled:false, usbHost:true,
  dragging:false, rebootArmed:false, rebootTimer:null,
  liveCamTimer:null, followEnabled:false, prevGray:null,
  stageMode:'twin', brushSize:6, brushColor:'#ff6b2b', drawing:false
};

function toast(msg, kind='ok') {
  const el = document.createElement('div');
  el.className = `toast ${kind}`;
  el.innerHTML = `<span style="width:7px;height:7px;border-radius:50%;background:${kind==='err'?'var(--danger)':'var(--ok)'}"></span><span>${msg}</span>`;
  toastStack.appendChild(el);
  setTimeout(() => { el.style.opacity='0'; el.style.transform='translateY(6px)'; el.style.transition='all .2s'; setTimeout(()=>el.remove(),220); }, 2600);
}

async function api(url, body) {
  const opt = body !== undefined ? {method:'POST', headers:{'Content-Type':'application/json'}, body:JSON.stringify(body)} : {};
  const r = await fetch(url, opt);
  return r.json();
}

function switchView(name) {
  document.querySelectorAll('.view').forEach(v => v.classList.toggle('active', v.id === `view-${name}`));
  document.querySelectorAll('.topbar .nav-btn').forEach(b => b.classList.toggle('active', b.dataset.view === name));
  if (name === 'agent') refreshAgentStream();
  if (name === 'serial') {
    if (serState.dirty && !serState.paused) {
      serState.dirty = false;
      renderSerialTerminal(true);
    }
    refreshSerialLogs(true);
    requestAnimationFrame(() => {
      if (chkSerAuto.checked && !serState.paused) {
        serialTerm.scrollTop = serialTerm.scrollHeight;
        btnSerBottom.style.display = 'none';
      }
      serialInput.focus();
    });
  }
}

function setStageMode(m) {
  state.stageMode = m;
  tabTwin.classList.toggle('active', m === 'twin');
  tabCam.classList.toggle('active', m === 'cam');
  twinLayer.style.display = m === 'twin' ? 'grid' : 'none';
  camLayer.classList.toggle('active', m === 'cam');
  camControls.style.display = m === 'cam' ? 'flex' : 'none';
  twinHint.style.display = m === 'twin' ? 'inline-flex' : 'none';
}

/* 2.5D Head + XY Pad Sync */
function renderHeadUI(x, y) {
  state.x = Math.max(state.minX, Math.min(state.maxX, Math.round(x)));
  state.y = Math.max(state.minY, Math.min(state.maxY, Math.round(y)));
  rngX.value = state.x; rngY.value = state.y;
  lblX.textContent = `${state.x}°`; lblY.textContent = `${state.y}°`;
  hudX.textContent = `${state.x}°`; hudY.textContent = `${state.y}°`;

  const px = ((state.x - state.minX) / (state.maxX - state.minX)) * 100;
  const py = ((state.y - state.minY) / (state.maxY - state.minY)) * 100;
  xyKnob.style.left = `${px}%`; xyKnob.style.top = `${py}%`;
  xyCrossV.style.left = `${px}%`; xyCrossH.style.top = `${py}%`;

  const rotY = ((state.x - 90) / 75) * 32;
  const rotX = ((94 - state.y) / 18) * 18;
  botHead.style.transform = `rotateY(${rotY.toFixed(1)}deg) rotateX(${rotX.toFixed(1)}deg)`;
}

let headSendTimer = null;
function scheduleHeadSend(dur=320) {
  clearTimeout(headSendTimer);
  headSendTimer = setTimeout(() => {
    api('/api/head', {cmd:'set_angle', x:state.x, y:state.y, duration_ms:dur});
  }, 55);
}

function onSliderInput() {
  renderHeadUI(+rngX.value, +rngY.value);
}
function sendHeadAngle(dur=350) {
  renderHeadUI(+rngX.value, +rngY.value);
  api('/api/head', {cmd:'set_angle', x:state.x, y:state.y, duration_ms:dur});
}
function nudge(dx, dy) {
  renderHeadUI(state.x + dx, state.y + dy);
  api('/api/head', {cmd:'set_angle', x:state.x, y:state.y, duration_ms:360});
}
function centerHead() {
  renderHeadUI(90, 94);
  api('/api/head', {cmd:'set_angle', x:90, y:94, duration_ms:450});
}

/* Pointer-capture 2D Gimbal Pad */
function updateFromPad(ev) {
  const r = xyPad.getBoundingClientRect();
  const fx = Math.max(0, Math.min(1, (ev.clientX - r.left) / r.width));
  const fy = Math.max(0, Math.min(1, (ev.clientY - r.top) / r.height));
  const tx = state.minX + fx * (state.maxX - state.minX);
  const ty = state.minY + fy * (state.maxY - state.minY);
  renderHeadUI(tx, ty);
  scheduleHeadSend(240);
}
xyPad.addEventListener('pointerdown', ev => {
  state.dragging = true; xyPad.classList.add('dragging');
  xyPad.setPointerCapture(ev.pointerId);
  updateFromPad(ev);
});
xyPad.addEventListener('pointermove', ev => { if (state.dragging) updateFromPad(ev); });
xyPad.addEventListener('pointerup', ev => {
  if (!state.dragging) return;
  state.dragging = false; xyPad.classList.remove('dragging');
  api('/api/head', {cmd:'set_angle', x:state.x, y:state.y, duration_ms:280});
});

/* Keyboard Shortcuts on Studio View */
document.addEventListener('keydown', ev => {
  const tag = (ev.target && ev.target.tagName) || '';
  if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return;
  if (!document.getElementById('view-studio').classList.contains('active')) return;
  if (ev.key === 'ArrowLeft') { ev.preventDefault(); nudge(-18, 0); }
  else if (ev.key === 'ArrowRight') { ev.preventDefault(); nudge(18, 0); }
  else if (ev.key === 'ArrowUp') { ev.preventDefault(); nudge(0, -6); }
  else if (ev.key === 'ArrowDown') { ev.preventDefault(); nudge(0, 6); }
  else if (ev.key === ' ') { ev.preventDefault(); centerHead(); }
});

/* Device Info & State Polling */
async function refreshDevice() {
  const d = await api('/api/device/info');
  if (d.connected && d.ok) {
    connLed.classList.add('on');
    connText.textContent = `${d.port.replace('/dev/cu.','')} · ${d.state}`;
    state.usbHost = !!d.usb_host;
    state.wifiEnabled = !!d.wifi_enabled;

    vPower.textContent = d.usb_host ? '电脑 USB 桌面模式' : '独立外部电源';
    hudPowerMode.textContent = d.usb_host ? (d.wifi_enabled ? 'USB · Wi-Fi 开' : 'USB 省电 · Wi-Fi 关') : '独立供电';

    topWifiChip.className = `wifi-chip ${d.wifi_enabled ? 'on' : 'off'}`;
    topWifiDot.className = `led ${d.wifi_enabled ? 'on' : ''}`;
    topWifiTxt.textContent = d.wifi_enabled ? (d.wifi_connected ? `Wi-Fi · ${d.wifi_ssid}` : 'Wi-Fi 开启中') : 'Wi-Fi 已省电关闭';
    sysWifiBtn.textContent = d.wifi_enabled ? '关闭 Wi-Fi（省电防重启）' : '临时开启 Wi-Fi';
    sysWifiBtn.className = `btn ${d.wifi_enabled ? 'danger' : 'primary'}`;

    vSsid.textContent = !d.wifi_enabled ? '已关闭（省电）' : (d.wifi_connected ? `${d.wifi_ssid} (Ch${d.wifi_channel})` : '未连接');
    vIp.textContent = d.wifi_connected ? `${d.wifi_ip} · ${d.wifi_rssi} dBm` : '--';
    const devTime = d.time_synced && d.device_time ? d.device_time.slice(11) : '未对时';
    vTemp.textContent = `${devTime} · ${d.temp_c != null ? Number(d.temp_c).toFixed(1) + '°C' : '--'}`;
    vSram.textContent = `${Math.round((d.free_sram||0)/1024)} KB`;
    vPsram.textContent = `${(Number(d.free_psram||0)/1048576).toFixed(2)} MB`;
    const up = Number(d.uptime_s||0);
    vUptime.textContent = `${Math.floor(up/60)}m ${Math.floor(up%60)}s · ${d.reset_reason||'--'}`;

    if (d.volume != null && document.activeElement !== volRange) {
      volRange.value = d.volume; vVol.textContent = `${d.volume}%`;
    }
    if (d.head) {
      if (d.head.min_x != null) { state.minX = d.head.min_x; rngX.min = state.minX; }
      if (d.head.max_x != null) { state.maxX = d.head.max_x; rngX.max = state.maxX; }
      if (d.head.min_y != null) { state.minY = d.head.min_y; rngY.min = state.minY; }
      if (d.head.max_y != null) { state.maxY = d.head.max_y; rngY.max = state.maxY; }
      vBounds.textContent = `X ${state.minX}°~${state.maxX}° · Y ${state.minY}°~${state.maxY}°`;
      twinHint.textContent = `范围 X ${state.minX}°~${state.maxX}° · Y ${state.minY}°~${state.maxY}°`;
      state.autoHead = !!d.head.auto_enabled;
      btnAutoHead.textContent = `自主张望: ${state.autoHead ? '开' : '关'}`;
      btnAutoHead.classList.toggle('active-chip', state.autoHead);
      if (d.head.y_locked != null) {
        state.yLocked = !!d.head.y_locked;
        btnYLock.textContent = `Y 俯仰锁: ${state.yLocked ? '开' : '关'}`;
        btnYLock.classList.toggle('active-chip', state.yLocked);
        rngY.disabled = state.yLocked;
      }
      if (!state.dragging && document.activeElement !== rngX && document.activeElement !== rngY && d.head.x != null && d.head.y != null) {
        renderHeadUI(d.head.x, d.head.y);
      }
    }
  } else {
    connLed.classList.remove('on');
    connText.textContent = d.connected ? '等待设备响应…' : '未检测到 USB 设备';
  }
}

let builtStatic = false;
async function refreshState() {
  const s = await api('/api/state');
  if (!builtStatic) {
    builtStatic = true;
    // Emotions
    const emos = (s.emotions || []).filter(e => EMO_META[e]);
    emoGrid.innerHTML = emos.map(e => {
      const [ic, zh] = EMO_META[e];
      return `<button class="emo-btn" data-emo="${e}" onclick="setEmotion('${e}')"><span class="ic">${ic}</span><span>${zh}</span></button>`;
    }).join('');
    // Head presets
    const presets = (s.head_presets || []).filter(p => PRESET_LABEL[p]);
    presetChips.innerHTML = presets.map(p => `<button class="btn sm subtle" onclick="playHeadPreset('${p}')">${PRESET_LABEL[p]}</button>`).join('');
    // Playbooks
    playbookGrid.innerHTML = Object.entries(s.playbooks || {}).map(([k, title]) =>
      `<button class="theater-pad" onclick="playTheater('${k}','${title}')"><span class="t-name">${title}</span><span class="t-sub">${k}</span></button>`
    ).join('');
    // MCP tiles
    mcpGrid.innerHTML = (s.pc_actions || []).map(a =>
      `<button class="mcp-tile" onclick="runMcp('${a}')"><span class="m-name">${MCP_LABEL[a] || a}</span><span class="m-id">${a}</span></button>`
    ).join('');
  }

  // Subscreen active state
  subModeTag.textContent = (s.subscreen_mode || 'face').toUpperCase();
  hudBridge.textContent = s.bridge_active ? '云端代理: 语音通话中' : '云端代理: 就绪 (唤醒词在线)';
  hudBridge.style.borderColor = s.bridge_active ? 'var(--accent-border)' : '';
  subModeBar.querySelectorAll('button').forEach(b => b.classList.toggle('active-chip', b.dataset.mode === s.subscreen_mode));

  // Pomodoro ring
  const p = s.pomodoro || {};
  const totalSec = (p.phase === 'break' ? (p.break_min||5) : (p.work_min||25)) * 60;
  if (p.active) {
    const rem = p.remaining_sec || 0;
    const mm = String(Math.floor(rem / 60)).padStart(2, '0');
    const ss = String(rem % 60).padStart(2, '0');
    pomoTime.textContent = `${mm}:${ss}`;
    pomoPhase.textContent = p.phase === 'work' ? '专注进行中' : '休息放松中';
    const pct = Math.max(0, Math.min(1, rem / Math.max(1, totalSec)));
    pomoRing.style.strokeDashoffset = String((590.6 * (1 - pct)).toFixed(1));
  } else {
    pomoTime.textContent = `${String(+pomoWork.value || 25).padStart(2,'0')}:00`;
    pomoPhase.textContent = '待机准备';
    pomoRing.style.strokeDashoffset = '0';
  }

  chkCodex.checked = !!s.codex_watch_enabled;
  chkCodexSpeak.checked = !!s.codex_speak_on_done;
  chkCare.checked = !!s.care_enabled;
  if (document.activeElement !== careInt) careInt.value = s.care_interval_min || 45;
  chkCal.checked = !!s.calendar_alert_enabled;

  mcpHist.textContent = (s.mcp_history || []).length
    ? s.mcp_history.map(h => `[${h.time}] ${h.action}${h.arg?'('+h.arg+')':''} → ${h.ok?'OK':'ERR'} ${h.result}`).join('\n')
    : '暂无反控调用记录';
  sysLog.textContent = (s.logs || []).join('\n') || '等待事件…';
}

function refreshAll() { refreshDevice(); refreshState(); }

/* Actions */
async function toggleWifiPower() {
  const next = !state.wifiEnabled;
  const r = await api('/api/device/wifi_power', {enabled: next});
  if (r.ok) {
    toast(next ? '正在开启 Wi-Fi 射频…' : '已关闭 Wi-Fi（USB 省电模式）');
    setTimeout(refreshDevice, 800);
  } else {
    toast('Wi-Fi 切换失败，请检查 USB 连接', 'err');
  }
}
async function syncDeviceTime() {
  const r = await api('/api/device/sync_time', {});
  if (r.ok) {
    toast(`已将电脑时间同步到小歪：${r.time}`);
    setTimeout(refreshDevice, 350);
  } else {
    toast('时间同步失败，请检查 USB 连接', 'err');
  }
}
function setVol(v) { api('/api/device/volume', {volume: +v}); toast(`音量已调至 ${v}%`); }
function armReboot() {
  if (!state.rebootArmed) {
    state.rebootArmed = true;
    btnReboot.classList.add('armed');
    toast('再次点击重启按钮以确认重启设备', 'err');
    clearTimeout(state.rebootTimer);
    state.rebootTimer = setTimeout(() => { state.rebootArmed = false; btnReboot.classList.remove('armed'); }, 3500);
    return;
  }
  state.rebootArmed = false; btnReboot.classList.remove('armed');
  api('/api/device/reboot', {});
  toast('已发送重启指令');
}
function toggleAutoHead() {
  state.autoHead = !state.autoHead;
  api('/api/head', {cmd:'set_auto', enabled:state.autoHead});
  btnAutoHead.textContent = `自主张望: ${state.autoHead ? '开' : '关'}`;
  btnAutoHead.classList.toggle('active-chip', state.autoHead);
  toast(state.autoHead ? '已开启自主张望' : '已暂停自主张望');
}
function toggleYLock() {
  state.yLocked = !state.yLocked;
  api('/api/head', {cmd:'set_y_lock', enabled:state.yLocked});
  btnYLock.textContent = `Y 俯仰锁: ${state.yLocked ? '开' : '关'}`;
  btnYLock.classList.toggle('active-chip', state.yLocked);
  rngY.disabled = state.yLocked;
  toast(state.yLocked ? '已锁定 Y 俯仰轴（USB 防欠压保护）' : '已解锁 Y 俯仰轴（请确保 USB 供电充足）');
}
function playHeadPreset(name) {
  api('/api/head', {cmd:'play_action', action:name});
  toast(`云台动作：${PRESET_LABEL[name] || name}`);
}
function setEmotion(e) {
  api('/api/emotion', {emotion:e});
  botScreen.dataset.emo = e;
  curEmoTag.textContent = e.toUpperCase();
  emoGrid.querySelectorAll('.emo-btn').forEach(b => b.classList.toggle('active', b.dataset.emo === e));
}
function playTheater(k, title) {
  api('/api/theater/play', {name:k});
  toast(`正在上演：${title}`);
}
function runCustomTheater() {
  try {
    const steps = JSON.parse(customTheater.value);
    api('/api/theater/play', {steps});
    toast('已开始运行自定义小剧场');
  } catch (e) { toast('JSON 格式错误：' + e.message, 'err'); }
}
function speakText() {
  const txt = sayInput.value.trim();
  if (!txt) return;
  api('/api/speak', {text:txt, chime:true});
  sayInput.value = '';
  toast('正在通过小歪扬声器播报…');
}
function quickSpeak(txt) {
  api('/api/speak', {text:txt, chime:true});
  toast('播报：' + txt);
}
function setMode(m) { api('/api/subscreen', {mode:m}).then(refreshState); toast(`副屏已切换为 ${m}`); }
function applySign() {
  const a = signAngle.value.trim() ? +signAngle.value : null;
  api('/api/focus_sign', {text:signText.value, angle_x:a}).then(refreshState);
  toast('工位勿扰牌已亮屏');
}
function startPomo() {
  api('/api/pomodoro/start', {work_min:+pomoWork.value, break_min:+pomoBreak.value}).then(refreshState);
  toast(`番茄钟已启动（${pomoWork.value} 分钟专注）`);
}
function stopPomo() {
  api('/api/pomodoro/stop', {}).then(refreshState);
  toast('番茄钟已停止');
}
function savePrefs() {
  api('/api/prefs', {
    codex_watch_enabled: chkCodex.checked,
    codex_speak_on_done: chkCodexSpeak.checked,
    care_enabled: chkCare.checked,
    care_interval_min: +careInt.value || 45,
    calendar_alert_enabled: chkCal.checked,
  });
  toast('偏好设置已保存');
}
async function saveWifi() {
  const ssid = wifiSsid.value.trim();
  if (!ssid) return toast('请先输入 Wi-Fi SSID', 'err');
  const r = await api('/api/device/wifi', {ssid, password:wifiPass.value, reconnect:wifiAutoConn.checked});
  toast(r.ok ? (wifiAutoConn.checked ? '已写入 Wi-Fi 并开始连接' : '已写入 Wi-Fi 到设备（插普通电源将自动连接）') : '写入失败', r.ok ? 'ok' : 'err');
  setTimeout(refreshDevice, 1000);
}
async function runMcp(action) {
  const arg = mcpArg.value.trim();
  const r = await api('/api/mcp/test', {action, arg});
  toast(`${MCP_LABEL[action]||action}：${r.result || (r.ok?'完成':'失败')}`, r.ok ? 'ok' : 'err');
  refreshState();
}

/* Camera Viewfinder + Click-to-Look + Motion Follow */
async function snapCamera() {
  const r = await api('/api/camera/snap', {});
  if (!r.ok) return toast('拍照失败：' + (r.error || '请检查 USB 连接'), 'err');
  camImg.onload = () => {
    camImg.style.display = 'block';
    camEmpty.style.display = 'none';
    if (state.followEnabled) runMotionFollow();
  };
  camImg.src = `/api/camera/latest.jpg?t=${Date.now()}`;
}
function toggleLiveCam() {
  if (state.liveCamTimer) {
    clearInterval(state.liveCamTimer); state.liveCamTimer = null;
    btnLiveCam.textContent = '实时取景: 关'; btnLiveCam.classList.remove('active-chip');
  } else {
    snapCamera(); state.liveCamTimer = setInterval(snapCamera, 1600);
    btnLiveCam.textContent = '实时取景: 开'; btnLiveCam.classList.add('active-chip');
  }
}
function toggleFollow() {
  state.followEnabled = !state.followEnabled; state.prevGray = null;
  btnFollow.textContent = `运动跟随: ${state.followEnabled ? '开' : '关'}`;
  btnFollow.classList.toggle('active-chip', state.followEnabled);
  if (state.followEnabled && !state.liveCamTimer) toggleLiveCam();
}
function clickCameraLook(ev) {
  if (camImg.style.display === 'none') return;
  const rect = camLayer.getBoundingClientRect();
  const rip = document.createElement('div');
  rip.className = 'click-ripple';
  rip.style.left = `${ev.clientX - rect.left}px`;
  rip.style.top = `${ev.clientY - rect.top}px`;
  camLayer.appendChild(rip);
  setTimeout(() => rip.remove(), 560);
  const nx = (ev.clientX - rect.left) / rect.width - 0.5;
  const ny = 0.5 - (ev.clientY - rect.top) / rect.height;
  nudge(Math.round(-nx * 54), Math.round(-ny * 16));
}
function runMotionFollow() {
  const ctx = motionCanvas.getContext('2d', {willReadFrequently:true});
  ctx.drawImage(camImg, 0, 0, 64, 48);
  const d = ctx.getImageData(0, 0, 64, 48).data;
  const gray = new Uint8Array(64*48);
  for (let i=0,j=0; i<d.length; i+=4,j++) gray[j] = (d[i]*3 + d[i+1]*6 + d[i+2]) / 10;
  if (state.prevGray) {
    let sx=0, sy=0, cnt=0;
    for (let y=0; y<48; y++) for (let x=0; x<64; x++) {
      if (Math.abs(gray[y*64+x] - state.prevGray[y*64+x]) > 28) { sx += x; sy += y; cnt++; }
    }
    if (cnt > 25) {
      const nx = (sx/cnt)/64 - 0.5;
      const ny = 0.5 - (sy/cnt)/48;
      if (Math.abs(nx) > 0.1 || Math.abs(ny) > 0.12) nudge(Math.round(-nx * 36), Math.round(-ny * 12));
    }
  }
  state.prevGray = gray;
}

/* 284x240 Canvas Studio */
const dctx = drawCanvas.getContext('2d');
function initSwatches() {
  swatchRow.innerHTML = SWATCHES.map(c =>
    `<div class="swatch ${c===state.brushColor?'active':''}" style="background:${c}" onclick="selectColor('${c}')"></div>`
  ).join('');
}
function selectColor(c) {
  state.brushColor = c; brushColor.value = c;
  swatchRow.querySelectorAll('.swatch').forEach(s => s.classList.toggle('active', s.style.background === c));
}
function setBrush(sz) {
  state.brushSize = sz;
}
function clearDrawCanvas() {
  const g = dctx.createLinearGradient(0, 0, 284, 240);
  g.addColorStop(0, '#0b1020'); g.addColorStop(1, '#111827');
  dctx.fillStyle = g; dctx.fillRect(0, 0, 284, 240);
  dctx.fillStyle = '#ff6b2b'; dctx.font = 'bold 20px -apple-system,PingFang SC,sans-serif';
  dctx.textAlign = 'center'; dctx.fillText('DESKBOT', 142, 114);
  dctx.fillStyle = '#94a3b8'; dctx.font = '13px -apple-system,PingFang SC,sans-serif';
  dctx.fillText('手绘 · 贴字 · 拖拽传图', 142, 142);
  dctx.textAlign = 'start';
}
function canvasPt(ev) {
  const r = drawCanvas.getBoundingClientRect();
  return [(ev.clientX - r.left) * 284 / r.width, (ev.clientY - r.top) * 240 / r.height];
}
drawCanvas.addEventListener('pointerdown', ev => {
  state.drawing = true; drawCanvas.setPointerCapture(ev.pointerId);
  const [x, y] = canvasPt(ev);
  dctx.beginPath(); dctx.moveTo(x, y);
  dctx.strokeStyle = state.brushColor; dctx.lineWidth = state.brushSize;
  dctx.lineCap = 'round'; dctx.lineJoin = 'round';
});
drawCanvas.addEventListener('pointermove', ev => {
  if (!state.drawing) return;
  const [x, y] = canvasPt(ev); dctx.lineTo(x, y); dctx.stroke();
});
drawCanvas.addEventListener('pointerup', () => state.drawing = false);

function stampText() {
  const txt = canvasText.value.trim();
  if (!txt) return;
  dctx.fillStyle = state.brushColor;
  dctx.font = 'bold 28px -apple-system,PingFang SC,sans-serif';
  dctx.textAlign = 'center'; dctx.fillText(txt, 142, 132);
  dctx.textAlign = 'start';
}
function loadUploadImage(file) {
  if (!file) return;
  const img = new Image();
  img.onload = () => {
    const scale = Math.max(284 / img.width, 240 / img.height);
    const w = img.width * scale, h = img.height * scale;
    dctx.drawImage(img, (284 - w) / 2, (240 - h) / 2, w, h);
    URL.revokeObjectURL(img.src);
    toast('图片已载入画布，点击「推送到小歪屏幕」生效');
  };
  img.src = URL.createObjectURL(file);
}
imgDrop.addEventListener('dragover', e => { e.preventDefault(); imgDrop.classList.add('dragover'); });
imgDrop.addEventListener('dragleave', () => imgDrop.classList.remove('dragover'));
imgDrop.addEventListener('drop', e => { e.preventDefault(); imgDrop.classList.remove('dragover'); loadUploadImage(e.dataTransfer.files[0]); });

async function pushCanvasToDevice() {
  const b64 = drawCanvas.toDataURL('image/jpeg', 0.84).split(',')[1];
  const r = await api('/api/image/push', {jpeg_b64: b64, duration_ms: +imgDur.value});
  toast(r.ok ? '自定义画布已推送到小歪屏幕' : '推送失败：' + (r.error || '请检查连接'), r.ok ? 'ok' : 'err');
}


/* Agent Chat & Protocol Wire Inspector */
let wireFilter = 'all';
let selectedWireSeq = null;
let lastChatSig = '';
let lastWireSig = '';
let wireFrameMap = new Map();

function escHtml(s) {
  return String(s).replace(/[&<>"']/g, c => ({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;',"'":'&#39;'}[c]));
}
function setWireFilter(f) {
  wireFilter = f;
  wireFilterBar.querySelectorAll('button').forEach(b => {
    const on = b.dataset.wf === f;
    b.className = `btn sm ${on ? 'active-chip' : 'subtle'}`;
  });
  lastWireSig = '';
  refreshAgentStream();
}
function selectWireFrame(seq) {
  selectedWireSeq = seq;
  const f = wireFrameMap.get(seq);
  wireList.querySelectorAll('.wire-row').forEach(r => r.classList.toggle('selected', +r.dataset.seq === seq));
  if (!f) return;
  inspectorTitle.textContent = `#${f.seq} · ${f.ts} · ${f.dir.toUpperCase()} · ${f.ptype.toUpperCase()} (${f.size || 0} B)`;
  inspectorBox.textContent = f.payload != null ? JSON.stringify(f.payload, null, 2) : f.summary;
}
function copyInspectorJson() {
  if (!navigator.clipboard) return toast('当前浏览器不支持剪贴板 API', 'err');
  navigator.clipboard.writeText(inspectorBox.textContent).then(() => toast('已复制报文 JSON'));
}
async function sendCloudChat(presetText) {
  const txt = (presetText !== undefined ? presetText : cloudChatInput.value).trim();
  if (!txt) return;
  if (presetText === undefined) cloudChatInput.value = '';
  const r = await api('/api/speak', {text: txt, via_cloud: true});
  if (r.ok) {
    toast('已通过 USB 代理发送给小智云端');
    setTimeout(refreshAgentStream, 400);
  }
}
async function closeCloudBridge() {
  await api('/api/chat/close', {});
  toast('已断开当前云端语音会话');
  refreshAgentStream();
}
async function clearAgentStream() {
  await api('/api/chat/clear', {});
  selectedWireSeq = null;
  lastChatSig = '';
  lastWireSig = '';
  wireFrameMap.clear();
  inspectorBox.textContent = '// 已清空记录';
  toast('对话记录与协议流已清空');
  refreshAgentStream();
}

async function refreshAgentStream() {
  const data = await api('/api/chat/stream');
  const st = data.stats || {};
  const active = !!st.active;
  navAgentLive.style.display = active ? 'inline-block' : 'none';
  navAgentLive.className = `led ${active ? 'on' : ''}`;

  if (!document.getElementById('view-agent').classList.contains('active')) return;

  agStatusBadge.className = `wifi-chip ${active ? 'on' : 'off'}`;
  agStatusLed.className = `led ${active ? 'on' : ''}`;
  agStatusTxt.textContent = active ? '云端会话进行中' : '待机 · 等待「小贝小贝」';
  if (st.ws_url) agWsUrl.textContent = st.ws_url;
  agSid.textContent = st.session_id || '--';
  agTxOpus.textContent = `${st.tx_audio_frames || 0} 帧 · ${((st.tx_audio_bytes || 0) / 1024).toFixed(1)} KB`;
  agRxOpus.textContent = `${st.rx_audio_frames || 0} 帧 · ${((st.rx_audio_bytes || 0) / 1024).toFixed(1)} KB`;

  const msgs = data.chat_messages || [];
  agMsgCount.textContent = `${msgs.length} 条`;
  const lastM = msgs[msgs.length - 1];
  const chatSig = lastM ? `${msgs.length}:${lastM.seq}:${lastM.rev || 0}:${lastM.streaming ? 1 : 0}` : '0';
  if (chatSig !== lastChatSig) {
    lastChatSig = chatSig;
    const nearBottom = chatFeed.scrollHeight - chatFeed.scrollTop - chatFeed.clientHeight < 64;
    if (!msgs.length) {
      chatFeed.innerHTML = `<div class="chat-empty">对着小歪喊一声 <b style="color:var(--text)">「小贝小贝」</b>，或在下方点击快捷唤醒触发云端对话。<br>对话内容、情绪标签与工具调用都会在这里实时呈现。</div>`;
    } else {
      chatFeed.innerHTML = msgs.map(m => {
        if (m.role === 'system') {
          return `<div class="msg-row system"><div class="msg-bubble">── ${escHtml(m.ts)} · ${escHtml(m.text)} ──</div></div>`;
        }
        const emoMeta = m.emotion && EMO_META[m.emotion] ? `<span class="emo-pill">${EMO_META[m.emotion][0]} ${EMO_META[m.emotion][1]}</span>` : '';
        const who = m.role === 'user' ? '你' : (m.role === 'assistant' ? '小歪 · 模型' : 'MCP 工具');
        const cursor = m.streaming ? '<span class="stream-cursor"></span>' : '';
        return `<div class="msg-row ${m.role}">
          <div class="msg-meta"><span>${who}</span><span>${escHtml(m.ts)}</span>${emoMeta}</div>
          <div class="msg-bubble">${escHtml(m.text)}${cursor}</div>
        </div>`;
      }).join('');
    }
    if (nearBottom) chatFeed.scrollTop = chatFeed.scrollHeight;
  }

  const allFrames = data.proto_frames || [];
  wireFrameMap.clear();
  for (const f of allFrames) wireFrameMap.set(f.seq, f);

  const filtered = allFrames.filter(f => {
    if (wireFilter === 'all') return true;
    if (wireFilter === 'json') return f.channel === 'json' || f.channel === 'ota' || f.channel === 'ws';
    if (wireFilter === 'mcp') return f.ptype === 'mcp';
    if (wireFilter === 'opus') return f.ptype === 'opus';
    return true;
  });
  wireCount.textContent = `${filtered.length} 帧`;
  const lastF = filtered[filtered.length - 1];
  const wireSig = lastF ? `${filtered.length}:${lastF.seq}:${lastF.size}:${lastF.ts}` : '0';
  if (wireSig !== lastWireSig) {
    lastWireSig = wireSig;
    if (!filtered.length) {
      wireList.innerHTML = `<div class="chat-empty" style="padding:48px 16px">当前过滤条件下暂无协议帧</div>`;
    } else {
      wireList.innerHTML = filtered.map(f => {
        const dirLbl = f.dir === 'tx' ? '↑ TX' : (f.dir === 'rx' ? '↓ RX' : (f.dir === 'err' ? '✕ ERR' : '● SYS'));
        const sz = f.size ? (f.size >= 1024 ? `${(f.size/1024).toFixed(1)}K` : `${f.size}B`) : '--';
        const sel = selectedWireSeq === f.seq ? ' selected' : '';
        return `<div class="wire-row${sel}" data-seq="${f.seq}" onclick="selectWireFrame(${f.seq})">
          <span class="dir-badge ${f.dir}">${dirLbl}</span>
          <span class="wire-ts">${escHtml(f.ts)}</span>
          <span class="wire-type">${escHtml(f.ptype)}</span>
          <span class="wire-sum">${escHtml(f.summary)}</span>
          <span class="wire-sz">${sz}</span>
        </div>`;
      }).join('');
      if (chkWireAuto.checked) wireList.scrollTop = wireList.scrollHeight;
      if (selectedWireSeq != null && wireFrameMap.has(selectedWireSeq)) {
        const cur = wireFrameMap.get(selectedWireSeq);
        inspectorBox.textContent = cur.payload != null ? JSON.stringify(cur.payload, null, 2) : cur.summary;
      }
    }
  }
}

/* Serial Terminal & Firmware Log Viewer */
const SER_LEVEL_RANK = { E: 1, W: 2, I: 3, D: 4, V: 5 };
const serState = {
  entries: [],
  lastSeq: 0,
  mode: 'default',
  level: 'all',
  query: '',
  paused: false,
  pendingCount: 0,
  polling: false,
  dirty: false,
  history: [],
  histIdx: -1,
  histDraft: '',
  expandedSeqs: new Set(),
  lastSeenErrCount: 0,
};
try {
  const savedHist = JSON.parse(localStorage.getItem('deskbot_serial_hist') || '[]');
  if (Array.isArray(savedHist)) serState.history = savedHist.slice(0, 80);
} catch (_) {}

function saveSerialHistory() {
  try { localStorage.setItem('deskbot_serial_hist', JSON.stringify(serState.history.slice(0, 80))); } catch (_) {}
}

function matchesSerialFilter(e) {
  if (serState.mode === 'default') {
    if (e.kind === 'poll') return false;
  } else if (serState.mode === 'logs') {
    if (e.kind !== 'log' && e.kind !== 'sys') return false;
  } else if (serState.mode === 'proto') {
    if (e.kind !== 'proto' && e.kind !== 'poll' && e.kind !== 'manual') return false;
  }
  if (serState.level !== 'all' && e.kind === 'log') {
    const maxRank = SER_LEVEL_RANK[serState.level] || 99;
    const entryRank = SER_LEVEL_RANK[e.level] || 99;
    if (entryRank > maxRank) return false;
  } else if (serState.level !== 'all' && e.kind !== 'log' && e.kind !== 'sys') {
    return false;
  }
  if (serState.query) {
    const hay = `${e.tag || ''} ${e.text || ''} ${e.meta || ''}`.toLowerCase();
    if (!hay.includes(serState.query)) return false;
  }
  return true;
}

function highlightQuery(str) {
  const safe = escHtml(str);
  if (!serState.query) return safe;
  const escapedQ = serState.query.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
  return safe.replace(new RegExp(escapedQ, 'gi'), m => `<mark class="ser-mark">${m}</mark>`);
}

function formatSerialEntryHtml(e) {
  let badgeCls = 'b-RAW';
  let badgeTxt = 'RAW';
  let rowCls = `ser-line kind-${e.kind}`;
  if (e.kind === 'log') {
    if (e.level) {
      badgeCls = `b-${e.level}`;
      badgeTxt = e.level;
      rowCls += ` lvl-${e.level}`;
    }
  } else if (e.kind === 'manual') {
    badgeCls = 'b-TX';
    badgeTxt = '↑ TX';
  } else if (e.kind === 'proto') {
    badgeCls = e.dir === 'tx' ? 'b-TX' : 'b-JSON';
    badgeTxt = e.dir === 'tx' ? '↑ JSON' : '↓ JSON';
  } else if (e.kind === 'poll') {
    badgeCls = 'b-POLL';
    badgeTxt = e.dir === 'tx' ? '↑ POLL' : '↓ POLL';
  } else if (e.kind === 'sys') {
    badgeCls = 'b-SYS';
    badgeTxt = 'SYS';
    if (e.level) rowCls += ` lvl-${e.level}`;
  }

  const isJsonLike = (e.kind === 'proto' || e.kind === 'poll' || e.kind === 'manual') && (e.text || '').trim().startsWith('{');
  let displayMsg = e.kind === 'log' && e.tag ? e.msg : e.text;
  if (isJsonLike && serState.expandedSeqs.has(e.seq)) {
    try { displayMsg = JSON.stringify(JSON.parse(e.text), null, 2); } catch (_) {}
  }
  const mcuHtml = e.mcu_ms != null ? `<span class="ser-mcu">(${e.mcu_ms})</span>` : '';
  const tagHtml = e.tag && e.kind === 'log' ? `<span class="ser-tag">${highlightQuery(e.tag)}</span>` : '';
  const metaHtml = e.meta ? `<span class="ser-meta">${escHtml(e.meta)}</span>` : '';
  const jsonBtn = isJsonLike
    ? `<button class="ser-json-btn" onclick="toggleSerialJson(${e.seq})" title="展开/收起格式化 JSON">{}</button>`
    : '';

  return `<div class="${rowCls}" data-seq="${e.seq}">`
    + `<span class="ser-ts">${escHtml(e.ts || '')}</span>`
    + `<span class="ser-badge ${badgeCls}">${badgeTxt}</span>`
    + mcuHtml + tagHtml
    + `<span class="ser-msg">${highlightQuery(displayMsg || '')}</span>`
    + metaHtml + jsonBtn
    + `</div>`;
}

function renderSerialTerminal(full = true, appended = []) {
  if (full) {
    const filtered = serState.entries.filter(matchesSerialFilter);
    serVisibleCnt.textContent = `${filtered.length} / ${serState.entries.length} 行`;
    if (!filtered.length) {
      const emptyMsg = serState.entries.length
        ? '当前过滤条件下没有匹配的串口日志。'
        : '正在监听 ESP32-S3 USB Serial/JTAG 日志输出…<br>在下方输入原始串口文本 / JSON，或输入 <b style="color:var(--text)">/help</b> 查看快捷交互指令。';
      serialTerm.innerHTML = `<div class="chat-empty" style="padding:56px 16px">${emptyMsg}</div>`;
    } else {
      serialTerm.innerHTML = filtered.map(formatSerialEntryHtml).join('');
    }
  } else if (appended.length) {
    const matched = appended.filter(matchesSerialFilter);
    const totalVisible = serState.entries.filter(matchesSerialFilter).length;
    serVisibleCnt.textContent = `${totalVisible} / ${serState.entries.length} 行`;
    if (matched.length) {
      if (serialTerm.querySelector('.chat-empty')) serialTerm.innerHTML = '';
      serialTerm.insertAdjacentHTML('beforeend', matched.map(formatSerialEntryHtml).join(''));
      while (serialTerm.children.length > 2500) {
        serialTerm.removeChild(serialTerm.firstElementChild);
      }
    }
  }
  if (chkSerAuto.checked && !serState.paused) {
    serialTerm.scrollTop = serialTerm.scrollHeight;
    btnSerBottom.style.display = 'none';
  }
}

function toggleSerialJson(seq) {
  if (serState.expandedSeqs.has(seq)) serState.expandedSeqs.delete(seq);
  else serState.expandedSeqs.add(seq);
  const entry = serState.entries.find(e => e.seq === seq);
  const row = serialTerm.querySelector(`.ser-line[data-seq="${seq}"]`);
  if (entry && row) row.outerHTML = formatSerialEntryHtml(entry);
}

function setSerialMode(mode) {
  serState.mode = mode;
  serModeBar.querySelectorAll('button').forEach(b => {
    b.className = `btn sm ${b.dataset.sm === mode ? 'active-chip' : 'subtle'}`;
  });
  renderSerialTerminal(true);
}

function setSerialLevel(lvl) {
  serState.level = lvl;
  serLvlBar.querySelectorAll('button').forEach(b => {
    b.className = `btn sm ${b.dataset.sl === lvl ? 'active-chip' : 'subtle'}`;
  });
  renderSerialTerminal(true);
}

function onSerialSearchInput() {
  serState.query = serSearch.value.trim().toLowerCase();
  serSearchClear.style.display = serState.query ? 'inline-block' : 'none';
  renderSerialTerminal(true);
}

function clearSerialSearch() {
  serSearch.value = '';
  onSerialSearchInput();
  serSearch.focus();
}

function toggleSerialTs() {
  serialTerm.classList.toggle('hide-ts', !chkSerTs.checked);
}

function onSerialAutoChange() {
  if (chkSerAuto.checked && !serState.paused) {
    serialTerm.scrollTop = serialTerm.scrollHeight;
    btnSerBottom.style.display = 'none';
  }
}

function toggleSerialPause() {
  serState.paused = !serState.paused;
  if (!serState.paused) {
    serState.pendingCount = 0;
    btnSerPause.textContent = '暂停';
    btnSerPause.className = 'btn sm subtle';
    renderSerialTerminal(true);
  } else {
    btnSerPause.textContent = '继续';
    btnSerPause.className = 'btn sm active-chip';
  }
}

function scrollSerialToBottom() {
  chkSerAuto.checked = true;
  serialTerm.scrollTop = serialTerm.scrollHeight;
  btnSerBottom.style.display = 'none';
}

serialTerm.addEventListener('scroll', () => {
  const dist = serialTerm.scrollHeight - serialTerm.scrollTop - serialTerm.clientHeight;
  const atBottom = dist < 36;
  if (!atBottom && chkSerAuto.checked) {
    chkSerAuto.checked = false;
  } else if (atBottom && !chkSerAuto.checked && !serState.paused) {
    chkSerAuto.checked = true;
  }
  btnSerBottom.style.display = atBottom ? 'none' : 'inline-flex';
});

async function refreshSerialLogs(forceView = false) {
  const isActive = document.getElementById('view-serial').classList.contains('active');
  if (!isActive && !forceView) return;
  if (serState.polling) return;
  serState.polling = true;
  try {
    const data = await api(`/api/serial/logs?after=${serState.lastSeq}&limit=800`);
    if (!data || !data.ok) return;
    const st = data.stats || {};
    serConnBadge.className = `wifi-chip ${data.connected ? 'on' : 'off'}`;
    serConnLed.className = `led ${data.connected ? 'on' : ''}`;
    serConnTxt.textContent = data.connected ? `已连接 · ${data.port || 'USB'}` : '等待 USB 串口连接…';
    serRxStat.textContent = `${st.rx_lines || 0} 行 · ${((st.rx_bytes || 0) / 1024).toFixed(1)} KB`;
    serTxStat.textContent = `${st.tx_lines || 0} 行 · ${((st.tx_bytes || 0) / 1024).toFixed(1)} KB`;
    serErrWarn.textContent = `${st.error_count || 0} E / ${st.warn_count || 0} W`;
    const mediaSup = (st.rx_media_suppressed || 0) + (st.tx_media_suppressed || 0);
    serMediaTag.style.display = mediaSup > 0 ? 'inline-flex' : 'none';
    serMediaCnt.textContent = String(mediaSup);

    if (isActive) {
      serState.lastSeenErrCount = st.error_count || 0;
      navSerialErr.style.display = 'none';
    } else if ((st.error_count || 0) > serState.lastSeenErrCount) {
      navSerialErr.textContent = String((st.error_count || 0) - serState.lastSeenErrCount);
      navSerialErr.style.display = 'inline-flex';
    }

    const incoming = data.entries || [];
    if (data.truncated || serState.lastSeq === 0) {
      serState.entries = incoming;
      serState.lastSeq = data.last_seq || 0;
      if (!isActive) serState.dirty = true;
      else if (!serState.paused) renderSerialTerminal(true);
      else { serState.pendingCount += incoming.length; btnSerPause.textContent = `继续 (+${serState.pendingCount})`; }
    } else if (incoming.length) {
      serState.entries.push(...incoming);
      if (serState.entries.length > 2500) serState.entries = serState.entries.slice(-2500);
      serState.lastSeq = data.last_seq || serState.lastSeq;
      if (!isActive) serState.dirty = true;
      else if (!serState.paused) renderSerialTerminal(false, incoming);
      else { serState.pendingCount += incoming.length; btnSerPause.textContent = `继续 (+${serState.pendingCount})`; }
    } else if (isActive && forceView && !serState.paused && (serState.dirty || !serialTerm.querySelector('.ser-line'))) {
      serState.dirty = false;
      renderSerialTerminal(true);
    }
  } finally {
    serState.polling = false;
  }
}

async function sendSerialInput(overrideText) {
  const text = overrideText !== undefined ? overrideText : serialInput.value;
  if (!text || !text.trim()) return;
  const trimmed = text.trim();
  if (overrideText === undefined) {
    serialInput.value = '';
    if (!serState.history.length || serState.history[0] !== trimmed) {
      serState.history.unshift(trimmed);
      if (serState.history.length > 80) serState.history.pop();
      saveSerialHistory();
    }
    serState.histIdx = -1;
    serState.histDraft = '';
  }
  const r = await api('/api/serial/send', {
    text,
    eol: serialEol.value,
    allow_shortcuts: chkSerShortcut.checked,
  });
  if (!r.ok) {
    toast(r.error || '串口发送失败', 'err');
  } else if (r.action === 'clear') {
    serState.entries = [];
    serState.pendingCount = 0;
    renderSerialTerminal(true);
  }
  setTimeout(() => refreshSerialLogs(true), 80);
}

function runSerialPreset(cmd, ev) {
  if (ev && ev.shiftKey) {
    serialInput.value = cmd;
    serialInput.focus();
    return;
  }
  sendSerialInput(cmd);
}

function onSerialInputKey(ev) {
  if (ev.key === 'Enter') {
    ev.preventDefault();
    sendSerialInput();
    return;
  }
  if (ev.key === 'ArrowUp') {
    if (!serState.history.length) return;
    ev.preventDefault();
    if (serState.histIdx === -1) serState.histDraft = serialInput.value;
    serState.histIdx = Math.min(serState.history.length - 1, serState.histIdx + 1);
    serialInput.value = serState.history[serState.histIdx];
  } else if (ev.key === 'ArrowDown') {
    if (serState.histIdx === -1) return;
    ev.preventDefault();
    serState.histIdx -= 1;
    serialInput.value = serState.histIdx < 0 ? serState.histDraft : serState.history[serState.histIdx];
  }
}

async function clearSerialLogs() {
  await api('/api/serial/clear', {});
  serState.entries = [];
  serState.pendingCount = 0;
  serState.expandedSeqs.clear();
  serState.lastSeenErrCount = 0;
  navSerialErr.style.display = 'none';
  if (serState.paused) btnSerPause.textContent = '继续';
  renderSerialTerminal(true);
  toast('串口终端缓冲已清空');
}

async function reconnectSerial() {
  await api('/api/serial/reconnect', {});
  toast('正在重连 USB 串口…');
  setTimeout(() => { refreshSerialLogs(true); refreshDevice(); }, 600);
}

function exportSerialLogs() {
  const rows = serState.entries.filter(matchesSerialFilter);
  if (!rows.length) return toast('当前没有可导出的日志', 'err');
  const content = rows.map(e => `[${e.ts}] [${e.dir.toUpperCase()}/${e.kind}${e.level ? ':' + e.level : ''}] ${e.text}`).join('\n') + '\n';
  const blob = new Blob([content], { type: 'text/plain;charset=utf-8' });
  const a = document.createElement('a');
  const now = new Date();
  const stamp = `${now.getFullYear()}${String(now.getMonth()+1).padStart(2,'0')}${String(now.getDate()).padStart(2,'0')}-${String(now.getHours()).padStart(2,'0')}${String(now.getMinutes()).padStart(2,'0')}${String(now.getSeconds()).padStart(2,'0')}`;
  a.href = URL.createObjectURL(blob);
  a.download = `deskbot-serial-${stamp}.log`;
  a.click();
  setTimeout(() => URL.revokeObjectURL(a.href), 1000);
  toast(`已导出 ${rows.length} 行日志`);
}

/* Theme Switcher */
const THEME_NAMES = {
  system: '跟随系统',
  dark: '暗夜曜石',
  light: '极简浅白',
  paper: '暖沙纸墨',
  nord: '青蓝极光',
  emerald: '赛博翡翠',
};
const THEME_MEDIA = window.matchMedia ? window.matchMedia('(prefers-color-scheme: light)') : null;

function resolveTheme(mode) {
  if (mode === 'system') {
    return THEME_MEDIA && THEME_MEDIA.matches ? 'light' : 'dark';
  }
  return THEME_NAMES[mode] ? mode : 'dark';
}

function updateThemeUI(mode, resolved) {
  themeMenu.querySelectorAll('.theme-opt').forEach(el => {
    el.classList.toggle('active', el.dataset.tm === mode);
  });
  const isLight = resolved === 'light' || resolved === 'paper';
  themeBtnIcon.innerHTML = isLight
    ? '<circle cx="12" cy="12" r="4"/><path d="M12 2v2M12 20v2M4.93 4.93l1.41 1.41M17.66 17.66l1.41 1.41M2 12h2M20 12h2M4.93 19.07l1.41-1.41M17.66 6.34l1.41-1.41"/>'
    : '<path d="M21 12.79A9 9 0 1111.21 3 7 7 0 0021 12.79z"/>';
  btnTheme.title = `当前主题：${THEME_NAMES[mode] || mode}（点击切换）`;
}

function applyTheme(mode, silent = false) {
  const validMode = THEME_NAMES[mode] ? mode : 'dark';
  const resolved = resolveTheme(validMode);
  document.documentElement.dataset.themeMode = validMode;
  document.documentElement.dataset.theme = resolved;
  try { localStorage.setItem('deskbot_theme', validMode); } catch (_) {}
  updateThemeUI(validMode, resolved);
  if (!silent) toast(`已切换主题：${THEME_NAMES[validMode]}`);
}

function setTheme(mode) {
  applyTheme(mode, false);
  closeThemeMenu();
}

function toggleThemeMenu(ev) {
  if (ev) ev.stopPropagation();
  const open = themeMenu.classList.toggle('open');
  btnTheme.setAttribute('aria-expanded', open ? 'true' : 'false');
}

function closeThemeMenu() {
  themeMenu.classList.remove('open');
  btnTheme.setAttribute('aria-expanded', 'false');
}

document.addEventListener('click', ev => {
  if (!themeWrap.contains(ev.target)) closeThemeMenu();
});
document.addEventListener('keydown', ev => {
  if (ev.key === 'Escape') closeThemeMenu();
});
if (THEME_MEDIA) {
  const onSysTheme = () => {
    if ((document.documentElement.dataset.themeMode || 'dark') === 'system') {
      applyTheme('system', true);
    }
  };
  if (THEME_MEDIA.addEventListener) THEME_MEDIA.addEventListener('change', onSysTheme);
  else if (THEME_MEDIA.addListener) THEME_MEDIA.addListener(onSysTheme);
}
applyTheme(document.documentElement.dataset.themeMode || 'dark', true);

initSwatches();
setInterval(refreshAgentStream, 550);
setInterval(() => refreshSerialLogs(false), 400);
setInterval(() => {
  if (!document.getElementById('view-serial').classList.contains('active')) {
    refreshSerialLogs(true);
  }
}, 2500);
clearDrawCanvas();
renderHeadUI(90, 94);
refreshAll();
setInterval(refreshState, 2000);
setInterval(refreshDevice, 3500);
