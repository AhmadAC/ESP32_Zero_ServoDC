let lastBtnStates = {};
let currentJoystickState = "none";

const DEFAULT_GAMEPAD_ACTIONS = {
  1: "0",
  2: "45",
  3: "90",
  4: "135",
  5: "nudge -10",
  6: "nudge +10",
  7: "nudge -2",
  8: "nudge +2",
  9: "0",
  10: "90",
  11: "autoretract toggle",
  12: "status",
  13: "srv_cal_save",
  14: "srv_side L 90",
  15: "srv_side R 90",
  16: "90"
};

let gamepadActionMap = Object.assign({}, DEFAULT_GAMEPAD_ACTIONS);

function initSwitchButtonMap() {
  try {
    const stored = localStorage.getItem("esp32_gamepad_btn_map");
    if (stored) gamepadActionMap = Object.assign(gamepadActionMap, JSON.parse(stored));
  } catch (e) {}
}

function handleGamepadButtonPress(btnIdx) {
  const cmd = gamepadActionMap[btnIdx + 1] || DEFAULT_GAMEPAD_ACTIONS[btnIdx + 1] || "status";
  appendLog("Gamepad", `Pressed Button ${btnIdx + 1} -> '${cmd}'`);
  sendCommand(cmd);
}

function pollGamepadThrottled() {
  setTimeout(pollGamepadThrottled, 25);
  const gamepads = navigator.getGamepads ? navigator.getGamepads() : [];
  let gp = null;
  for (let i = 0; i < gamepads.length; i++) {
    if (gamepads[i]) { gp = gamepads[i]; break; }
  }
  if (!gp) return;

  gp.buttons.forEach((btn, idx) => {
    const isPressed = btn.pressed;
    if (isPressed && !lastBtnStates[idx]) {
      handleGamepadButtonPress(idx);
    }
    lastBtnStates[idx] = isPressed;
  });

  if (gp.axes.length >= 2) {
    const x = gp.axes[0] || 0;
    const y = gp.axes[1] || 0;
    const deadzone = 0.25;

    if (x > deadzone) {
      if (currentJoystickState !== "right") {
        currentJoystickState = "right";
        sendCommand("nudge +5");
      }
    } else if (x < -deadzone) {
      if (currentJoystickState !== "left") {
        currentJoystickState = "left";
        sendCommand("nudge -5");
      }
    } else if (y < -deadzone) {
      if (currentJoystickState !== "up") {
        currentJoystickState = "up";
        sendCommand("135");
      }
    } else if (y > deadzone) {
      if (currentJoystickState !== "down") {
        currentJoystickState = "down";
        sendCommand("0");
      }
    } else if (currentJoystickState !== "none") {
      currentJoystickState = "none";
      if (typeof autoRetractState !== "undefined" && autoRetractState) {
        sendCommand("0");
      }
    }
  }
}

window.addEventListener("gamepadconnected", (e) => {
  appendLog("Gamepad", `Connected: ${e.gamepad.id}`);
  showToast("Gamepad Connected", "success");
});

window.addEventListener("gamepaddisconnected", () => {
  appendLog("Gamepad", "Disconnected.");
  showToast("Gamepad Disconnected", "warn");
});