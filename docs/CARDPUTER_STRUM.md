# Cardputer-Adv motion strumming

The Cardputer-Adv polls its onboard BMI270 gyro every 10 ms and sends `airguitar.strum` over UDP to the ESP-Mosaico on port `7400`. It uses the camera pod's version 1 payload (`v`, `seq`, `t_atom`, `dur`). The Mosaico captures the selected fret and strings and publishes `airguitar.play` for the synth. Deploy `airguitar-neck` and `airguitar-synth` before testing. [Cluster setup](../README.md#cluster-bring-up--deploy)

## Configure and flash

Use an M5Stack Cardputer-Adv, a USB data cable, and PlatformIO. The firmware uses the Adv's internal IMU bus and runs directly on the board. Flashing it replaces the Cardputer's current app.

1. In the repo root, copy the firmware settings file.

   ```sh
   cp -n firmware/cardputer-adv/include/config.example.h firmware/cardputer-adv/include/config.local.h
   ```

2. Set `kWifiSsid` and `kWifiPassword` in the local copy. Set `kMosaicoIp` to the Mosaico's reachable IPv4 address on that network. With the Mosaico's `Kube32-Cluster` access point, use `192.168.4.1` and read its password with `K32_CMD:APPASS` on the Mosaico serial console. The local settings file is Git-ignored. [kube32 device setup](https://arterialist.github.io/kube32/quickstart/#2-provision-over-the-serial-console)
3. Build, upload and open the USB serial monitor. If the upload fails to connect, turn the board off and hold G0 while plugging in the USB cable. [M5Stack download mode](https://docs.m5stack.com/en/core/Cardputer-Adv#download-mode)

   ```sh
   pio run -d firmware/cardputer-adv
   pio run -d firmware/cardputer-adv -t upload
   pio device monitor -d firmware/cardputer-adv
   ```

## Switch to the Cardputer

1. If the camera pod is running, disable its automatic strums. Use this request with the USB gateway from the cluster setup.

   ```sh
   curl -fsS -X POST 'http://127.0.0.1:17000/config?auto_cam=0' \
     -H 'X-Kube32-Pod: default/airguitar-cam-strum'
   ```

2. Calibrate the fretboard on the Mosaico. Once the Cardputer says it has joined Wi-Fi, hold it still briefly with the screen facing you. For a downstroke, rotate your wrist in the plane of the screen so the Cardputer's left edge moves down. Bring it back up for the next stroke. [Cardputer-Adv IMU axes](https://docs.m5stack.com/en/core/Cardputer-Adv#imu-triaxial-direction-schematic-diagram)
3. Play two strums on each of two chords. Check for four audible attacks and four player entries in synth history. Pausing, repositioning slowly, and the upstroke should be silent.

   ```sh
   curl -fsS 'http://127.0.0.1:17001/history?source=player' \
     -H 'X-Kube32-Pod: default/airguitar-synth'
   ```

Power off the Cardputer and send the same config request with `auto_cam=1` to return to camera strumming. To compare latency, record the hand and speaker together at the same tempo with each input and measure from the stroke to the audible attack.

## Tune the grip

The detector defaults to positive Z and 200 degrees per second. It fires on two consecutive fast readings. It rearms after at least 90 ms and four consecutive readings within 45 degrees per second of rest. For a different grip, enable `kLogGyro` and use the serial monitor to find the axis and sign that peak on the intended downstroke. Adjust `kGyroAxis`, `kDownstrokeSign`, or `kTriggerDps` in the local settings file and upload again. Turn the sensor log off before timing a session.

Run `make test-cardputer-strum` from the repo root to check the motion state machine and the exact kube32 packet without hardware.
