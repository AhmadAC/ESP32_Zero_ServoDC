let motorControllers = [];
let pendingMotorSpeedCommands = {};
let motorThrottleTimer = null;
const MOTOR_DEADBAND = 3;

function saveMotorsToStorage() {
  try {
    localStorage.setItem("esp32_motor_controllers", JSON.stringify(motorControllers));
  } catch (e) {}
}

function initMotorsStorage() {
  try {
    const stored = localStorage.getItem("esp32_motor_controllers");
    if (stored) {
      const parsed = JSON.parse(stored);
      if (Array.isArray(parsed)) {
        motorControllers = parsed;
      }
    }
  } catch (e) {}

  ensureMotorModalDom();
  renderMotorControllersList();
}

function getNextAvailableMotorId() {
  const used = new Set(motorControllers.map(m => m.id));
  for (let i = 0; i < 6; i++) {
    if (!used.has(i)) return i;
  }
  return motorControllers.length;
}

function motorSpeedLabel(speed) {
  if (speed === 0) return "STOPPED";
  return (speed > 0 ? "FWD " : "REV ") + Math.abs(speed) + "%";
}

function modeBadgeText(mode, inv) {
  const isLow = (mode === "2pin_inv") || ((inv & 2) !== 0);
  if (isLow) return "2-PIN (ACTIVE-LOW)";
  if (mode === "3pin") return "3-PIN PWM";
  if (mode === "dirpwm") return "DIR + PWM";
  return "2-PIN PWM";
}

