const UART_SERVICE_UUID = "6e400001-b5a3-f393-e0a9-e50e24dcca9e";
const UART_RX_CHAR_UUID = "6e400002-b5a3-f393-e0a9-e50e24dcca9e";
const UART_TX_CHAR_UUID = "6e400003-b5a3-f393-e0a9-e50e24dcca9e";

let isConnected = false;
let isConnecting = false;
let bleBackend = null;
let nativeDeviceId = null;
let activeNativeListeners = [];
let webDevice = null;
let webServer = null;
let webTxChar = null;
let webRxNotifyChar = null;

let currentEspBleName = "";
let awaitingBleRenameAck = false;
let lastNotifResultRef = null;
let lastNotifTimestamp = 0;
let rxDiagCount = 0;

let rxCount = 0;
let txCount = 0;
let rawLogLines = [];
let rxLineBuffer = "";
let cmdQueue = [];
let offlineConfigQueue = [];
let isProcessingQueue = false;
let toastTimeout = null;

function updateCounterDisplay() {
  const el = document.getElementById("ble-counters");
  if (el) el.innerText = `RX: ${rxCount} | TX: ${txCount}`;
}

function showToast(msg, type = "info") {
  const toast = document.getElementById("toast-notification");
  const text = document.getElementById("toast-message");
  const icon = document.getElementById("toast-icon");
  if (!toast || !text) return;

  text.innerText = msg;
  if (type === "success") {
    toast.style.borderColor = "#10b981";
    if (icon) icon.style.color = "#10b981";
  } else if (type === "error") {
    toast.style.borderColor = "#ef4444";
    if (icon) icon.style.color = "#ef4444";
  } else if (type === "warn") {
    toast.style.borderColor = "#f59e0b";
    if (icon) icon.style.color = "#f59e0b";
  } else {
    toast.style.borderColor = "#38bdf8";
    if (icon) icon.style.color = "#38bdf8";
  }

  toast.classList.add("show");
  if (toastTimeout) clearTimeout(toastTimeout);
  toastTimeout = setTimeout(() => { toast.classList.remove("show"); }, 2600);
}

function getBleBackend() {
  if (window.BluetoothLe) return { type: "capacitor", ble: window.BluetoothLe, owner: window };
  if (window.parent?.BluetoothLe) return { type: "capacitor", ble: window.parent.BluetoothLe, owner: window.parent };
  if (window.Capacitor?.Plugins?.BluetoothLe) return { type: "capacitor", ble: window.Capacitor.Plugins.BluetoothLe, owner: window };
  if (window.parent?.Capacitor?.Plugins?.BluetoothLe) return { type: "capacitor", ble: window.parent.Capacitor.Plugins.BluetoothLe, owner: window.parent };
  if (navigator.bluetooth) return { type: "web-bluetooth", owner: window };
  return null;
}

function initBackendUI() {
  const backend = getBleBackend();
  const badge = document.getElementById("backend-badge");
  if (!backend) { if (badge) badge.innerText = "No BLE"; return; }
  if (backend.type === "capacitor") {
    bleBackend = "capacitor";
    if (badge) { badge.innerText = "iOS CoreBLE"; badge.style.color = "#6ee7b7"; }
  } else {
    bleBackend = "web-bluetooth";
    if (badge) { badge.innerText = "Web BLE"; badge.style.color = "#7dd3fc"; }
  }
}

async function clearNativeListeners() {
  for (const listener of activeNativeListeners) {
    try {
      if (listener && typeof listener.remove === "function") {
        await listener.remove();
      }
    } catch (e) {}
  }
  activeNativeListeners = [];
}

async function toggleConnection() {
  if (isConnecting) return;
  if (isConnected) await disconnectDevice();
  else await connectDevice();
}

