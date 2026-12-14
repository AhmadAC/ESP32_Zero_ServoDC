let servoControllers = [];
let pendingAngleCommands = {};
let servoThrottleTimer = null;
let masterAngleThrottleTimer = null;
let pendingMasterAngle = null;
let autoRetractState = true;
let sideTrimL = 0;
let sideTrimR = 0;

function saveServosToStorage() {
  try {
    localStorage.setItem("esp32_servo_controllers", JSON.stringify(servoControllers));
  } catch (e) {}
}

// ---------------------------------------------------------------------------
// 360-degree (continuous rotation) servo support
// ---------------------------------------------------------------------------
const CONT_STOP = 90;
const CONT_DEADBAND = 3;

function isContinuous(s) {
  return !!s && s.type === "cont";
}

function encodeServoName(name, type) {
  const clean = String(name).replace(/^c~/, "");
  return type === "cont" ? "c~" + clean : clean;
}

function decodeServoName(raw) {
  const str = String(raw || "");
  if (str.startsWith("c~")) return { name: str.substring(2), type: "cont" };
  return { name: str, type: "pos" };
}

function speedFromAngle(angle) {
  return Math.max(-100, Math.min(100, Math.round((angle - CONT_STOP) / 0.9)));
}

function angleFromSpeed(speed) {
  return Math.max(0, Math.min(180, Math.round(CONT_STOP + speed * 0.9)));
}

function speedLabel(speed) {
  if (speed === 0) return "STOPPED";
  return (speed > 0 ? "FWD " : "REV ") + Math.abs(speed) + "%";
}

function getNextAvailableServoId() {
  const used = new Set(servoControllers.map(s => s.id));
  for (let i = 0; i < 8; i++) {
    if (!used.has(i)) return i;
  }
  return servoControllers.length;
}

function initServosStorage() {
  try {
    const stored = localStorage.getItem("esp32_servo_controllers");
    if (stored) {
      const parsed = JSON.parse(stored);
      if (Array.isArray(parsed) && parsed.length > 0) {
        servoControllers = parsed;
      }
    }
  } catch (e) {}

  if (servoControllers.length === 0) {
    servoControllers = [
      { id: 0, active: true, gpio: 4, side: "C", angle: 0, trim: 0, min: 0, max: 180, inv: false, name: "MainClaw", type: "pos" }
    ];
    saveServosToStorage();
  }

  renderServoControllersList();
}

function updateMasterSliderDisplay(ang) {
  let num = parseInt(ang, 10);
  if (isNaN(num)) num = 0;
  if (num < 0) num = 0;
  if (num > 180) num = 180;

  const lbl = document.getElementById("master-ang-val");
  const sl = document.getElementById("master-angle-slider");
  if (lbl) lbl.innerHTML = `Angle: ${num}&deg;`;
  if (sl && document.activeElement !== sl) sl.value = num;
}

function onMasterSliderChanged(val) {
  const num = parseInt(val, 10);
  updateMasterSliderDisplay(num);
  pendingMasterAngle = num;

  if (!masterAngleThrottleTimer) {
    masterAngleThrottleTimer = setTimeout(() => {
      masterAngleThrottleTimer = null;
      if (pendingMasterAngle !== null) {
        sendCommand(String(pendingMasterAngle));
        pendingMasterAngle = null;
      }
    }, 35);
  }
}

function setMasterAnglePreset(ang) {
  updateMasterSliderDisplay(ang);
  sendCommand(String(ang));
}