function renderMotorControllersList() {
  const container = document.getElementById("motor-list-container");
  const badge = document.getElementById("active-motor-badge");
  if (badge) badge.innerText = String(motorControllers.length);
  if (!container) return;

  if (motorControllers.length === 0) {
    container.innerHTML = '<div style="font-size:11px; color:rgba(255,255,255,0.4); font-style:italic;">No DC motor drivers configured. Click "+ Add Motor" above.</div>';
    return;
  }

  container.innerHTML = "";
  motorControllers.forEach(m => {
    const card = document.createElement("div");
    card.className = "servo-card";
    card.style.borderColor = "rgba(16, 185, 129, 0.35)";

    const isLow = (m.mode === "2pin_inv") || ((m.inv & 2) !== 0);
    const isSwapped = (m.inv & 1) !== 0;

    let pinsDesc = `IN1: GP${m.in1}`;
    if (m.mode === "2pin" || m.mode === "2pin_inv") {
      pinsDesc += ` | IN2: GP${m.in2}`;
    } else if (m.mode === "3pin") {
      pinsDesc += ` | IN2: GP${m.in2} | PWM: GP${m.pwm}`;
    } else if (m.mode === "dirpwm") {
      pinsDesc += ` (DIR) | PWM: GP${m.pwm}`;
    }
    if (isSwapped) pinsDesc += " [DirSwap]";

    const spd = m.speed || 0;
    const isStopped = (spd === 0);

    card.innerHTML = `
      <div style="display:flex; justify-content:space-between; align-items:center; gap:6px;">
        <div style="min-width:0; flex:1;">
          <div style="display:flex; align-items:center; gap:6px; flex-wrap:wrap;">
            <span style="font-size:12px; font-weight:700; color:#f8fafc;">${escapeHtml(m.name)}</span>
            <span style="font-size:9px; font-weight:700; color:#064e3b; background:#6ee7b7; border-radius:4px; padding:1px 5px;">${modeBadgeText(m.mode, m.inv)}</span>
          </div>
          <div style="font-size:10px; color:#94a3b8; margin-top:2px; font-family:monospace;">${pinsDesc}</div>
        </div>
        <div style="display:flex; align-items:center; gap:5px; flex-shrink:0;">
          <span id="mtr-spd-disp-${m.id}" style="font-size:11px; font-family:monospace; font-weight:700; color:${isStopped ? "#94a3b8" : "#34d399"};">${motorSpeedLabel(spd)}</span>
          <button type="button" class="trim-btn" style="padding:4px 7px; background:${isLow ? "#0284c7" : "#334155"};" onclick="toggleMotorPolarity(${m.id})" title="Toggle Active-LOW / Active-HIGH PWM">
            <span>${isLow ? "Pol: LOW" : "Pol: HIGH"}</span>
          </button>
          <button type="button" class="trim-btn" style="padding:4px 7px;" onclick="openRenameMotorDialog(${m.id})">
            <svg width="10" height="10" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round">
              <path d="M12 20h9"></path>
              <path d="M16.5 3.5a2.121 2.121 0 0 1 3 3L7 19l-4 1 1-4L16.5 3.5z"></path>
            </svg>
            <span>Rename</span>
          </button>
          <button type="button" class="trim-btn" style="padding:4px 7px;" onclick="openEditMotorDialog(${m.id})">Edit</button>
          <button type="button" class="trim-btn" style="padding:4px 7px; background:#dc2626;" onclick="deleteMotorController(${m.id})">Delete</button>
        </div>
      </div>

      <div style="display:flex; align-items:center; gap:8px;">
        <span style="font-size:9px; color:#94a3b8; font-weight:700;">REV</span>
        <input id="mtr-slider-${m.id}" type="range" min="-100" max="100" step="1" value="${spd}" oninput="onMotorSliderChanged(${m.id}, this.value)">
        <span style="font-size:9px; color:#94a3b8; font-weight:700;">FWD</span>
      </div>

      <div style="display:grid; grid-template-columns:repeat(5, 1fr); gap:4px;">
        <button type="button" class="trim-btn" style="padding:6px 2px; font-size:10px;" onclick="setMotorSpeed(${m.id}, -100)">
          <svg width="10" height="10" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round">
            <polyline points="11 17 6 12 11 7"></polyline>
            <polyline points="18 17 13 12 18 7"></polyline>
          </svg>
          <span>-100%</span>
        </button>
        <button type="button" class="trim-btn" style="padding:6px 2px; font-size:10px;" onclick="setMotorSpeed(${m.id}, -50)">
          <svg width="10" height="10" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round">
            <polyline points="15 18 9 12 15 6"></polyline>
          </svg>
          <span>-50%</span>
        </button>
        <button type="button" class="trim-btn" style="padding:6px 2px; background:#dc2626; color:#ffffff; font-weight:700; font-size:10px;" onclick="stopMotor(${m.id})">
          <svg width="10" height="10" viewBox="0 0 24 24" fill="currentColor">
            <rect x="5" y="5" width="14" height="14" rx="2"></rect>
          </svg>
          <span>STOP</span>
        </button>
        <button type="button" class="trim-btn" style="padding:6px 2px; font-size:10px;" onclick="setMotorSpeed(${m.id}, 50)">
          <span>+50%</span>
          <svg width="10" height="10" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round">
            <polyline points="9 18 15 12 9 6"></polyline>
          </svg>
        </button>
        <button type="button" class="trim-btn" style="padding:6px 2px; font-size:10px;" onclick="setMotorSpeed(${m.id}, 100)">
          <span>+100%</span>
          <svg width="10" height="10" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round">
            <polyline points="13 17 18 12 13 7"></polyline>
            <polyline points="6 17 11 12 6 7"></polyline>
          </svg>
        </button>
      </div>
    `;
    container.appendChild(card);
  });
}

function updateMotorDisplay(id, speed) {
  const lbl = document.getElementById(`mtr-spd-disp-${id}`);
  if (lbl) {
    lbl.innerText = motorSpeedLabel(speed);
    lbl.style.color = (speed === 0) ? "#94a3b8" : "#34d399";
  }
  const sl = document.getElementById(`mtr-slider-${id}`);
  if (sl && parseInt(sl.value, 10) !== speed) {
    sl.value = speed;
  }
}

