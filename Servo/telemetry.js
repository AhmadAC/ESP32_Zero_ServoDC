let telemetryIntervalTimer = null;
let lastTelemetryHeartbeatMs = 0;

function initSensorStorage() {
  // Retained for backward compatibility with existing storage keys
  try {
    const storedRetract = localStorage.getItem("esp32_autoretract_state");
    if (storedRetract !== null && typeof setAutoRetractUI === "function") {
      setAutoRetractUI(storedRetract === "true");
    }
  } catch (e) {}
}

function startActivePolling() {
  stopTelemetryTimers();
  telemetryIntervalTimer = setInterval(async () => {
    if (!isConnected) return;
    lastTelemetryHeartbeatMs = Date.now();
    await sendCommand("status");
  }, 2000);
}

function stopTelemetryTimers() {
  if (telemetryIntervalTimer) {
    clearInterval(telemetryIntervalTimer);
    telemetryIntervalTimer = null;
  }
}