function renderServoControllersList() {
  const container = document.getElementById("servo-list-container");
  const badge = document.getElementById("active-servo-badge");
  if (badge) badge.innerText = String(servoControllers.length);
  if (!container) return;

  if (servoControllers.length === 0) {
    container.innerHTML = '<div style="font-size:11px; color:rgba(255,255,255,0.4); font-style:italic;">No active servo controllers. Click "+ Add Servo" above.</div>';
    return;
  }

  container.innerHTML = "";
  servoControllers.forEach(s => {
    const card = document.createElement("div");
    card.className = "servo-card";
    const sideBadge = s.side === "L" ? "LEFT" : (s.side === "R" ? "RIGHT" : "CENTER");

    if (isContinuous(s)) {
      const spd = speedFromAngle(s.angle);
      card.innerHTML = `
      <div style="display:flex; justify-content:space-between; align-items:center;">
        <div>
          <span style="font-size:12px; font-weight:700; color:#f8fafc;">${escapeHtml(s.name)}</span>
          <span style="font-size:9px; font-weight:700; color:#0f172a; background:#a78bfa; border-radius:4px; padding:1px 5px; margin-left:6px;">360&deg;</span>
          <span style="font-size:10px; color:#94a3b8; margin-left:6px;">GPIO ${s.gpio} | [${sideBadge}]</span>
        </div>
        <div style="display:flex; align-items:center; gap:6px;">
          <span id="srv-ang-disp-${s.id}" style="font-size:11px; font-family:monospace; font-weight:700; color:${spd === 0 ? "#94a3b8" : "#38bdf8"};">${speedLabel(spd)}</span>
          <button type="button" class="trim-btn" style="padding:4px 7px;" onclick="openEditServoDialog(${s.id})">Edit</button>
          <button type="button" class="trim-btn" style="padding:4px 7px; background:#dc2626;" onclick="deleteServoController(${s.id})">Delete</button>
        </div>
      </div>
      <div style="display:flex; align-items:center; gap:8px;">
        <span style="font-size:9px; color:#94a3b8; font-weight:700;">REV</span>
        <input id="srv-slider-${s.id}" type="range" min="-100" max="100" step="1" value="${spd}" oninput="onContinuousSliderChanged(${s.id}, this.value)">
        <span style="font-size:9px; color:#94a3b8; font-weight:700;">FWD</span>
      </div>
      <div style="display:flex; gap:6px;">
        <button type="button" class="trim-btn" style="flex:1; padding:6px 4px;" onclick="setContinuousSpeed(${s.id}, -60)">
          <svg width="10" height="10" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round">
            <polyline points="15 18 9 12 15 6"></polyline>
          </svg>
          <span>Rev</span>
        </button>
        <button type="button" class="trim-btn" style="flex:1; padding:6px 4px; background:#dc2626; font-weight:700;" onclick="stopContinuousServo(${s.id})">
          <svg width="10" height="10" viewBox="0 0 24 24" fill="currentColor">
            <rect x="5" y="5" width="14" height="14" rx="2"></rect>
          </svg>
          <span>STOP</span>
        </button>
        <button type="button" class="trim-btn" style="flex:1; padding:6px 4px;" onclick="setContinuousSpeed(${s.id}, 60)">
          <span>Fwd</span>
          <svg width="10" height="10" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round">
            <polyline points="9 18 15 12 9 6"></polyline>
          </svg>
        </button>
      </div>
      <div style="display:flex; justify-content:space-between; align-items:center; font-size:10px; color:#94a3b8;">
        <span>Stop point trim:</span>
        <span style="display:flex; align-items:center; gap:6px;">
          <button type="button" class="trim-btn" style="padding:3px 9px;" onclick="nudgeServoTrim(${s.id}, -1)">
            <svg width="8" height="8" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="3"><line x1="5" y1="12" x2="19" y2="12"></line></svg>
          </button>
          <strong style="color:#f59e0b; min-width:24px; text-align:center;">${(s.trim > 0 ? "+" : "") + s.trim}</strong>
          <button type="button" class="trim-btn" style="padding:3px 9px;" onclick="nudgeServoTrim(${s.id}, 1)">
            <svg width="8" height="8" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="3"><line x1="12" y1="5" x2="12" y2="19"></line><line x1="5" y1="12" x2="19" y2="12"></line></svg>
          </button>
        </span>
      </div>
    `;
      container.appendChild(card);
      return;
    }

    card.innerHTML = `
      <div style="display:flex; justify-content:space-between; align-items:center;">
        <div>
          <span style="font-size:12px; font-weight:700; color:#f8fafc;">${escapeHtml(s.name)}</span>
          <span style="font-size:10px; color:#94a3b8; margin-left:6px;">GPIO ${s.gpio} | [${sideBadge}]</span>
        </div>
        <div style="display:flex; align-items:center; gap:6px;">
          <span id="srv-ang-disp-${s.id}" style="font-size:11px; font-family:monospace; font-weight:700; color:#38bdf8;">${s.angle}&deg;</span>
          <button type="button" class="trim-btn" style="padding:4px 7px;" onclick="openEditServoDialog(${s.id})">Edit</button>
          <button type="button" class="trim-btn" style="padding:4px 7px; background:#dc2626;" onclick="deleteServoController(${s.id})">Delete</button>
        </div>
      </div>
      <div style="display:flex; align-items:center; gap:8px;">
        <input type="range" min="${s.min}" max="${s.max}" value="${s.angle}" oninput="onServoSliderChanged(${s.id}, this.value)">
      </div>
      <div style="display:flex; justify-content:space-between; align-items:center; font-size:10px; color:#94a3b8;">
        <span>Range: ${s.min}&deg; - ${s.max}&deg; ${s.inv ? "(Inverted)" : ""}</span>
        <span>Trim: <strong style="color:#f59e0b;">${(s.trim > 0 ? "+" : "") + s.trim}</strong></span>
      </div>
    `;
    container.appendChild(card);
  });

  updateSideTrimDisplays();
}