function queueMotorSpeed(id, speed) {
  pendingMotorSpeedCommands[id] = speed;
  if (!motorThrottleTimer) {
    motorThrottleTimer = setTimeout(async () => {
      motorThrottleTimer = null;
      const batch = pendingMotorSpeedCommands;
      pendingMotorSpeedCommands = {};
      for (const mId of Object.keys(batch)) {
        await sendCommand(`mtr ${mId} ${batch[mId]}`);
      }
    }, 40);
  }
}

function onMotorSliderChanged(id, val) {
  let speed = parseInt(val, 10) || 0;
  if (Math.abs(speed) <= MOTOR_DEADBAND) speed = 0;
  const m = motorControllers.find(item => item.id === id);
  if (!m) return;
  m.speed = speed;
  updateMotorDisplay(id, speed);
  queueMotorSpeed(id, speed);
}

function setMotorSpeed(id, speed) {
  const m = motorControllers.find(item => item.id === id);
  if (!m) return;
  m.speed = speed;
  delete pendingMotorSpeedCommands[id];
  updateMotorDisplay(id, speed);
  sendCommand(`mtr ${id} ${speed}`);
  saveMotorsToStorage();
}

function stopMotor(id) {
  setMotorSpeed(id, 0);
}

function stopAllMotors() {
  motorControllers.forEach(m => {
    m.speed = 0;
    updateMotorDisplay(m.id, 0);
  });
  pendingMotorSpeedCommands = {};
  sendCommand("mtr_stop");
  saveMotorsToStorage();
  showToast("All DC motors stopped", "warn");
}

async function toggleMotorPolarity(id) {
  const m = motorControllers.find(item => item.id === id);
  if (!m) return;

  const currentIsLow = (m.mode === "2pin_inv") || ((m.inv & 2) !== 0);
  const nextMode = currentIsLow ? "2pin" : "2pin_inv";
  const nextInv = currentIsLow ? (m.inv & ~2) : (m.inv | 2);

  m.mode = nextMode;
  m.inv = nextInv;
  saveMotorsToStorage();
  renderMotorControllersList();

  await sendCommand(`mtr_cfg ${id} ${nextMode} ${m.in1} ${m.in2} ${m.pwm} ${nextInv} ${m.name}`);
  await sendCommand(`mtr ${id} 0`);
  showToast(`Motor polarity switched to ${currentIsLow ? "Active-HIGH" : "Active-LOW"}`, "success");
}

function requestMotorsSync() {
  showToast("Syncing DC motors from ESP32...", "info");
  sendCommand("getmotors");
}

function handleReceivedMotorTelemetry(line) {
  const payload = line.substring(4).trim();
  const parts = payload.split(",");
  if (parts.length >= 9) {
    const mtrObj = {
      id: parseInt(parts[0], 10),
      active: parts[1] === "1",
      mode: parts[2] || "2pin_inv",
      in1: parseInt(parts[3], 10),
      in2: parseInt(parts[4], 10),
      pwm: parseInt(parts[5], 10),
      inv: parseInt(parts[6], 10) || 0,
      speed: parseInt(parts[7], 10) || 0,
      name: parts.slice(8).join(",") || `Motor_${parts[0]}`
    };

    if (!mtrObj.active) {
      motorControllers = motorControllers.filter(m => m.id !== mtrObj.id);
    } else {
      const idx = motorControllers.findIndex(m => m.id === mtrObj.id);
      if (idx >= 0) {
        motorControllers[idx] = mtrObj;
      } else {
        motorControllers.push(mtrObj);
      }
    }
    saveMotorsToStorage();
    renderMotorControllersList();
  }
}

function finalizeMotorTelemetrySync() {
  renderMotorControllersList();
  if (typeof refreshPinMapIfOpen === "function") refreshPinMapIfOpen();
  appendLog("Sync", `Updated ${motorControllers.length} DC motor controller(s).`);
}