async function connectDevice() {
  if (isConnecting || isConnected) return;
  isConnecting = true;

  const backend = getBleBackend();
  if (!backend) {
    showToast("Bluetooth is unavailable in this environment.", "error");
    appendLog("Error", "No BluetoothLe plugin found in window or parent.");
    isConnecting = false;
    return;
  }

  setUiState("Connecting...", "#f59e0b", "Connecting");
  appendLog("BLE", "Opening BLE device picker...");

  try {
    if (backend.type === "capacitor") {
      const Ble = backend.ble;
      await Ble.initialize();

      const device = await Ble.requestDevice({ services: [UART_SERVICE_UUID] });
      if (!device || !device.deviceId) throw new Error("No device selected.");

      nativeDeviceId = device.deviceId;
      appendLog("BLE", `Connecting to ${device.name || nativeDeviceId}...`);

      try { if (Ble.stopLEScan) await Ble.stopLEScan(); } catch (e) {}

      await clearNativeListeners();
      await Ble.connect({ deviceId: nativeDeviceId });
      await new Promise(r => setTimeout(r, 600));

      const onNotificationEvent = (result) => {
        if (!result) return;
        const now = Date.now();
        if (result === lastNotifResultRef && (now - lastNotifTimestamp) < 5) {
          return;
        }
        lastNotifResultRef = result;
        lastNotifTimestamp = now;

        const decoded = universalBleDecode(result);
        if (decoded) {
          handleIncomingBleData(decoded, "NOTIF", result);
        } else if (rxDiagCount < 4) {
          rxDiagCount++;
          appendLog("BLE-DIAG", `Empty decode (${describeRawPayload(result)})`);
        }
      };

      const onDisconnectEvent = (info) => {
        if (!info || !info.deviceId || info.deviceId === nativeDeviceId) {
          appendLog("BLE", "Device disconnected.");
          onDisconnectedCleanup();
        }
      };

      if (Ble.addListener) {
        const notifKeys = [
          `notification|${nativeDeviceId}|${UART_SERVICE_UUID}|${UART_TX_CHAR_UUID}`,
          `notification|${nativeDeviceId}|${UART_SERVICE_UUID.toUpperCase()}|${UART_TX_CHAR_UUID.toUpperCase()}`,
          "notification"
        ];
        for (const key of notifKeys) {
          try {
            const handle = await Ble.addListener(key, onNotificationEvent);
            if (handle) activeNativeListeners.push(handle);
          } catch (e) {}
        }

        const discKeys = [
          `disconnected|${nativeDeviceId}`,
          "disconnected"
        ];
        for (const key of discKeys) {
          try {
            const handle = await Ble.addListener(key, onDisconnectEvent);
            if (handle) activeNativeListeners.push(handle);
          } catch (e) {}
        }
      }

      try {
        await Ble.startNotifications({
          deviceId: nativeDeviceId,
          service: UART_SERVICE_UUID,
          characteristic: UART_TX_CHAR_UUID
        });
        appendLog("BLE", "Notifications registered on TX Characteristic.");
      } catch (notifErr) {
        appendLog("BLE Warn", `Notify registration: ${notifErr.message || notifErr}`);
      }

      onConnectedSuccess(device.name || "ESP32S3-Servo");

    } else if (backend.type === "web-bluetooth") {
      webDevice = await navigator.bluetooth.requestDevice({
        filters: [
          { services: [UART_SERVICE_UUID] },
          { namePrefix: "ESP" }
        ],
        optionalServices: [UART_SERVICE_UUID]
      });

      webDevice.addEventListener("gattserverdisconnected", onDisconnectedCleanup);
      webServer = await webDevice.gatt.connect();

      const service = await webServer.getPrimaryService(UART_SERVICE_UUID);
      webTxChar = await service.getCharacteristic(UART_RX_CHAR_UUID);

      try {
        webRxNotifyChar = await service.getCharacteristic(UART_TX_CHAR_UUID);
        await webRxNotifyChar.startNotifications();
        webRxNotifyChar.addEventListener("characteristicvaluechanged", (e) => {
          const decoded = universalBleDecode(e.target.value);
          if (decoded) handleIncomingBleData(decoded, "WEB-BLE", e.target.value);
        });
      } catch (notifErr) {
        appendLog("BLE Warn", `Web notify setup: ${notifErr.message || notifErr}`);
      }

      onConnectedSuccess(webDevice.name || "ESP32S3-Servo");
    }
  } catch (err) {
    if (!isConnected) {
      appendLog("Error", `Connection failed: ${err.message || err}`);
      showToast("Bluetooth failed to connect", "error");
      onDisconnectedCleanup();
    }
  } finally {
    isConnecting = false;
  }
}

