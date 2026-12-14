// ---------------------------------------------------------------------------
// PS2 joystick: pin mapping + behaviour (inversion, button actions, mouse/servo/motor output)
// ---------------------------------------------------------------------------
const JOY_ROLES = ["vrx", "vry", "sw", "k1", "k2", "k3", "k4"];
const JOY_BUTTONS = ["sw", "k1", "k2", "k3", "k4"];
const JOY_CLASSIC_PINS = { vrx: 1, vry: 2, sw: 9, k1: 5, k2: 6, k3: 7, k4: 8 };

const JOY_ACTIONS = [
  ["none", "Nothing"],
  ["mouse_left", "Left click (hold = drag)"],
  ["mouse_right", "Right click"],
  ["mouse_middle", "Middle click"],
  ["mouse_back", "Mouse back button"],
  ["mouse_fwd", "Mouse forward button"],
  ["scroll_up", "Scroll up (while held)"],
  ["scroll_down", "Scroll down (while held)"],
  ["slow", "Precision: slow cursor (while held)"],
  ["fast", "Turbo: fast cursor (while held)"],
  ["recenter", "Re-centre the stick"],
  ["cmd:", "Run an ESP command..."]
];

const JOY_AXIS_TARGETS = [
  ["mouse_x", "Mouse left / right"],
  ["mouse_y", "Mouse up / down"],
  ["wheel_v", "Scroll wheel (vertical)"],
  ["wheel_h", "Scroll wheel (horizontal)"],
  ["servo", "Drive a servo..."],
  ["motor", "Drive a DC motor..."],
  ["none", "Nothing"]
];

function defaultJoyOpts() {
  return { en: 1, invx: 0, invy: 0, swap: 0, dz: 12, spd: 8, bl: 0, out: 2, ax: "mouse_x", ay: "mouse_y" };
}
function defaultJoyActs() {
  return { sw: "mouse_left", k1: "mouse_right", k2: "mouse_middle", k3: "scroll_up", k4: "scroll_down" };
}

let hardwareConfig = {
  joystick: { vrx: -1, vry: -1, sw: -1, k1: -1, k2: -1, k3: -1, k4: -1 },
  joyOpts: defaultJoyOpts(),
  joyActs: defaultJoyActs()
};

function hasJoystick() {
  return JOY_ROLES.some(r => hardwareConfig.joystick[r] >= 0);
}

function saveHardwareToStorage() {
  try { localStorage.setItem("esp32_hw_reprogram", JSON.stringify(hardwareConfig)); } catch (e) {}
}

function sanitizeHardwareConfigPins() {
  let changed = false;
  JOY_ROLES.forEach(r => {
    const p = hardwareConfig.joystick[r];
    if (typeof p !== "number" || isNaN(p)) { hardwareConfig.joystick[r] = -1; changed = true; return; }
    if (p >= 0 && (!isPinSafe(p) || ((r === "vrx" || r === "vry") && !isPinAdc(p)))) {
      hardwareConfig.joystick[r] = -1;
      changed = true;
    }
  });
  if (changed) saveHardwareToStorage();
}

function initHardwareStorage() {
  try {
    const stored = localStorage.getItem("esp32_hw_reprogram");
    if (stored) {
      const p = JSON.parse(stored);
      if (p && p.joystick) Object.assign(hardwareConfig.joystick, p.joystick);
      if (p && p.joyOpts) Object.assign(hardwareConfig.joyOpts, p.joyOpts);
      if (p && p.joyActs) Object.assign(hardwareConfig.joyActs, p.joyActs);
    }
  } catch (e) {}
  sanitizeHardwareConfigPins();
}