function updateSideTrimDisplays() {
  const l = servoControllers.filter(s => s.side === "L");
  const r = servoControllers.filter(s => s.side === "R");
  sideTrimL = l.length > 0 ? l[0].trim : 0;
  sideTrimR = r.length > 0 ? r[0].trim : 0;

  const lblL = document.getElementById("side-trim-lbl-l");
  const lblR = document.getElementById("side-trim-lbl-r");
  if (lblL) lblL.innerText = (sideTrimL > 0 ? "+" : "") + sideTrimL;
  if (lblR) lblR.innerText = (sideTrimR > 0 ? "+" : "") + sideTrimR;
}

function queueServoAngle(id, angle) {
  pendingAngleCommands[id] = angle;
  if (!servoThrottleTimer) {
    servoThrottleTimer = setTimeout(async () => {
      servoThrottleTimer = null;
      const batch = pendingAngleCommands;
      pendingAngleCommands = {};
      for (const sId of Object.keys(batch)) {
        await sendCommand(`srv ${sId} ${batch[sId]}`);
      }
    }, 45);
  }
}

function onServoSliderChanged(id, val) {
  const lbl = document.getElementById(`srv-ang-disp-${id}`);
  if (lbl) lbl.innerText = val + "\u00B0";

  const item = servoControllers.find(s => s.id === id);
  if (item) item.angle = parseInt(val, 10);

  queueServoAngle(id, val);
}

function updateContinuousDisplay(id, speed) {
  const lbl = document.getElementById(`srv-ang-disp-${id}`);
  if (lbl) {
    lbl.innerText = speedLabel(speed);
    lbl.style.color = speed === 0 ? "#94a3b8" : "#38bdf8";
  }
  const sl = document.getElementById(`srv-slider-${id}`);
  if (sl && parseInt(sl.value, 10) !== speed) sl.value = speed;
}

function onContinuousSliderChanged(id, val) {
  let speed = parseInt(val, 10) || 0;
  if (Math.abs(speed) <= CONT_DEADBAND) speed = 0;
  const item = servoControllers.find(s => s.id === id);
  if (!item) return;
  item.angle = angleFromSpeed(speed);
  updateContinuousDisplay(id, speed);
  queueServoAngle(id, item.angle);
}

function setContinuousSpeed(id, speed) {
  const item = servoControllers.find(s => s.id === id);
  if (!item) return;
  item.angle = angleFromSpeed(speed);
  delete pendingAngleCommands[id];
  updateContinuousDisplay(id, speed);
  sendCommand(`srv ${id} ${item.angle}`);
}