async function disconnectDevice() {
  const backend = getBleBackend();
  try {
    if (backend && backend.type === "capacitor" && nativeDeviceId) {
      try {
        await backend.ble.stopNotifications({
          deviceId: nativeDeviceId,
          service: UART_SERVICE_UUID,
          characteristic: UART_TX_CHAR_UUID
        });
      } catch (e) {}
      await clearNativeListeners();
      await backend.ble.disconnect({ deviceId: nativeDeviceId });
    } else if (webDevice?.gatt?.connected) {
      await webDevice.gatt.disconnect();
    }
  } catch (e) {}
  onDisconnectedCleanup();
}

function onConnectedSuccess(name) {
  isConnected = true;
  isConnecting = false;
  currentEspBleName = name;
  awaitingBleRenameAck = false;
  lastNotifResultRef = null;
  rxDiagCount = 0;
  rxLineBuffer = "";
  document.getElementById("device-name").innerText = name;
  setUiState("Connected", "#10b981", "Disconnect");
  appendLog("BLE", `Connected to ${name}. Telemetry online.`);
  showToast(`Connected to ${name}`, "success");

  setTimeout(async () => {
    if (offlineConfigQueue.length > 0) {
      appendLog("BLE", `Syncing ${offlineConfigQueue.length} offline config change(s)...`);
      const pending = offlineConfigQueue.splice(0, offlineConfigQueue.length);
      for (const cmd of pending) {
        await sendCommand(cmd);
      }
    }
    await sendCommand("status");
    setTimeout(() => sendCommand("getpins"), 200);
    setTimeout(() => sendCommand("getmotors"), 450);
    setTimeout(() => sendCommand("getservos"), 700);
    setTimeout(() => sendCommand("gethw"), 950);
    setTimeout(() => sendCommand("getjoy"), 1200);
    setTimeout(() => sendCommand("getname"), 1450);
  }, 600);
}

function onDisconnectedCleanup() {
  isConnected = false;
  isConnecting = false;
  nativeDeviceId = null;
  webDevice = null;
  webServer = null;
  webTxChar = null;
  webRxNotifyChar = null;
  currentEspBleName = "";
  awaitingBleRenameAck = false;
  lastNotifResultRef = null;
  rxLineBuffer = "";
  cmdQueue = [];
  isProcessingQueue = false;
  clearNativeListeners();
  closeBleRenameModal();
  document.getElementById("device-name").innerText = "None Connected";
  setUiState("Disconnected", "#f43f5e", "Connect BLE");
}

function openBleRenameModal() {
  if (!isConnected) {
    showToast("Connect to ESP32 via BLE first", "warn");
    appendLog("BLE", "Connect to a device before renaming.");
    return;
  }

  const modal = document.getElementById("ble-rename-modal");
  const inp = document.getElementById("ble-rename-input");
  if (!modal || !inp) return;

  const currentName = currentEspBleName || document.getElementById("device-name")?.innerText || "ESP32S3-Servo";
  inp.value = currentName === "None Connected" ? "ESP32S3-Servo" : currentName.slice(0, 24);
  onBleRenameInputChange();
  modal.style.display = "flex";
  setTimeout(() => { inp.focus(); inp.select(); }, 50);
}

function closeBleRenameModal() {
  const modal = document.getElementById("ble-rename-modal");
  if (modal) modal.style.display = "none";
}

function onBleRenameInputChange() {
  const inp = document.getElementById("ble-rename-input");
  const cnt = document.getElementById("ble-rename-count");
  if (inp && cnt) {
    cnt.innerText = `${inp.value.length} / 24`;
  }
}

async function forgetBlePairings() {
  if (!isConnected) {
    showToast("Connect to ESP32 via BLE first", "warn");
    return;
  }
  if (!confirm("Delete ALL Bluetooth pairings stored on the ESP32?\n\nPCs / phones that use it as a mouse will need to be removed and paired again.")) return;
  await sendCommand("clearbonds");
  showToast("All stored Bluetooth pairings deleted", "warn");
}

function resetBleNameDefault() {
  const inp = document.getElementById("ble-rename-input");
  if (inp) {
    inp.value = "ESP32S3-Servo";
    onBleRenameInputChange();
  }
}

