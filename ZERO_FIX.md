# Zero firmware fix (ESP-NOW watch link)

Changed: main/espnow_servo.c, main/motor.c, main/motor.h, info.txt

* NEW: MOTOR packets (type 4) from the watch drive the first configured DC motor (mtr_add). Speed 0..100, FWD/REV flags.
  Failsafe: stops if no MOTOR packet for 600 ms (only a motor the watch started). 120 ms pause when reversing.
  No DC motor configured = packet ignored.
* STATUS now reports the real Wi-Fi channel (was hard-coded 1); the fixed watch follows it.
* Default control target = first configured servo slot, not a hard-coded GPIO 4 lookup.
* Radio: power save off + 20 MHz on the SoftAP so ESP-NOW is heard while BLE is active.
* Init no longer aborts if the default event loop already exists.
* Boot log prints the SoftAP MAC (use it, or the base MAC, as servo_mac= on the watch).
* motor.c/h: added motor_first_active().
