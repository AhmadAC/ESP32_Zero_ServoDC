# ESP32-S3 servo + PS2 joystick mouse - update

Only changed or new files are in this zip. Copy them over your project.

    webapp/     -> your web app folder (the one with Index.html)
        Index.html, ble.js, servos.js, hardware.js, style.css   (changed)
        pins.js                                                   (NEW - add it next to Index.html)
        app.js, gamepad.js, audio.js, telemetry.js, weblauncher-app.json are unchanged
    firmware/   -> root of the GitHub repo AhmadAC/ESP32_Servotest
        main/*.c *.h, main/idf_component.yml                      (NEW)
        main/main.cpp, main/CMakeLists.txt, sdkconfig.defaults,
        .gitignore, .github/workflows/build.yml                   (changed)

## Firmware build
* Now targets **ESP-IDF 5.3** (CI image changed to `espressif/idf:release-v5.3`).
* If you build locally: delete any old `sdkconfig` and `build/`, then `idf.py set-target esp32s3 && idf.py build`.
  The USB component (`esp_tinyusb`) is downloaded automatically on the first build.
* The old Wi-Fi/HTTP page was removed; configuration is now done over Bluetooth by the web app.
* Boards with two USB-C ports (YD-ESP32-S3): **"USB" port = the mouse to your PC**, **"COM" port = serial console/logs/flashing**.
  To re-flash if the USB port is busy: hold BOOT, tap RESET.

## Using it
1. Power the joystick module from **3V3** (not 5V) and GND. Open the web app, connect, press **GPIO Map**.
2. **+ Add Servo** / **+ Add PS2 Joystick**. Only safe pins are offered; blocked pins (strapping 0/3/45/46,
   USB 19/20, flash/PSRAM 26-37, console 43/44) are listed with the reason and can never be chosen.
   Pins already used are greyed out. Unmap/Remove on the map frees a pin.
3. Joystick dialog: map VRX, VRY, SW, K1-K4; invert X / Y / swap axes; dead zone; speed; which output
   (Bluetooth / USB / both); and what each button does (left/right/middle click, scroll, precision/turbo,
   or run any ESP command such as `nudge +10`). SW defaults to **left click**. A stick axis can also drive a servo.
4. Mouse over Bluetooth: pair "ESP32S3-Servo" (or your own name) in your PC's Bluetooth settings as a mouse.
   Mouse over USB: plug the cable into the native "USB" port. The web app can stay connected from a phone at the same time.
5. **Rename** (next to the device name) changes the Bluetooth name immediately and saves it. If a PC still shows the old
   name, remove the device there and pair again; "Forget all stored Bluetooth pairings" resets the ESP's side.

## Notes
* Everything is saved to flash ~1 s after a change. No joystick is configured until you add one (a floating, unconnected
  analog pin would make the cursor drift).
* Master angle / nudge / auto-retract only move 180° servos; 360° servos are only moved by their own slider (90 = stop).
* The ESP32 validates every pin itself; the web app shows its error and re-syncs if something is rejected.
* Verified here: firmware syntax-checked against the real ESP-IDF 5.3 / NimBLE / TinyUSB headers (no warnings), web app
  tested in a headless browser against a simulated ESP32. Not tested on real hardware - please report anything odd.
