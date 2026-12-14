
// ---------------------------------------------------------------------------
// GPIO safety list + GPIO Map screen (ESP32-S3 / ESP32-S3-Zero).
// The ESP32 reports the pins it considers safe ("getpins"). Until it answers, the
// built-in list below (matching the firmware) is used, so the screen also works offline.
// ---------------------------------------------------------------------------

const BUILTIN_PIN_INFO = {
  ok: [1, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 21, 38, 39, 40, 41, 42, 47, 48],
  adc: [1, 2, 4, 5, 6, 7, 8, 9, 10],
  bad: [
    { pins: "0", reason: "strapping pin (BOOT button)" },
    { pins: "3", reason: "strapping pin (JTAG source)" },
    { pins: "19-20", reason: "native USB D-/D+ (used for USB port)" },
    { pins: "22-25", reason: "does not exist on ESP32-S3" },
    { pins: "26-32", reason: "internal SPI flash" },
    { pins: "33-37", reason: "octal flash / PSRAM / not exposed on ESP32-S3-Zero" },
    { pins: "43-44", reason: "UART0 TX/RX (serial console)" },
    { pins: "45", reason: "strapping pin (VDD_SPI voltage)" },
    { pins: "46", reason: "strapping pin (boot log / ROM print)" }
  ],
  notes: {
    21: "on-board WS2812 RGB LED on ESP32-S3-Zero",
    47: "bottom pad on ESP32-S3-Zero",
    48: "on-board RGB LED on YD-ESP32-S3 (bottom pad on Zero)"
  }
};

let pinInfo = JSON.parse(JSON.stringify(BUILTIN_PIN_INFO));
let pinInfoFromEsp = false;

const JOY_ROLE_LABEL = {
  vrx: "Joystick VRX",
  vry: "Joystick VRY",
  sw: "Joystick SW (click)",
  k1: "Joystick K1",
  k2: "Joystick K2",
  k3: "Joystick K3",
  k4: "Joystick K4"
};

function isPinSafe(pin) { return pinInfo.ok.includes(pin); }
function isPinAdc(pin) { return pinInfo.adc.includes(pin); }

function pinBlockReason(pin) {
  for (const b of pinInfo.bad) {
    const m = String(b.pins).split("-").map(n => parseInt(n, 10));
    const lo = m[0], hi = m.length > 1 ? m[1] : m[0];
    if (pin >= lo && pin <= hi) return b.reason;
  }
  return "not a usable GPIO";
}

function handlePinsTelemetry(text) {
  if (text.startsWith("PINS:ok=")) {
    pinInfo.ok = text.substring(8).split(",").map(n => parseInt(n, 10)).filter(n => !isNaN(n));
    pinInfo.bad = [];
    pinInfo.notes = {};
    return;
  }
  if (text.startsWith("PINS:adc=")) {
    pinInfo.adc = text.substring(9).split(",").map(n => parseInt(n, 10)).filter(n => !isNaN(n));
    return;
  }
  if (text.startsWith("PINBAD:")) {
    const [pins, reason] = text.substring(7).split("|");
    pinInfo.bad.push({ pins: pins, reason: reason || "reserved" });
    return;
  }
  if (text.startsWith("PINNOTE:")) {
    const [pin, note] = text.substring(8).split("|");
    pinInfo.notes[parseInt(pin, 10)] = note || "";
    return;
  }
  if (text.startsWith("PINSDONE")) {
    pinInfoFromEsp = true;
    onPinInfoUpdated();
  }
}

function refreshPinMapIfOpen() {
  const m = document.getElementById("pin-map-modal");
  if (m && m.style.display === "flex") renderPinMap();
}

function onPinInfoUpdated() {
  if (typeof sanitizeHardwareConfigPins === "function") sanitizeHardwareConfigPins();
  refreshPinMapIfOpen();
}