async function submitBleRename(e) {
  if (e) e.preventDefault();
  if (!isConnected) {
    showToast("Not connected to ESP32", "error");
    closeBleRenameModal();
    return;
  }

  const inp = document.getElementById("ble-rename-input");
  if (!inp) return;

  const cleaned = inp.value.replace(/[^\x20-\x7E]/g, "").trim().slice(0, 24);
  if (!cleaned) {
    showToast("Enter a valid name (1-24 ASCII chars)", "warn");
    return;
  }

  awaitingBleRenameAck = true;
  closeBleRenameModal();
  await sendCommand(`setname ${cleaned}`);

  setTimeout(() => {
    if (awaitingBleRenameAck) {
      awaitingBleRenameAck = false;
    }
  }, 3000);
}

async function sendCommand(commandText) {
  cmdQueue.push(commandText);
  if (isProcessingQueue) return;
  isProcessingQueue = true;

  while (cmdQueue.length > 0) {
    const nextCmd = cmdQueue.shift();
    await executeSendCommand(nextCmd);
    if (cmdQueue.length > 0) {
      await new Promise(r => setTimeout(r, 40));
    }
  }
  isProcessingQueue = false;
}

function textToHexBytes(str, spaced = true) {
  let hex = "";
  for (let i = 0; i < str.length; i++) {
    let h = str.charCodeAt(i).toString(16);
    hex += (h.length === 1 ? "0" + h : h) + (spaced ? " " : "");
  }
  return hex.trim();
}

function textToBase64(str) {
  try { return btoa(str); } catch (e) { return ""; }
}

function buildOwnerDataView(ownerWin, uint8) {
  const OwnerBuffer = (ownerWin && ownerWin.ArrayBuffer) ? ownerWin.ArrayBuffer : ArrayBuffer;
  const OwnerUint8 = (ownerWin && ownerWin.Uint8Array) ? ownerWin.Uint8Array : Uint8Array;
  const OwnerDV = (ownerWin && ownerWin.DataView) ? ownerWin.DataView : DataView;

  const buf = new OwnerBuffer(uint8.byteLength);
  new OwnerUint8(buf).set(uint8);
  return new OwnerDV(buf);
}

function isConfigCommand(cmd) {
  return (
    cmd.startsWith("srv_cfg ") ||
    cmd.startsWith("srv_add ") ||
    cmd.startsWith("srv_del ") ||
    cmd.startsWith("mtr_cfg ") ||
    cmd.startsWith("mtr_add ") ||
    cmd.startsWith("mtr_name ") ||
    cmd.startsWith("mtr_del ") ||
    cmd.startsWith("setpins ") ||
    cmd.startsWith("joycfg ") ||
    cmd.startsWith("joyact ") ||
    cmd.startsWith("joyaxis ") ||
    cmd === "srv_cal_save"
  );
}

async function executeSendCommand(commandText) {
  if (!isConnected) {
    if (isConfigCommand(commandText)) {
      offlineConfigQueue.push(commandText);
      appendLog("Queued (Offline)", commandText);
    } else {
      appendLog("Offline", commandText);
    }
    return;
  }

  const backend = getBleBackend();
  const payload = commandText.endsWith("\n") ? commandText : (commandText + "\n");

  try {
    if (backend && backend.type === "capacitor" && nativeDeviceId) {
      const Ble = backend.ble;
      const uint8 = new TextEncoder().encode(payload);
      const dataViewPayload = buildOwnerDataView(backend.owner, uint8);
      const hexPayloadSpaced = textToHexBytes(payload, true);
      const hexPayloadCompact = textToHexBytes(payload, false);
      const b64Payload = textToBase64(payload);

      let writeSuccess = false;

      if (Ble.writeWithoutResponse) {
        try {
          await Ble.writeWithoutResponse({
            deviceId: nativeDeviceId,
            service: UART_SERVICE_UUID,
            characteristic: UART_RX_CHAR_UUID,
            value: dataViewPayload
          });
          writeSuccess = true;
        } catch (e1) {}
      }

      if (!writeSuccess && Ble.writeWithoutResponse) {
        try {
          await Ble.writeWithoutResponse({
            deviceId: nativeDeviceId,
            service: UART_SERVICE_UUID,
            characteristic: UART_RX_CHAR_UUID,
            value: hexPayloadSpaced
          });
          writeSuccess = true;
        } catch (e2) {}
      }

      if (!writeSuccess && Ble.writeWithoutResponse) {
        try {
          await Ble.writeWithoutResponse({
            deviceId: nativeDeviceId,
            service: UART_SERVICE_UUID,
            characteristic: UART_RX_CHAR_UUID,
            value: hexPayloadCompact
          });
          writeSuccess = true;
        } catch (e2b) {}
      }

      if (!writeSuccess && Ble.write) {
        try {
          await Ble.write({
            deviceId: nativeDeviceId,
            service: UART_SERVICE_UUID,
            characteristic: UART_RX_CHAR_UUID,
            value: dataViewPayload
          });
          writeSuccess = true;
        } catch (e3) {}
      }

      if (!writeSuccess && Ble.write) {
        try {
          await Ble.write({
            deviceId: nativeDeviceId,
            service: UART_SERVICE_UUID,
            characteristic: UART_RX_CHAR_UUID,
            value: b64Payload
          });
          writeSuccess = true;
        } catch (e4) {
          throw e4;
        }
      }

      txCount++;
      updateCounterDisplay();
      if (commandText !== "status" && !commandText.startsWith("get")) {
        appendLog("TX", commandText);
      }

    } else if (webTxChar) {
      const encoder = new TextEncoder();
      const bytes = encoder.encode(payload);

      if (webTxChar.writeValueWithoutResponse) await webTxChar.writeValueWithoutResponse(bytes);
      else await webTxChar.writeValue(bytes);

      txCount++;
      updateCounterDisplay();
      if (commandText !== "status" && !commandText.startsWith("get")) {
        appendLog("TX", commandText);
      }
    }
  } catch (err) {
    const errMsg = err.message || String(err);
    appendLog("Send Error", errMsg);
    if (errMsg.toLowerCase().includes("not connected") || errMsg.toLowerCase().includes("disconnected")) {
      onDisconnectedCleanup();
    }
  }
}