function ensureMotorModalDom() {
  if (document.getElementById("motor-edit-modal")) return;

  const modal = document.createElement("div");
  modal.id = "motor-edit-modal";
  modal.className = "modal-backdrop";
  modal.innerHTML = `
    <div class="modal-dialog no-scrollbar">
      <div style="display:flex; justify-content:space-between; align-items:center; border-bottom:1px solid rgba(255,255,255,0.12); padding-bottom:10px;">
        <span id="modal-motor-header" style="font-size:13px; font-weight:700; color:#34d399; display:flex; align-items:center; gap:6px;">
          <svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round">
            <circle cx="12" cy="12" r="9"></circle>
            <path d="M9 12h6"></path>
            <path d="M12 9v6"></path>
          </svg>
          Configure DC Motor Driver
        </span>
        <button type="button" onclick="closeAddMotorDialog()" style="background:none; border:none; color:rgba(255,255,255,0.6); cursor:pointer;">
          <svg width="16" height="16" viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2.5"><line x1="18" y1="6" x2="6" y2="18"></line><line x1="6" y1="6" x2="18" y2="18"></line></svg>
        </button>
      </div>

      <input type="hidden" id="edit-mtr-id" value="-1">
      <div style="margin-top:6px;">
        <label class="modal-label">Motor Label:</label>
        <input type="text" id="edit-mtr-name" class="modal-input" maxlength="23" placeholder="e.g. DriveLeft or MainMotor">
      </div>

      <div style="margin-top:8px;">
        <label class="modal-label">Driver Wiring Type:</label>
        <select id="edit-mtr-mode" class="modal-input" onchange="onMotorModeChanged()">
          <option value="2pin_inv" selected>2-Pin PWM Inverted (Active-LOW: L9110S / Opto / Stop=3.3V)</option>
          <option value="2pin">2-Pin PWM (Active-HIGH: DRV8833 / MX1508 / BTS7960)</option>
          <option value="3pin">3-Pin (IN1 + IN2 + PWM) - L298N / TB6612FNG</option>
          <option value="dirpwm">2-Pin DIR + PWM - Cytron / Pololu</option>
        </select>
        <div id="edit-mtr-mode-hint" style="font-size:10px; color:#94a3b8; margin-top:4px;"></div>
      </div>

      <div style="display:grid; grid-template-columns:1fr 1fr; gap:8px; margin-top:8px;">
        <div id="edit-mtr-in1-wrap">
          <label id="edit-mtr-in1-lbl" class="modal-label">IN1 GPIO (PWM):</label>
          <select id="edit-mtr-in1" class="modal-input" onchange="onMotorPinChanged()"></select>
        </div>
        <div id="edit-mtr-in2-wrap">
          <label id="edit-mtr-in2-lbl" class="modal-label">IN2 GPIO (PWM):</label>
          <select id="edit-mtr-in2" class="modal-input" onchange="onMotorPinChanged()"></select>
        </div>
        <div id="edit-mtr-pwm-wrap" style="display:none;">
          <label class="modal-label">PWM / ENA GPIO:</label>
          <select id="edit-mtr-pwm" class="modal-input" onchange="onMotorPinChanged()"></select>
        </div>
        <div>
          <label class="modal-label">Direction &amp; Polarity:</label>
          <select id="edit-mtr-inv" class="modal-input">
            <option value="2" selected>Active-LOW / Inverted PWM (Stop = 3.3V)</option>
            <option value="3">Active-LOW + Inverted Direction</option>
            <option value="0">Normal (Active-HIGH)</option>
            <option value="1">Inverted Direction (Swap FWD/REV)</option>
          </select>
        </div>
      </div>

      <div style="display:flex; justify-content:flex-end; gap:8px; margin-top:14px; border-top:1px solid rgba(255,255,255,0.1); padding-top:10px;">
        <button type="button" onclick="closeAddMotorDialog()" class="trim-btn" style="padding:8px 12px; font-size:10px; background:#475569;">
          Cancel
        </button>
        <button type="button" onclick="saveMotorModalSubmit()" class="trim-btn" style="padding:8px 14px; font-size:10px; background:#10b981; color:#000; font-weight:700;">
          Save Motor
        </button>
      </div>
    </div>
  `;
  document.body.appendChild(modal);
}

