# ESP32 over-the-air update from Beacon

An ESP32 that downloads firmware uploaded in Beacon and installs it on itself over Wi-Fi.

Every 30 seconds the board asks beacon-api for the latest firmware of one type (`beta` by default).
When a newer version meant for this board appears, it:

1. downloads the `.bin` into the spare app slot;
2. checks the size and CRC32 against Beacon's record, and discards the download if either differs;
3. switches slots and restarts into the new version;
4. keeps the new version only once it reaches the network. If it hasn't within 2 minutes, it restarts, the bootloader
   goes back to the previous version, and that version is not installed again.

Tested on an ESP32-C3 (4 MB flash) with the Arduino ESP32 core 3.3.

## Files

| File | What it is |
| --- | --- |
| `esp32_beacon_ota.ino` | The sketch. The update logic is `checkForUpdate()`. |
| `config.example.h` | Default server address, org token, firmware type and version prefix. Copy it to `config.h` (ignored by git) for your own values. |

## beacon-api routes used

| Request | Used for | Returns |
| --- | --- | --- |
| `GET /firmware/latest?firmware_type=beta` | Finding the newest version (no token) | The firmware record. The board reads `firmware_version`, `firmware_bin_size` and `crc32`. |
| `GET /firmware/download?org_token=…&file_type=bin&firmware_version=…` | Downloading it | The file (`200`, with `content-length`). A wrong token gets `403`, an unknown version `404`. `Range` requests are also supported (`206`). |
| `POST /firmware/upload` | Publishing a version (what Beacon's Upload Firmware dialog sends) | The new record, with `crc32` and `firmware_bin_size` worked out by the server |

## Try it

You need an ESP32 board, [arduino-cli](https://arduino.github.io/arduino-cli/) with the `esp32:esp32` core,
and a beacon-api the board can reach over plain HTTP: for example one running on your computer with
`--host 0.0.0.0`. Use the default partition scheme or another with two app slots.

**1. Settings.** Copy `config.example.h` to `config.h`. Set `DEFAULT_API_BASE` to the address the board
can reach and `DEFAULT_ORG_TOKEN` to the token beacon-api expects (its `ORG_TOKEN`). Both can also be
changed later over serial.

**2. Build two versions.** The version number is a build setting (`OTA_N`). These commands use the
ESP32-C3 board name; for another board use its own (`arduino-cli board listall esp32`).
```bash
arduino-cli compile --fqbn esp32:esp32:esp32c3:CDCOnBoot=cdc --output-dir build/v1 .
arduino-cli compile --fqbn esp32:esp32:esp32c3:CDCOnBoot=cdc --build-property "compiler.cpp.extra_flags=-DOTA_N=2" --output-dir build/v2 .
```

**3. Flash version 1 over USB** (find the port with `arduino-cli board list`):
```bash
arduino-cli upload -p /dev/cu.usbmodem3101 --fqbn esp32:esp32:esp32c3:CDCOnBoot=cdc --input-dir build/v1
```

**4. Give the board Wi-Fi.** Open the serial monitor and type two lines. The password stays on the
board and is never part of the firmware.
```bash
arduino-cli monitor -p /dev/cu.usbmodem3101 -c baudrate=115200
```
```
ssid <network name>
pass <password>
```
Other commands: `status`, `check` (check now), `server <url>`, `token <token>`, `forget`.

**5. Publish version 2 in Beacon.** Firmware Management → Upload Firmware → Binary File Upload.
Version `esp32-ota-sample-2`, file `build/v2/esp32_beacon_ota.ino.bin`. It is stored as `beta`.
Or with curl:
```bash
curl -X POST http://<beacon-api>/firmware/upload -F firmware_version=esp32-ota-sample-2 -F firmware_type=beta -F "firmware_file=@build/v2/esp32_beacon_ota.ino.bin"
```
The version typed in Beacon must match the one built into the file (`VERSION_PREFIX` + `OTA_N`):
the board compares the two, and a mismatch makes it download again on every check.

**6. Watch it update** in the serial monitor:
```
[ota] up to date (esp32-ota-sample-1)
[ota] esp32-ota-sample-1 -> esp32-ota-sample-2 available (1105024 bytes, crc32 06b1a4fe), downloading
[ota] 20%  ...  [ota] 100%
[ota] 1105024 bytes, crc32 06b1a4fe matches. Installed esp32-ota-sample-2, restarting
==============================================
 Beacon OTA sample, firmware esp32-ota-sample-2
 Version 2: downloaded from Beacon and installed over Wi-Fi
==============================================
[status] firmware esp32-ota-sample-2 in app1 | ...
[boot] new firmware: it is kept once it reaches the network
[wifi] connected, ip 192.168.1.84
[boot] new firmware reached the network: kept, no rollback
[ota] up to date (esp32-ota-sample-2)
```
The sizes, checksums and addresses above are examples; yours will differ.

## See the rollback

Build a version that never connects, and publish it as version 3:
```bash
arduino-cli compile --fqbn esp32:esp32:esp32c3:CDCOnBoot=cdc --build-property "compiler.cpp.extra_flags=-DOTA_N=3 -DOTA_SIMULATE_BROKEN" --output-dir build/v3 .
```
The board installs it like any other. Version 3 never reaches the network, so after 2 minutes it restarts,
the bootloader starts version 2 again, and version 2 refuses to install version 3 a second time:
```
[ota] esp32-ota-sample-2 -> esp32-ota-sample-3 available (...), downloading
...
 Built to fail: it never connects, so the board should roll back
[boot] new firmware: it is kept once it reaches the network
[wifi] this build simulates broken firmware: not connecting
[boot] new firmware did not reach the network in time: restarting into the previous version
...
 Beacon OTA sample, firmware esp32-ota-sample-2
[boot] esp32-ota-sample-3 did not reach the network and was rolled back; it won't be installed again
[ota] latest esp32-ota-sample-3 was rolled back here; staying on esp32-ota-sample-2 until a newer version is published
```
Publishing a version 4 is installed as usual.

How it works: the sketch defines `extern "C" bool verifyRollbackLater()` returning `true`, so the ESP32 core
leaves new firmware on trial instead of marking it good at start. `connectWifi()` marks it good
(`esp_ota_mark_app_valid_cancel_rollback()`) once it is online. The hook needs C linkage: the core calls it from
C, and a plain C++ definition is silently ignored. Settings keep the version being tried (`trying`) and one that
was rolled back (`skip`).

## Limits of this sample

- **Plain HTTP only.** For HTTPS, give `HTTPClient` a `WiFiClientSecure` with the server's CA certificate.
- **Shared token in the URL.** One org token for every device, sent in the query string, so it appears
  in server access logs.
- **Follows the latest version of a type**, not a version chosen for each device. The `VERSION_PREFIX`
  check keeps it from installing other devices' firmware that shares the type.
- **Doesn't report back.** Beacon is not told what the board installed.
- **Direct access only.** The AirQo platform gateway currently refuses requests without a platform
  token, so the board must reach beacon-api directly.