function describeRawPayload(raw) {
  try {
    if (raw === null) return "null";
    if (raw === undefined) return "undefined";
    const val = (typeof raw === "object" && raw.value !== undefined) ? raw.value : raw;
    const tag = Object.prototype.toString.call(val);
    if (typeof val === "string") {
      return `string(${val.length}): ${val.slice(0, 40)}`;
    }
    return `${typeof val} ${tag}`;
  } catch (e) {
    return "unknown";
  }
}

function decodeHexToText(hexStr) {
  const clean = hexStr.replace(/\s+/g, "");
  if (clean.length < 2 || clean.length % 2 !== 0) return "";
  const bytes = new Uint8Array(clean.length / 2);
  for (let i = 0; i < clean.length; i += 2) {
    bytes[i / 2] = parseInt(clean.slice(i, i + 2), 16);
  }
  return new TextDecoder().decode(bytes);
}

function isPrintableAsciiText(str) {
  if (!str) return false;
  for (let i = 0; i < str.length; i++) {
    const c = str.charCodeAt(i);
    if (c !== 9 && c !== 10 && c !== 13 && (c < 32 || c > 126)) {
      return false;
    }
  }
  return true;
}

function universalBleDecode(raw) {
  if (raw === null || raw === undefined) return "";

  let val = raw;
  if (typeof val === "object" && val !== null && val.value !== undefined) {
    val = val.value;
  }
  if (val === null || val === undefined) return "";

  const tag = Object.prototype.toString.call(val);

  if (val instanceof ArrayBuffer || tag === "[object ArrayBuffer]") {
    return new TextDecoder().decode(new Uint8Array(val));
  }

  if (ArrayBuffer.isView(val)) {
    try {
      return new TextDecoder().decode(new Uint8Array(val.buffer, val.byteOffset, val.byteLength));
    } catch (e) {
      if (typeof val.byteLength === "number" && typeof val.getUint8 === "function") {
        const bytes = new Uint8Array(val.byteLength);
        for (let i = 0; i < val.byteLength; i++) bytes[i] = val.getUint8(i);
        return new TextDecoder().decode(bytes);
      }
    }
  }

  if (Array.isArray(val)) {
    return new TextDecoder().decode(new Uint8Array(val));
  }

  if (typeof val === "object") {
    if (Array.isArray(val.data)) {
      return new TextDecoder().decode(new Uint8Array(val.data));
    }
    const keys = Object.keys(val);
    if (keys.length > 0 && keys.every(k => /^\d+$/.test(k))) {
      const len = keys.length;
      const bytes = new Uint8Array(len);
      for (let i = 0; i < len; i++) {
        bytes[i] = Number(val[i]) & 0xff;
      }
      return new TextDecoder().decode(bytes);
    }
    return "";
  }

  if (typeof val === "string") {
    const trimmed = val.trim();
    if (!trimmed) return val;

    if (/^([0-9a-fA-F]{2}(\s+[0-9a-fA-F]{2})*)$/.test(trimmed)) {
      return decodeHexToText(trimmed);
    }

    if (trimmed.length >= 4 && trimmed.length % 2 === 0 && /^[0-9a-fA-F]+$/.test(trimmed)) {
      const decodedHex = decodeHexToText(trimmed);
      if (isPrintableAsciiText(decodedHex)) {
        return decodedHex;
      }
    }

    if (/^[A-Za-z0-9+/=]+$/.test(trimmed) && trimmed.length % 4 === 0 && (trimmed.includes("=") || trimmed.length >= 8)) {
      try {
        const bin = atob(trimmed);
        const bytes = new Uint8Array(bin.length);
        for (let i = 0; i < bin.length; i++) {
          bytes[i] = bin.charCodeAt(i);
        }
        const decodedB64 = new TextDecoder().decode(bytes);
        if (isPrintableAsciiText(decodedB64)) {
          return decodedB64;
        }
      } catch (e) {}
    }

    return val;
  }

  return String(val);
}