function openJoystickModal(preselectPin) {
  buildJoystickStaticOptions();
  ensureAxisMotorSelects();
  const draft = JSON.parse(JSON.stringify(hardwareConfig));
  if (preselectPin !== undefined && preselectPin >= 0) {
    const order = isPinAdc(preselectPin) ? ["vrx", "vry", "sw", "k1", "k2", "k3", "k4"] : ["sw", "k1", "k2", "k3", "k4"];
    const role = order.find(r => draft.joystick[r] < 0);
    if (role) draft.joystick[role] = preselectPin;
  }
  populateJoystickInputs(draft);
  document.getElementById("hw-config-modal").style.display = "flex";
  if (typeof isConnected !== "undefined" && isConnected) {
    sendCommand("getpins");
    sendCommand("getjoy");
    sendCommand("status");
  }
}

function openHardwareModal() { openPinMapModal(); }

function closeHardwareModal() {
  const m = document.getElementById("hw-config-modal");
  if (m) m.style.display = "none";
}

function buildJoystickStaticOptions() {
  const fill = (id, items) => {
    const el = document.getElementById(id);
    if (!el || el.dataset.filled) return;
    el.innerHTML = items.map(([v, t]) => `<option value="${v}">${t}</option>`).join("");
    el.dataset.filled = "1";
  };
  JOY_BUTTONS.forEach(b => fill(`hw-act-${b}`, JOY_ACTIONS));
  fill("hw-ax", JOY_AXIS_TARGETS);
  fill("hw-ay", JOY_AXIS_TARGETS);
}

function ensureAxisMotorSelects() {
  ["ax", "ay"].forEach(prefix => {
    const srvSel = document.getElementById(`hw-${prefix}-servo`);
    if (srvSel && !document.getElementById(`hw-${prefix}-motor`)) {
      const mtrSel = document.createElement("select");
      mtrSel.id = `hw-${prefix}-motor`;
      mtrSel.className = "modal-input";
      mtrSel.style.marginTop = "4px";
      mtrSel.style.display = "none";
      srvSel.parentNode.insertBefore(mtrSel, srvSel.nextSibling);
    }
  });
}

function joySelectedPins() {
  const out = {};
  JOY_ROLES.forEach(r => {
    const v = parseInt(document.getElementById(`hw-in-${r}`)?.value, 10);
    out[r] = isNaN(v) ? -1 : v;
  });
  return out;
}

function refreshJoyPinSelects(chosen) {
  const cur = chosen || joySelectedPins();
  JOY_ROLES.forEach(role => {
    const sel = document.getElementById(`hw-in-${role}`);
    if (!sel) return;
    const taken = JOY_ROLES.filter(r => r !== role && cur[r] >= 0).map(r => cur[r]);
    fillPinSelect(sel, {
      current: cur[role],
      adcOnly: role === "vrx" || role === "vry",
      allowNone: true,
      selfOwner: o => o.kind === "joy",
      extraTaken: taken
    });
    sel.value = String(cur[role]);
    if (sel.value !== String(cur[role])) sel.value = "-1";
  });
}

function onJoyPinChanged() {
  refreshJoyPinSelects();
}

function servoTargetOptions() {
  return servoControllers.filter(s => s.active !== false).map(s => `<option value="${s.id}">Servo: ${escapeHtml(s.name)} (GP${s.gpio})</option>`).join("");
}

function motorTargetOptions() {
  if (typeof motorControllers === "undefined" || motorControllers.length === 0) {
    return '<option value="-1">No active DC motors</option>';
  }
  return motorControllers.filter(m => m.active !== false).map(m => `<option value="${m.id}">DC Motor: ${escapeHtml(m.name)}</option>`).join("");
}