function stopContinuousServo(id) {
  const item = servoControllers.find(s => s.id === id);
  if (!item) return;
  item.angle = CONT_STOP;
  delete pendingAngleCommands[id];
  updateContinuousDisplay(id, 0);
  sendCommand(`srv ${id} ${CONT_STOP}`);
  saveServosToStorage();
}

async function nudgeServoTrim(id, delta) {
  const s = servoControllers.find(item => item.id === id);
  if (!s) return;
  s.trim = Math.max(-45, Math.min(45, (s.trim || 0) + delta));
  s.angle = CONT_STOP;
  delete pendingAngleCommands[id];
  saveServosToStorage();
  renderServoControllersList();
  await sendCommand(`srv_cfg ${s.id} ${s.gpio} ${s.side} 0 180 ${s.trim} ${s.inv ? 1 : 0} ${encodeServoName(s.name, s.type)}`);
  await sendCommand(`srv ${s.id} ${CONT_STOP}`);
  appendLog("Trim", `${s.name} stop trim = ${s.trim}`);
}

function nudgeSideTrimDelta(side, delta) {
  sendCommand(`side_trim_nudge ${side} ${delta}`);
  servoControllers.forEach(s => {
    if (s.side === side || s.side === "C") {
      s.trim = Math.max(-45, Math.min(45, s.trim + delta));
    }
  });
  renderServoControllersList();
  showToast(`Side ${side} Trim nudged ${delta > 0 ? "+" : ""}${delta}`, "warn");
}

async function saveCalibrationToNVS() {
  const btn = document.getElementById("save-cal-btn");
  const txt = document.getElementById("save-cal-text");
  if (txt) txt.innerText = "Saving to Flash...";
  if (btn) btn.style.background = "#0284c7";

  await sendCommand("srv_cal_save");
  saveServosToStorage();

  setTimeout(() => {
    if (txt) txt.innerText = "Save Calibration to Flash (NVS)";
    if (btn) btn.style.background = "#10b981";
    showToast("Trims saved to NVS Flash!", "success");
  }, 1200);
}

function alignNeutralPose() {
  sendCommand("90");
  updateMasterSliderDisplay(90);
  servoControllers.forEach(s => s.angle = 90);
  renderServoControllersList();
  showToast("Aligned to Neutral 90 deg", "info");
}

function toggleAutoRetractMode() {
  autoRetractState = !autoRetractState;
  sendCommand(`autoretract ${autoRetractState ? "on" : "off"}`);
  setAutoRetractUI(autoRetractState);
}

function setAutoRetractUI(enabled) {
  autoRetractState = enabled;
  const btn = document.getElementById("btn-toggle-retract");
  if (btn) {
    btn.innerText = `Auto-Retract: ${enabled ? "ON" : "OFF"}`;
    btn.style.background = enabled ? "#10b981" : "#475569";
  }
}

function requestCalibrationSync() {
  showToast("Syncing trims & offsets...", "info");
  sendCommand("getservos");
}

function requestServosSync() {
  showToast("Syncing servos from ESP32...", "info");
  sendCommand("getservos");
}

function handleReceivedServoTelemetry(line) {
  const payload = line.substring(4).trim();
  const parts = payload.split(",");
  if (parts.length >= 10) {
    const decoded = decodeServoName(parts.slice(9).join(","));
    const srvObj = {
      id: parseInt(parts[0], 10),
      active: parts[1] === "1",
      gpio: parseInt(parts[2], 10),
      side: parts[3],
      angle: parseInt(parts[4], 10),
      trim: parseInt(parts[5], 10),
      min: parseInt(parts[6], 10),
      max: parseInt(parts[7], 10),
      inv: parts[8] === "1",
      name: decoded.name,
      type: decoded.type
    };

    const prev = servoControllers.find(s => s.id === srvObj.id);
    if (prev && isContinuous(prev) && srvObj.type !== "cont") srvObj.type = "cont";

    if (!srvObj.active) {
      servoControllers = servoControllers.filter(s => s.id !== srvObj.id);
    } else {
      const idx = servoControllers.findIndex(s => s.id === srvObj.id);
      if (idx >= 0) {
        servoControllers[idx] = srvObj;
      } else {
        servoControllers.push(srvObj);
      }
    }
    saveServosToStorage();
    renderServoControllersList();
  }
}