function refreshMotorPinSelects(motorId, in1Val, in2Val, pwmVal) {
  const mode = document.getElementById("edit-mtr-mode")?.value || "2pin_inv";
  const selIn1 = document.getElementById("edit-mtr-in1");
  const selIn2 = document.getElementById("edit-mtr-in2");
  const selPwm = document.getElementById("edit-mtr-pwm");

  const selfCheck = (o) => (o.kind === "motor" && o.id === motorId);

  if (selIn1) {
    fillPinSelect(selIn1, {
      current: in1Val,
      adcOnly: false,
      allowNone: false,
      selfOwner: selfCheck,
      extraTaken: [in2Val, pwmVal].filter(p => p >= 0)
    });
  }

  if (selIn2 && mode !== "dirpwm") {
    fillPinSelect(selIn2, {
      current: in2Val,
      adcOnly: false,
      allowNone: false,
      selfOwner: selfCheck,
      extraTaken: [in1Val, pwmVal].filter(p => p >= 0)
    });
  }

  if (selPwm && mode !== "2pin" && mode !== "2pin_inv") {
    fillPinSelect(selPwm, {
      current: pwmVal,
      adcOnly: false,
      allowNone: false,
      selfOwner: selfCheck,
      extraTaken: [in1Val, in2Val].filter(p => p >= 0)
    });
  }
}

function onMotorModeChanged() {
  const mode = document.getElementById("edit-mtr-mode")?.value || "2pin_inv";
  const in1Lbl = document.getElementById("edit-mtr-in1-lbl");
  const in2Wrap = document.getElementById("edit-mtr-in2-wrap");
  const pwmWrap = document.getElementById("edit-mtr-pwm-wrap");
  const hint = document.getElementById("edit-mtr-mode-hint");

  if (mode === "2pin_inv") {
    if (in1Lbl) in1Lbl.innerText = "IN1 GPIO (Active-LOW PWM):";
    if (in2Wrap) in2Wrap.style.display = "";
    if (pwmWrap) pwmWrap.style.display = "none";
    if (hint) hint.innerText = "Active-LOW dual-PWM mode: Stop outputs 3.3V on both pins to hold motor stopped. Forward/reverse pulse LOW.";
  } else if (mode === "2pin") {
    if (in1Lbl) in1Lbl.innerText = "IN1 GPIO (PWM):";
    if (in2Wrap) in2Wrap.style.display = "";
    if (pwmWrap) pwmWrap.style.display = "none";
    if (hint) hint.innerText = "Standard active-HIGH dual-PWM mode: Stop outputs 0V on both pins.";
  } else if (mode === "3pin") {
    if (in1Lbl) in1Lbl.innerText = "IN1 GPIO (Dir 1):";
    if (in2Wrap) in2Wrap.style.display = "";
    if (pwmWrap) pwmWrap.style.display = "";
    if (hint) hint.innerText = "3-pin mode: IN1 and IN2 select direction; PWM pin controls speed.";
  } else { // dirpwm
    if (in1Lbl) in1Lbl.innerText = "DIR GPIO (Direction):";
    if (in2Wrap) in2Wrap.style.display = "none";
    if (pwmWrap) pwmWrap.style.display = "";
    if (hint) hint.innerText = "DIR+PWM mode: single direction GPIO + separate PWM speed GPIO.";
  }

  onMotorPinChanged();
}

function onMotorPinChanged() {
  const id = parseInt(document.getElementById("edit-mtr-id")?.value || "-1", 10);
  const in1 = parseInt(document.getElementById("edit-mtr-in1")?.value || "-1", 10);
  const in2 = parseInt(document.getElementById("edit-mtr-in2")?.value || "-1", 10);
  const pwm = parseInt(document.getElementById("edit-mtr-pwm")?.value || "-1", 10);
  refreshMotorPinSelects(id, in1, in2, pwm);
}