// Who uses which pin right now: { pin: {kind:"servo"|"motor"|"joy", id|role, label} }
function getPinOwners() {
  const owners = {};
  (typeof servoControllers !== "undefined" ? servoControllers : []).forEach(s => {
    if (s.active !== false && s.gpio >= 0) {
      owners[s.gpio] = { kind: "servo", id: s.id, label: `Servo: ${s.name}` };
    }
  });
  (typeof motorControllers !== "undefined" ? motorControllers : []).forEach(m => {
    if (m.active === false) return;
    if (m.in1 >= 0) {
      const r1 = m.mode === "dirpwm" ? "DIR" : "IN1";
      owners[m.in1] = { kind: "motor", id: m.id, role: "in1", label: `Motor: ${m.name} (${r1})` };
    }
    if (m.in2 >= 0) {
      owners[m.in2] = { kind: "motor", id: m.id, role: "in2", label: `Motor: ${m.name} (IN2)` };
    }
    if (m.pwm >= 0) {
      owners[m.pwm] = { kind: "motor", id: m.id, role: "pwm", label: `Motor: ${m.name} (PWM)` };
    }
  });
  if (typeof hardwareConfig !== "undefined") {
    JOY_ROLES.forEach(role => {
      const p = hardwareConfig.joystick[role];
      if (p >= 0) owners[p] = { kind: "joy", role: role, label: JOY_ROLE_LABEL[role] };
    });
  }
  return owners;
}

function fillPinSelect(sel, opts) {
  const o = Object.assign({
    current: -1,
    adcOnly: false,
    allowNone: false,
    noneLabel: "- not used -",
    selfOwner: () => false,
    extraTaken: []
  }, opts);
  const owners = getPinOwners();
  sel.innerHTML = "";
  if (o.allowNone) {
    const none = document.createElement("option");
    none.value = "-1";
    none.textContent = o.noneLabel;
    sel.appendChild(none);
  }
  const list = o.adcOnly ? pinInfo.adc : pinInfo.ok;
  list.forEach(p => {
    const opt = document.createElement("option");
    opt.value = String(p);
    let label = `GPIO ${p}`;
    if (isPinAdc(p)) label += " (ADC)";
    if (pinInfo.notes[p]) label += ` - ${pinInfo.notes[p]}`;
    const owner = owners[p];
    if (owner && !o.selfOwner(owner)) {
      label += `  [in use: ${owner.label}]`;
      opt.disabled = true;
    } else if (o.extraTaken.includes(p)) {
      label += "  [used above]";
      opt.disabled = true;
    }
    opt.textContent = label;
    sel.appendChild(opt);
  });
  if (o.current >= 0 && !list.includes(o.current)) {
    const bad = document.createElement("option");
    bad.value = String(o.current);
    bad.textContent = `GPIO ${o.current} - NOT ALLOWED (${pinBlockReason(o.current)}) - pick another`;
    bad.disabled = true;
    sel.appendChild(bad);
  }
  sel.value = String(o.current);
  if (sel.value !== String(o.current)) {
    const first = Array.from(sel.options).find(x => !x.disabled);
    if (first) sel.value = first.value;
  }
}

function firstFreePin(preferred, adcOnly, excludeList) {
  const owners = getPinOwners();
  const excluded = new Set(excludeList || []);
  const list = adcOnly ? pinInfo.adc : pinInfo.ok;
  if (preferred !== undefined && list.includes(preferred) && !owners[preferred] && !excluded.has(preferred)) {
    return preferred;
  }
  const free = list.find(p => !owners[p] && !excluded.has(p));
  return free === undefined ? -1 : free;
}

// ------------------------- GPIO Map modal ---------------------------------
function openPinMapModal() {
  const m = document.getElementById("pin-map-modal");
  if (!m) return;
  renderPinMap();
  m.style.display = "flex";
  if (typeof isConnected !== "undefined" && isConnected) {
    sendCommand("getpins");
    sendCommand("getmotors");
    sendCommand("getservos");
    sendCommand("gethw");
  }
}

function closePinMapModal() {
  const m = document.getElementById("pin-map-modal");
  if (m) m.style.display = "none";
}