function finalizeServoTelemetrySync() {
  renderServoControllersList();
  if (typeof refreshPinMapIfOpen === "function") refreshPinMapIfOpen();
  appendLog("Sync", `Updated ${servoControllers.length} servo controller(s).`);
}

function fillServoGpioSelect(current, servoId) {
  const sel = document.getElementById("edit-srv-gpio");
  if (!sel) return;
  fillPinSelect(sel, {
    current: current,
    adcOnly: false,
    allowNone: false,
    selfOwner: o => o.kind === "servo" && o.id === servoId
  });
}

function openAddServoDialog(preferredGpio) {
  document.getElementById("modal-servo-header").innerText = "Add New Servo Controller";
  document.getElementById("edit-srv-id").value = "-1";
  document.getElementById("edit-srv-name").value = `Servo_${servoControllers.length + 1}`;
  const freePin = firstFreePin(typeof preferredGpio === "number" ? preferredGpio : 4, false);
  if (freePin < 0) {
    showToast("No free GPIO pins left", "error");
    return;
  }
  fillServoGpioSelect(freePin, -1);
  document.getElementById("edit-srv-side").value = "C";
  document.getElementById("edit-srv-min").value = "0";
  document.getElementById("edit-srv-max").value = "180";
  document.getElementById("edit-srv-inv").value = "0";
  document.getElementById("edit-srv-trim").value = "0";
  document.getElementById("edit-srv-type").value = "pos";
  onServoTypeChanged();
  document.getElementById("servo-edit-modal").style.display = "flex";
}

function openEditServoDialog(id) {
  const s = servoControllers.find(item => item.id === id);
  if (!s) return;
  document.getElementById("modal-servo-header").innerText = `Edit: ${s.name}`;
  document.getElementById("edit-srv-id").value = s.id;
  document.getElementById("edit-srv-name").value = s.name;
  fillServoGpioSelect(s.gpio, s.id);
  document.getElementById("edit-srv-side").value = s.side;
  document.getElementById("edit-srv-min").value = s.min;
  document.getElementById("edit-srv-max").value = s.max;
  document.getElementById("edit-srv-inv").value = s.inv ? "1" : "0";
  document.getElementById("edit-srv-trim").value = s.trim;
  document.getElementById("edit-srv-type").value = isContinuous(s) ? "cont" : "pos";
  onServoTypeChanged(true);
  document.getElementById("servo-edit-modal").style.display = "flex";
}

function onServoTypeChanged(isEdit) {
  const type = document.getElementById("edit-srv-type")?.value || "pos";
  const cont = type === "cont";
  const show = (id, on) => { const el = document.getElementById(id); if (el) el.style.display = on ? "" : "none"; };

  show("edit-srv-min-wrap", !cont);
  show("edit-srv-max-wrap", !cont);
  const editing = isEdit === true || parseInt(document.getElementById("edit-srv-id")?.value || "-1", 10) >= 0;
  show("edit-srv-trim-box", cont || editing);

  const lbl = document.getElementById("edit-srv-trim-label");
  if (lbl) lbl.innerText = cont ? "Stop Point Trim (-45..+45):" : "Trim Offset (-45..+45):";
  const hint = document.getElementById("edit-srv-type-hint");
  if (hint) {
    hint.innerText = cont
      ? "360\u00B0 continuous servo: the slider sets SPEED (centre = stop)."
      : "Standard positional servo: the slider sets an angle (0-180\u00B0).";
  }
}

function closeAddServoDialog() {
  document.getElementById("servo-edit-modal").style.display = "none";
}