function setAxisUI(prefix, value) {
  const sel = document.getElementById(`hw-${prefix}`);
  const srv = document.getElementById(`hw-${prefix}-servo`);
  const mtr = document.getElementById(`hw-${prefix}-motor`);
  if (!sel) return;

  if (srv) srv.innerHTML = servoTargetOptions();
  if (mtr) mtr.innerHTML = motorTargetOptions();

  if (typeof value === "string" && value.startsWith("servo:")) {
    sel.value = "servo";
    if (srv) { srv.value = value.substring(6); srv.style.display = ""; }
    if (mtr) mtr.style.display = "none";
  } else if (typeof value === "string" && value.startsWith("motor:")) {
    sel.value = "motor";
    if (mtr) { mtr.value = value.substring(6); mtr.style.display = ""; }
    if (srv) srv.style.display = "none";
  } else {
    sel.value = value || "none";
    if (srv) srv.style.display = "none";
    if (mtr) mtr.style.display = "none";
  }
}

function readAxisUI(prefix) {
  const sel = document.getElementById(`hw-${prefix}`);
  const srv = document.getElementById(`hw-${prefix}-servo`);
  const mtr = document.getElementById(`hw-${prefix}-motor`);
  if (!sel) return "none";

  if (sel.value === "servo") {
    if (!srv || !srv.value || srv.value === "-1") return "none";
    return `servo:${srv.value}`;
  }
  if (sel.value === "motor") {
    if (!mtr || !mtr.value || mtr.value === "-1") return "none";
    return `motor:${mtr.value}`;
  }
  return sel.value;
}

function onJoyAxisChanged(prefix) {
  const sel = document.getElementById(`hw-${prefix}`);
  const srv = document.getElementById(`hw-${prefix}-servo`);
  const mtr = document.getElementById(`hw-${prefix}-motor`);
  if (!sel) return;

  if (srv) srv.style.display = sel.value === "servo" ? "" : "none";
  if (mtr) mtr.style.display = sel.value === "motor" ? "" : "none";
}

function setActionUI(btn, action) {
  const sel = document.getElementById(`hw-act-${btn}`);
  const txt = document.getElementById(`hw-cmd-${btn}`);
  if (!sel || !txt) return;
  if (action && action.startsWith("cmd:")) {
    sel.value = "cmd:";
    txt.value = action.substring(4);
  } else {
    sel.value = JOY_ACTIONS.some(a => a[0] === action) ? action : "none";
    txt.value = "";
  }
  txt.style.display = sel.value === "cmd:" ? "" : "none";
}

function readActionUI(btn) {
  const sel = document.getElementById(`hw-act-${btn}`);
  const txt = document.getElementById(`hw-cmd-${btn}`);
  if (sel.value === "cmd:") {
    const c = txt.value.replace(/[^\x20-\x7E]/g, "").trim().slice(0, 34);
    return c ? `cmd:${c}` : "none";
  }
  return sel.value;
}

function onJoyActionChanged(btn) {
  const sel = document.getElementById(`hw-act-${btn}`);
  const txt = document.getElementById(`hw-cmd-${btn}`);
  txt.style.display = sel.value === "cmd:" ? "" : "none";
  if (sel.value === "cmd:") txt.focus();
}

function populateJoystickInputs(cfg) {
  cfg = cfg || hardwareConfig;
  refreshJoyPinSelects(cfg.joystick);

  const o = cfg.joyOpts;
  const setChk = (id, v) => { const el = document.getElementById(id); if (el) el.checked = !!v; };
  const setVal = (id, v) => { const el = document.getElementById(id); if (el) el.value = v; };
  setChk("hw-en", o.en);
  setChk("hw-invx", o.invx);
  setChk("hw-invy", o.invy);
  setChk("hw-swap", o.swap);
  setVal("hw-bl", String(o.bl));
  setVal("hw-out", String(o.out));
  setVal("hw-dz", o.dz);
  setVal("hw-spd", o.spd);
  updateJoySliderLabels();
  setAxisUI("ax", o.ax);
  setAxisUI("ay", o.ay);
  JOY_BUTTONS.forEach(b => setActionUI(b, cfg.joyActs[b]));

  const rm = document.getElementById("hw-remove-btn");
  if (rm) rm.style.display = hasJoystick() ? "" : "none";
  const title = document.getElementById("hw-title");
  if (title) title.textContent = hasJoystick() ? "PS2 Joystick" : "Add PS2 Joystick";
}

