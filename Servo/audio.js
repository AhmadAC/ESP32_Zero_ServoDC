let currentVolumeNum = 80;
let lastNonZeroVolume = 80;
let pendingVol = null;
let volThrottleTimer = null;

function initAudioStorage() {
  try {
    const storedVol = localStorage.getItem("esp32_speaker_vol");
    if (storedVol !== null) {
      const parsed = parseInt(storedVol, 10);
      if (!isNaN(parsed) && parsed >= 0 && parsed <= 100) {
        currentVolumeNum = parsed;
        if (parsed > 0) lastNonZeroVolume = parsed;
      }
    }
  } catch (e) {}
  updateVolDisplay(currentVolumeNum);
}

function updateVolDisplay(val) {
  let num = parseInt(val, 10);
  if (isNaN(num)) num = 80;
  if (num < 0) num = 0;
  if (num > 100) num = 100;

  currentVolumeNum = num;
  if (num > 0) lastNonZeroVolume = num;

  try {
    localStorage.setItem("esp32_speaker_vol", String(num));
  } catch (e) {}

  const lbl = document.getElementById("vol-val");
  const sl = document.getElementById("vol-slider");
  if (lbl) lbl.innerText = num === 0 ? "Vol: Muted (0%)" : `Vol: ${num}%`;
  if (sl && document.activeElement !== sl) sl.value = num;

  updateMuteButtonUI(num === 0);
}

function updateMuteButtonUI(isMuted) {
  const btn = document.getElementById("vol-mute-btn");
  const txt = document.getElementById("vol-mute-text");
  const icon = document.getElementById("vol-mute-icon");
  if (!btn) return;

  if (isMuted) {
    btn.style.background = "#ef4444";
    btn.style.borderColor = "#f87171";
    if (txt) txt.innerText = "Unmute";
    if (icon) {
      icon.innerHTML = '<polygon points="11 5 6 9 2 9 2 15 6 15 11 19 11 5"></polygon><line x1="23" y1="9" x2="17" y2="15"></line><line x1="17" y1="9" x2="23" y2="15"></line>';
    }
  } else {
    btn.style.background = "#1e293b";
    btn.style.borderColor = "rgba(255, 255, 255, 0.15)";
    if (txt) txt.innerText = "Mute";
    if (icon) {
      icon.innerHTML = '<polygon points="11 5 6 9 2 9 2 15 6 15 11 19 11 5"></polygon><path d="M15.54 8.46a5 5 0 0 1 0 7.07"></path><path d="M19.07 4.93a10 10 0 0 1 0 14.14"></path>';
    }
  }
}

function onVolSliderMove(val) {
  let num = parseInt(val, 10);
  if (isNaN(num)) num = 80;
  if (num < 0) num = 0;
  if (num > 100) num = 100;

  currentVolumeNum = num;
  if (num > 0) lastNonZeroVolume = num;

  try {
    localStorage.setItem("esp32_speaker_vol", String(num));
  } catch (e) {}

  const lbl = document.getElementById("vol-val");
  if (lbl) lbl.innerText = num === 0 ? "Vol: Muted (0%)" : `Vol: ${num}%`;
  updateMuteButtonUI(num === 0);

  pendingVol = num;

  if (!volThrottleTimer) {
    volThrottleTimer = setTimeout(() => {
      volThrottleTimer = null;
      if (pendingVol !== null) {
        sendCommand(`vol ${pendingVol}`);
        pendingVol = null;
      }
    }, 50);
  }
}

function adjustVolumeStep(delta) {
  let nextVol = currentVolumeNum + delta;
  if (nextVol < 0) nextVol = 0;
  if (nextVol > 100) nextVol = 100;
  updateVolDisplay(nextVol);
  sendCommand(`vol ${nextVol}`);
}

function toggleMute() {
  if (currentVolumeNum > 0) {
    lastNonZeroVolume = currentVolumeNum;
    updateVolDisplay(0);
    sendCommand("vol 0");
    appendLog("Audio", "Speaker muted (vol 0)");
  } else {
    const restoreVol = lastNonZeroVolume > 0 ? lastNonZeroVolume : 80;
    updateVolDisplay(restoreVol);
    sendCommand(`vol ${restoreVol}`);
    appendLog("Audio", `Speaker unmuted (vol ${restoreVol})`);
  }
}

function triggerBark() {
  sendCommand("bark");
  appendLog("Audio", "Triggered: bark");
}

function triggerBeep() {
  sendCommand("beep");
  appendLog("Audio", "Triggered: beep");
}