function handleIncomingBleData(rawText, sourceTag = "BLE", rawOrig = null) {
  if (!rawText) return;

  rxCount++;
  updateCounterDisplay();

  rxLineBuffer += String(rawText).replace(/\r/g, "");
  if (rxLineBuffer.length > 4096) {
    rxLineBuffer = rxLineBuffer.slice(-1024);
  }

  if (!rxLineBuffer.includes("\n")) {
    if (rxDiagCount < 4) {
      rxDiagCount++;
      appendLog("BLE-DIAG", `No newline yet (${describeRawPayload(rawOrig || rawText)})`);
    }
    return;
  }

  const parts = rxLineBuffer.split("\n");
  rxLineBuffer = parts.pop() || "";

  parts.forEach(line => {
    let text = line.trim();
    if (!text) return;

    const quietPrefixes = [
      "STATUS:", "SRV:", "SRVDONE", "MTR:", "MTRDONE",
      "HWPINS:", "BLENAME:", "PINS:", "PINBAD:", "PINNOTE:",
      "PINSDONE", "JOYCFG:", "JOYACT:", "JOYDONE"
    ];
    if (!quietPrefixes.some(pfx => text.startsWith(pfx))) {
      appendLog(sourceTag, text);
    }

    if (text.startsWith("ERR:")) {
      showToast(text.substring(4).trim() || "ESP32 rejected a command", "error");
      clearTimeout(window.__errResyncTimer);
      window.__errResyncTimer = setTimeout(() => {
        sendCommand("getpins");
        sendCommand("getmotors");
        sendCommand("getservos");
        sendCommand("gethw");
        sendCommand("getjoy");
      }, 400);
      return;
    }

    if (text.startsWith("PINS:") || text.startsWith("PINBAD:") || text.startsWith("PINNOTE:") || text.startsWith("PINSDONE")) {
      if (typeof handlePinsTelemetry === "function") handlePinsTelemetry(text);
      return;
    }

    if (text.startsWith("JOYCFG:") || text.startsWith("JOYACT:") || text.startsWith("JOYDONE")) {
      if (typeof applyReceivedJoyLine === "function") applyReceivedJoyLine(text);
      return;
    }

    if (text.startsWith("BLENAME:")) {
      const newName = text.substring(8).trim();
      if (newName) {
        currentEspBleName = newName;
        const dn = document.getElementById("device-name");
        if (dn && isConnected) dn.innerText = newName;
        const inp = document.getElementById("ble-rename-input");
        if (inp && document.activeElement !== inp) {
          inp.value = newName;
          onBleRenameInputChange();
        }
        if (awaitingBleRenameAck) {
          awaitingBleRenameAck = false;
          showToast(`Bluetooth name is now "${newName}"`, "success");
          appendLog("BLE", `Name saved as '${newName}' and advertised right away. If your PC or phone still shows the old name, remove the old device there and pair again.`);
        }
      }
      return;
    }

    if (text.startsWith("STATUS:")) {
      const matchAng = text.match(/angle=(\d+)/i);
      if (matchAng && typeof updateMasterSliderDisplay === "function") {
        updateMasterSliderDisplay(parseInt(matchAng[1], 10));
      }

      if (typeof applyStatusExtras === "function") applyStatusExtras(text);

      const matchRetract = text.match(/retract=(\d+)/i);
      if (matchRetract && typeof setAutoRetractUI === "function") {
        setAutoRetractUI(matchRetract[1] === "1");
      }
      return;
    }

    if (text.startsWith("MTR:")) {
      if (typeof handleReceivedMotorTelemetry === "function") {
        handleReceivedMotorTelemetry(text);
      }
      return;
    }

    if (text.startsWith("MTRDONE")) {
      if (typeof finalizeMotorTelemetrySync === "function") {
        finalizeMotorTelemetrySync();
      }
      return;
    }

    if (text.startsWith("SRV:")) {
      if (typeof handleReceivedServoTelemetry === "function") {
        handleReceivedServoTelemetry(text);
      }
      return;
    }

    if (text.startsWith("SRVDONE")) {
      if (typeof finalizeServoTelemetrySync === "function") {
        finalizeServoTelemetrySync();
      }
      return;
    }

    if (text.startsWith("HWPINS:")) {
      if (typeof applyReceivedHardwarePins === "function") {
        applyReceivedHardwarePins(text);
      }
      return;
    }
  });
}