function updateJoySliderLabels() {
  const dz = document.getElementById("hw-dz"), spd = document.getElementById("hw-spd");
  const l1 = document.getElementById("hw-dz-val"), l2 = document.getElementById("hw-spd-val");
  if (dz && l1) l1.textContent = dz.value + "%";
  if (spd && l2) l2.textContent = spd.value;
}

function fillClassicJoyPins() {
  const chosen = {};
  JOY_ROLES.forEach(r => { chosen[r] = isPinSafe(JOY_CLASSIC_PINS[r]) ? JOY_CLASSIC_PINS[r] : -1; });
  const owners = getPinOwners();
  JOY_ROLES.forEach(r => {
    if (owners[chosen[r]] && (owners[chosen[r]].kind === "servo" || owners[chosen[r]].kind === "motor")) {
      chosen[r] = -1;
    }
  });
  refreshJoyPinSelects(chosen);
  showToast("Filled classic pin set (VRX 1, VRY 2, SW 9, K1-K4 5-8)", "info");
}

function joyPinsCommand() {
  const j = hardwareConfig.joystick;
  return `setpins joy ${JOY_ROLES.map(r => j[r]).join(" ")}`;
}

async function sendJoystickPins() {
  saveHardwareToStorage();
  await sendCommand(joyPinsCommand());
  setTimeout(() => sendCommand("gethw"), 250);
}

async function saveAllHardwareConfig() {
  const pins = joySelectedPins();

  const seen = {};
  for (const r of JOY_ROLES) {
    const p = pins[r];
    if (p < 0) continue;
    if (!isPinSafe(p)) { showToast(`GPIO ${p} is not allowed (${pinBlockReason(p)})`, "error"); return; }
    if ((r === "vrx" || r === "vry") && !isPinAdc(p)) { showToast(`${r.toUpperCase()} needs an ADC pin (GPIO 1-10)`, "error"); return; }
    if (seen[p]) { showToast(`GPIO ${p} is used twice (${seen[p].toUpperCase()} and ${r.toUpperCase()})`, "error"); return; }
    seen[p] = r;
  }
  const owners = getPinOwners();
  for (const r of JOY_ROLES) {
    const o = owners[pins[r]];
    if (pins[r] >= 0 && o && (o.kind === "servo" || o.kind === "motor")) {
      showToast(`GPIO ${pins[r]} is already used by ${o.label}`, "error");
      return;
    }
  }

  const opts = {
    en: document.getElementById("hw-en").checked ? 1 : 0,
    invx: document.getElementById("hw-invx").checked ? 1 : 0,
    invy: document.getElementById("hw-invy").checked ? 1 : 0,
    swap: document.getElementById("hw-swap").checked ? 1 : 0,
    bl: parseInt(document.getElementById("hw-bl").value, 10) || 0,
    out: parseInt(document.getElementById("hw-out").value, 10),
    dz: parseInt(document.getElementById("hw-dz").value, 10),
    spd: parseInt(document.getElementById("hw-spd").value, 10),
    ax: readAxisUI("ax"),
    ay: readAxisUI("ay")
  };
  if (isNaN(opts.out)) opts.out = 2;
  const acts = {};
  JOY_BUTTONS.forEach(b => { acts[b] = readActionUI(b); });

  JOY_ROLES.forEach(r => { hardwareConfig.joystick[r] = pins[r]; });
  hardwareConfig.joyOpts = opts;
  hardwareConfig.joyActs = acts;
  saveHardwareToStorage();

  await sendCommand(joyPinsCommand());
  await sendCommand(`joycfg en=${opts.en} invx=${opts.invx} invy=${opts.invy} swap=${opts.swap} bl=${opts.bl} out=${opts.out} dz=${opts.dz} spd=${opts.spd}`);
  await sendCommand(`joyaxis x ${opts.ax}`);
  await sendCommand(`joyaxis y ${opts.ay}`);
  for (const b of JOY_BUTTONS) await sendCommand(`joyact ${b} ${acts[b]}`);
  setTimeout(() => { sendCommand("gethw"); sendCommand("getjoy"); }, 400);

  showToast(hasJoystick() ? "Joystick settings saved" : "Joystick disabled", "success");
  closeHardwareModal();
  const pm = document.getElementById("pin-map-modal");
  if (pm && pm.style.display === "flex") renderPinMap();
}