function openAddMotorDialog(preferredPin) {
  ensureMotorModalDom();
  document.getElementById("modal-motor-header").innerText = "Add New DC Motor Driver";
  document.getElementById("edit-mtr-id").value = "-1";
  document.getElementById("edit-mtr-name").value = `Motor_${motorControllers.length + 1}`;
  document.getElementById("edit-mtr-mode").value = "2pin_inv";
  document.getElementById("edit-mtr-inv").value = "2";

  // Default to user's hardware setup: IN1 on GPIO 9, IN2 on GPIO 10
  const p1 = (typeof preferredPin === "number" && preferredPin >= 0) ? preferredPin : firstFreePin(9, false);
  const p2 = firstFreePin(p1 === 9 ? 10 : undefined, false);

  refreshMotorPinSelects(-1, p1, p2, -1);
  onMotorModeChanged();

  document.getElementById("motor-edit-modal").style.display = "flex";
}

function openEditMotorDialog(id) {
  ensureMotorModalDom();
  const m = motorControllers.find(item => item.id === id);
  if (!m) return;

  document.getElementById("modal-motor-header").innerText = `Edit: ${m.name}`;
  document.getElementById("edit-mtr-id").value = m.id;
  document.getElementById("edit-mtr-name").value = m.name;
  document.getElementById("edit-mtr-mode").value = m.mode || "2pin_inv";
  document.getElementById("edit-mtr-inv").value = String(m.inv !== undefined ? m.inv : 2);

  refreshMotorPinSelects(m.id, m.in1, m.in2, m.pwm);
  onMotorModeChanged();

  document.getElementById("motor-edit-modal").style.display = "flex";
}

function closeAddMotorDialog() {
  const modal = document.getElementById("motor-edit-modal");
  if (modal) modal.style.display = "none";
}

function openRenameMotorDialog(id) {
  const m = motorControllers.find(item => item.id === id);
  if (!m) return;

  const modal = document.getElementById("motor-rename-modal");
  const idInp = document.getElementById("rename-mtr-id");
  const nameInp = document.getElementById("rename-mtr-input");
  if (modal && idInp && nameInp) {
    idInp.value = String(id);
    nameInp.value = m.name;
    onMotorRenameInputChange();
    modal.style.display = "flex";
    setTimeout(() => { nameInp.focus(); nameInp.select(); }, 50);
    return;
  }

  const newName = prompt(`Rename motor "${m.name}" (1-23 ASCII chars):`, m.name);
  if (newName === null) return;
  const clean = newName.replace(/[^\x20-\x7E]/g, "").trim().slice(0, 23);
  if (!clean) {
    showToast("Invalid motor name", "warn");
    return;
  }
  m.name = clean;
  saveMotorsToStorage();
  renderMotorControllersList();
  sendCommand(`mtr_name ${id} ${clean}`);
  showToast(`Renamed to "${clean}"`, "success");
}

function closeRenameMotorDialog() {
  const modal = document.getElementById("motor-rename-modal");
  if (modal) modal.style.display = "none";
}

function onMotorRenameInputChange() {
  const inp = document.getElementById("rename-mtr-input");
  const cnt = document.getElementById("rename-mtr-count");
  if (inp && cnt) {
    cnt.innerText = `${inp.value.length} / 23`;
  }
}

async function submitMotorRename(e) {
  if (e) e.preventDefault();
  const id = parseInt(document.getElementById("rename-mtr-id")?.value || "-1", 10);
  const nameInp = document.getElementById("rename-mtr-input");
  if (id < 0 || !nameInp) return;

  const clean = nameInp.value.replace(/[^\x20-\x7E]/g, "").replace(/,/g, " ").trim().slice(0, 23);
  if (!clean) {
    showToast("Enter a valid motor name (1-23 ASCII chars)", "warn");
    return;
  }

  const m = motorControllers.find(item => item.id === id);
  if (m) m.name = clean;
  saveMotorsToStorage();
  renderMotorControllersList();
  closeRenameMotorDialog();
  await sendCommand(`mtr_name ${id} ${clean}`);
  showToast(`Motor renamed to "${clean}"`, "success");
}