async function saveServoModalSubmit() {
  const idInput = document.getElementById("edit-srv-id");
  const nameInput = document.getElementById("edit-srv-name");
  const gpioInput = document.getElementById("edit-srv-gpio");
  const sideInput = document.getElementById("edit-srv-side");
  const minInput = document.getElementById("edit-srv-min");
  const maxInput = document.getElementById("edit-srv-max");
  const invInput = document.getElementById("edit-srv-inv");
  const trimInput = document.getElementById("edit-srv-trim");

  const id = parseInt(idInput?.value || "-1", 10);
  const name = nameInput?.value.trim() || `Servo_${servoControllers.length + 1}`;
  const gpio = parseInt(gpioInput?.value || "4", 10);
  const side = sideInput?.value || "C";
  const type = (document.getElementById("edit-srv-type")?.value === "cont") ? "cont" : "pos";
  const cont = type === "cont";
  let min = parseInt(minInput?.value || "0", 10);
  let max = parseInt(maxInput?.value || "180", 10);
  const inv = (invInput?.value === "1");
  let trim = parseInt(trimInput?.value || "0", 10) || 0;
  trim = Math.max(-45, Math.min(45, trim));

  if (cont) {
    min = 0;
    max = 180;
  } else {
    if (isNaN(min)) min = 0;
    if (isNaN(max)) max = 180;
    if (min > max) { const t = min; min = max; max = t; }
  }
  const wireName = encodeServoName(name, type);

  if (isNaN(gpio) || !isPinSafe(gpio)) {
    showToast(`GPIO ${gpio} is not allowed`, "error");
    return;
  }
  const ownerOfPin = getPinOwners()[gpio];
  if (ownerOfPin && !(ownerOfPin.kind === "servo" && ownerOfPin.id === id)) {
    showToast(`GPIO ${gpio} is already used by ${ownerOfPin.label}`, "error");
    return;
  }

  if (id < 0) {
    const newId = getNextAvailableServoId();
    const newServo = {
      id: newId,
      active: true,
      gpio: gpio,
      side: side,
      angle: cont ? CONT_STOP : min,
      trim: trim,
      min: min,
      max: max,
      inv: inv,
      name: name,
      type: type
    };
    servoControllers.push(newServo);
    saveServosToStorage();
    renderServoControllersList();
    closeAddServoDialog();

    showToast(`Added ${name}!`, "success");
    await sendCommand(`srv_add ${gpio} ${side} ${min} ${max} ${inv ? 1 : 0} ${wireName}`);
    if (cont) {
      if (trim !== 0) await sendCommand(`srv_cfg ${newId} ${gpio} ${side} ${min} ${max} ${trim} ${inv ? 1 : 0} ${wireName}`);
      await sendCommand(`srv ${newId} ${CONT_STOP}`);
    }
  } else {
    const existing = servoControllers.find(s => s.id === id);
    if (existing) {
      existing.name = name;
      existing.gpio = gpio;
      existing.side = side;
      existing.min = min;
      existing.max = max;
      existing.inv = inv;
      existing.trim = trim;
      existing.type = type;
      existing.angle = cont ? CONT_STOP : Math.max(min, Math.min(max, existing.angle));
    }
    saveServosToStorage();
    renderServoControllersList();
    closeAddServoDialog();

    showToast(`Updated ${name}!`, "success");
    await sendCommand(`srv_cfg ${id} ${gpio} ${side} ${min} ${max} ${trim} ${inv ? 1 : 0} ${wireName}`);
    if (cont) await sendCommand(`srv ${id} ${CONT_STOP}`);
  }

  setTimeout(() => sendCommand("getservos"), 300);
}

async function deleteServoController(id) {
  const target = servoControllers.find(s => s.id === id);
  const name = target ? target.name : `Servo #${id}`;
  if (!confirm(`Remove ${name}?`)) return;

  if (isContinuous(target)) await sendCommand(`srv ${id} ${CONT_STOP}`);
  servoControllers = servoControllers.filter(s => s.id !== id);
  saveServosToStorage();
  renderServoControllersList();

  showToast(`Removed ${name}`, "warn");
  await sendCommand(`srv_del ${id}`);
  setTimeout(() => sendCommand("getservos"), 300);
}