async function removeJoystick() {
  if (!confirm("Remove the PS2 joystick and free all its GPIO pins?")) return;
  JOY_ROLES.forEach(r => { hardwareConfig.joystick[r] = -1; });
  await sendJoystickPins();
  populateJoystickInputs();
  closeHardwareModal();
  showToast("Joystick removed", "warn");
}

function recenterJoystick() {
  sendCommand("joycal");
  showToast("Re-centering: keep the stick untouched", "info");
}

function applyReceivedHardwarePins(text) {
  const m = text.match(/joy=([-\d]+),([-\d]+),([-\d]+),([-\d]+),([-\d]+),([-\d]+),([-\d]+)/);
  if (m) {
    JOY_ROLES.forEach((r, i) => { hardwareConfig.joystick[r] = parseInt(m[i + 1], 10); });
  }
  saveHardwareToStorage();
  const modal = document.getElementById("hw-config-modal");
  if (modal && modal.style.display === "flex") populateJoystickInputs();
  const pm = document.getElementById("pin-map-modal");
  if (pm && pm.style.display === "flex") renderPinMap();
}

let joyRxDraft = null;
function applyReceivedJoyLine(text) {
  if (text.startsWith("JOYCFG:")) {
    joyRxDraft = { opts: {}, acts: {} };
    text.substring(7).split(",").forEach(kv => {
      const i = kv.indexOf("=");
      if (i < 0) return;
      const k = kv.substring(0, i), v = kv.substring(i + 1);
      joyRxDraft.opts[k] = (k === "ax" || k === "ay") ? v : parseInt(v, 10);
    });
    return;
  }
  if (text.startsWith("JOYACT:") && joyRxDraft) {
    const body = text.substring(7);
    const i = body.indexOf("=");
    if (i > 0) joyRxDraft.acts[body.substring(0, i)] = body.substring(i + 1);
    return;
  }
  if (text.startsWith("JOYDONE") && joyRxDraft) {
    Object.assign(hardwareConfig.joyOpts, joyRxDraft.opts);
    Object.assign(hardwareConfig.joyActs, joyRxDraft.acts);
    joyRxDraft = null;
    saveHardwareToStorage();
    const modal = document.getElementById("hw-config-modal");
    if (modal && modal.style.display === "flex") populateJoystickInputs();
  }
}

function applyStatusExtras(text) {
  const usb = (text.match(/usb=(\d)/) || [])[1];
  const ble = (text.match(/blehid=(\d)/) || [])[1];
  const joy = (text.match(/joy=(\d)/) || [])[1];
  const set = (id, on, label) => {
    const el = document.getElementById(id);
    if (!el) return;
    el.textContent = `${label}: ${on ? "connected" : "not connected"}`;
    el.className = "link-chip " + (on ? "link-on" : "link-off");
  };
  if (usb !== undefined) set("hw-link-usb", usb === "1", "USB mouse");
  if (ble !== undefined) set("hw-link-ble", ble === "1", "Bluetooth mouse");
  if (joy !== undefined) {
    const el = document.getElementById("hw-link-joy");
    if (el) {
      el.textContent = `Joystick: ${joy === "1" ? "active" : "off"}`;
      el.className = "link-chip " + (joy === "1" ? "link-on" : "link-off");
    }
  }
}