function setUiState(statusText, dotColor, btnText) {
  document.getElementById("status-text").innerText = statusText;
  const dot = document.getElementById("status-dot");
  dot.style.background = dotColor;
  dot.style.boxShadow = `0 0 6px ${dotColor}`;
  const btn = document.getElementById("connect-btn");
  btn.querySelector("span").innerText = btnText;
}

function appendLog(sender, text) {
  const term = document.getElementById("terminal");
  if (!term) return;
  const time = new Date().toLocaleTimeString().split(" ")[0];
  const entry = `[${time}] ${sender}: ${text}`;
  rawLogLines.push(entry);
  if (rawLogLines.length > 250) rawLogLines.shift();

  const div = document.createElement("div");
  let senderColor = "#38bdf8";
  if (sender === "ESP32" || sender === "NOTIF") senderColor = "#34d399";
  if (sender === "Calibration" || sender === "Trim") senderColor = "#f59e0b";
  if (sender.includes("Error") || sender.includes("Warn") || sender === "BLE-DIAG") senderColor = "#f87171";
  if (sender === "TX") senderColor = "#fbbf24";
  if (sender === "Config" || sender.includes("Queued")) senderColor = "#c084fc";

  div.innerHTML = `<span style="color:rgba(255,255,255,0.3);">[${time}]</span> <span style="color:${senderColor}; font-weight:700;">${sender}:</span> <span>${escapeHtml(text)}</span>`;
  term.appendChild(div);
  term.scrollTop = term.scrollHeight;
}

function clearLogs() {
  rawLogLines = [];
  rxCount = 0;
  txCount = 0;
  updateCounterDisplay();
  document.getElementById("terminal").innerHTML = '<div style="color:rgba(255,255,255,0.4); font-style:italic;">Logs cleared. Ready...</div>';
}

function escapeHtml(str) {
  return String(str).replace(/&/g, "&amp;").replace(/</g, "&lt;").replace(/>/g, "&gt;");
}

function exportTerminalLogs() {
  const header = `ESP32 SERVO & MOTOR DIAGNOSTIC LOG\nExported: ${new Date().toISOString()}\nBackend: ${bleBackend || "None"}\nRX: ${rxCount} | TX: ${txCount}\n\n`;
  const fullText = header + rawLogLines.join("\n");
  const filename = `esp32-log-${new Date().toISOString().replace(/[:.]/g, "-")}.txt`;

  if (navigator.share && navigator.canShare) {
    try {
      const file = new File([fullText], filename, { type: "text/plain" });
      if (navigator.canShare({ files: [file] })) {
        navigator.share({ files: [file], title: "Diagnostic Log" }).catch(() => {});
        return;
      }
    } catch (e) {}
  }

  const blob = new Blob([fullText], { type: "text/plain;charset=utf-8" });
  const url = URL.createObjectURL(blob);
  const a = document.createElement("a");
  a.href = url;
  a.download = filename;
  document.body.appendChild(a);
  a.click();
  document.body.removeChild(a);
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}