async function saveMotorModalSubmit() {
  const id = parseInt(document.getElementById("edit-mtr-id")?.value || "-1", 10);
  const name = document.getElementById("edit-mtr-name")?.value.trim() || `Motor_${motorControllers.length + 1}`;
  const mode = document.getElementById("edit-mtr-mode")?.value || "2pin_inv";
  const inv = parseInt(document.getElementById("edit-mtr-inv")?.value || "2", 10);

  let in1 = parseInt(document.getElementById("edit-mtr-in1")?.value || "-1", 10);
  let in2 = parseInt(document.getElementById("edit-mtr-in2")?.value || "-1", 10);
  let pwm = parseInt(document.getElementById("edit-mtr-pwm")?.value || "-1", 10);

  if (mode === "2pin" || mode === "2pin_inv") {
    pwm = -1;
    if (in1 < 0 || in2 < 0) {
      showToast("Select both IN1 and IN2 pins", "error");
      return;
    }
    if (in1 === in2) {
      showToast("IN1 and IN2 pins must be different", "error");
      return;
    }
  } else if (mode === "3pin") {
    if (in1 < 0 || in2 < 0 || pwm < 0) {
      showToast("Select IN1, IN2, and PWM pins", "error");
      return;
    }
    if (in1 === in2 || in1 === pwm || in2 === pwm) {
      showToast("All 3 pins must be different", "error");
      return;
    }
  } else { // dirpwm
    in2 = -1;
    if (in1 < 0 || pwm < 0) {
      showToast("Select DIR and PWM pins", "error");
      return;
    }
    if (in1 === pwm) {
      showToast("DIR and PWM pins must be different", "error");
      return;
    }
  }

  const cleanName = name.replace(/[^\x20-\x7E]/g, "").replace(/,/g, " ").trim().slice(0, 23);

  if (id < 0) {
    const newId = getNextAvailableMotorId();
    const newMtr = {
      id: newId,
      active: true,
      mode: mode,
      in1: in1,
      in2: in2,
      pwm: pwm,
      inv: inv,
      speed: 0,
      name: cleanName
    };
    motorControllers.push(newMtr);
    saveMotorsToStorage();
    renderMotorControllersList();
    closeAddMotorDialog();

    showToast(`Added DC Motor "${cleanName}"`, "success");
    appendLog("Motor", `Created ${cleanName} on ${mode} mode`);
    await sendCommand(`mtr_add ${mode} ${in1} ${in2} ${pwm} ${inv} ${cleanName}`);
  } else {
    const existing = motorControllers.find(m => m.id === id);
    if (existing) {
      existing.mode = mode;
      existing.in1 = in1;
      existing.in2 = in2;
      existing.pwm = pwm;
      existing.inv = inv;
      existing.name = cleanName;
    }
    saveMotorsToStorage();
    renderMotorControllersList();
    closeAddMotorDialog();

    showToast(`Updated DC Motor "${cleanName}"`, "success");
    appendLog("Motor", `Updated ${cleanName} configuration`);
    await sendCommand(`mtr_cfg ${id} ${mode} ${in1} ${in2} ${pwm} ${inv} ${cleanName}`);
  }

  await sendCommand(`mtr ${id < 0 ? 0 : id} 0`);
  setTimeout(() => sendCommand("getmotors"), 350);
}

async function deleteMotorController(id) {
  const target = motorControllers.find(m => m.id === id);
  const name = target ? target.name : `Motor #${id}`;
  if (!confirm(`Remove DC motor "${name}" and free its GPIO pins?`)) return;

  await sendCommand(`mtr ${id} 0`);
  motorControllers = motorControllers.filter(m => m.id !== id);
  saveMotorsToStorage();
  renderMotorControllersList();

  showToast(`Removed ${name}`, "warn");
  appendLog("Motor", `Deleted ${name} (ID ${id})`);

  await sendCommand(`mtr_del ${id}`);
  setTimeout(() => sendCommand("getmotors"), 350);
}