function renderPinMap() {
  const list = document.getElementById("pin-map-list");
  if (!list) return;
  const owners = getPinOwners();
  const used = Object.keys(owners).length;

  const src = document.getElementById("pin-map-source");
  if (src) {
    src.textContent = `${pinInfo.ok.length} usable pins, ${used} in use - ` +
      (pinInfoFromEsp ? "pin list read from your ESP32" : "built-in pin list (connect to verify with the ESP32)");
  }

  const joyBtn = document.getElementById("pin-map-joy-btn");
  if (joyBtn) joyBtn.textContent = hasJoystick() ? "Edit PS2 Joystick" : "+ Add PS2 Joystick";

  list.innerHTML = "";
  pinInfo.ok.forEach(p => {
    const row = document.createElement("div");
    row.className = "pin-row" + (owners[p] ? " pin-used-" + owners[p].kind : "");
    const o = owners[p];
    let status = '<span class="pin-free">free</span>';
    let actions = `<button type="button" class="trim-btn pin-act" style="background:#059669;" onclick="pinMapAddMotor(${p})">+ Motor</button>
                   <button type="button" class="trim-btn pin-act" onclick="pinMapAddServo(${p})">+ Servo</button>
                   <button type="button" class="trim-btn pin-act" onclick="pinMapAddJoy(${p})">+ Joy</button>`;
    if (o && o.kind === "servo") {
      status = `<span class="pin-tag pin-tag-servo">${escapeHtml(o.label)}</span>`;
      actions = `<button type="button" class="trim-btn pin-act" onclick="pinMapEditServo(${o.id})">Edit</button>
                 <button type="button" class="trim-btn pin-act" style="background:#dc2626;" onclick="pinMapRemoveServo(${o.id})">Remove</button>`;
    } else if (o && o.kind === "motor") {
      status = `<span class="pin-tag pin-tag-motor">${escapeHtml(o.label)}</span>`;
      actions = `<button type="button" class="trim-btn pin-act" onclick="pinMapEditMotor(${o.id})">Edit</button>
                 <button type="button" class="trim-btn pin-act" style="background:#dc2626;" onclick="pinMapRemoveMotor(${o.id})">Remove</button>`;
    } else if (o && o.kind === "joy") {
      status = `<span class="pin-tag pin-tag-joy">${escapeHtml(o.label)}</span>`;
      actions = `<button type="button" class="trim-btn pin-act" onclick="pinMapEditJoy()">Edit</button>
                 <button type="button" class="trim-btn pin-act" style="background:#dc2626;" onclick="pinMapUnmapJoy('${o.role}')">Unmap</button>`;
    }
    const adc = isPinAdc(p) ? '<span class="pin-adc">ADC</span>' : "";
    const note = pinInfo.notes[p] ? `<div class="pin-note">${escapeHtml(pinInfo.notes[p])}</div>` : "";
    row.innerHTML = `
      <div class="pin-num">GPIO ${p} ${adc}</div>
      <div class="pin-status">${status}${note}</div>
      <div class="pin-actions">${actions}</div>`;
    list.appendChild(row);
  });

  const bad = document.getElementById("pin-map-blocked");
  if (bad) {
    bad.innerHTML = pinInfo.bad.map(b =>
      `<div class="pin-bad-row"><strong>GPIO ${escapeHtml(String(b.pins))}</strong><span>${escapeHtml(b.reason)}</span></div>`
    ).join("");
  }
}

function pinMapAddMotor(pin) {
  closePinMapModal();
  if (typeof openAddMotorDialog === "function") openAddMotorDialog(pin);
}

function pinMapEditMotor(id) {
  closePinMapModal();
  if (typeof openEditMotorDialog === "function") openEditMotorDialog(id);
}

async function pinMapRemoveMotor(id) {
  if (typeof deleteMotorController === "function") await deleteMotorController(id);
  renderPinMap();
}

function pinMapAddServo(pin) {
  closePinMapModal();
  openAddServoDialog(pin);
}

function pinMapEditServo(id) {
  closePinMapModal();
  openEditServoDialog(id);
}

async function pinMapRemoveServo(id) {
  await deleteServoController(id);
  renderPinMap();
}

function pinMapAddJoy(pin) {
  closePinMapModal();
  openJoystickModal(pin);
}

function pinMapEditJoy() {
  closePinMapModal();
  openJoystickModal();
}

async function pinMapUnmapJoy(role) {
  hardwareConfig.joystick[role] = -1;
  await sendJoystickPins();
  renderPinMap();
  showToast(`Unmapped joystick ${role.toUpperCase()}`, "info");
}
