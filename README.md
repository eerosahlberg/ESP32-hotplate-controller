# Hotplate Reflow Controller

Firmware for an ESP32-C3 hotplate reflow oven controller. It reads a K-type
thermocouple through a MAX6675, drives a solid-state relay (SSR) with a PID
loop following a configurable reflow profile, and serves a web UI with a live
temperature chart and profile editor.

## Hardware

```mermaid
flowchart LR
    MAINS[AC mains] --> SSR[Solid-state relay]
    MAINS --> PSU[Mains PSU 5V / 3.3V]
    PSU --> MCU

    SSR --> ELEM[Hotplate heating element]
    ELEM --> TC[K-type thermocouple]
    TC --> AMP[MAX6675 amplifier]

    AMP -- "SO / SCK / CS (GPIO4/5/3)" --> MCU[ESP32-C3]
    MCU -- "SSR control, time-proportioned (GPIO10)" --> SSR
    MCU -- "USB serial + WiFi / OTA" --> PC[PC / browser UI]
```

Signal path: the ESP32-C3 reads the hotplate temperature through the MAX6675,
runs the PID loop, and switches the SSR (and therefore the element) with a
time-proportioned output. Power for the logic comes from an isolated mains PSU,
so keep the low-voltage side physically separated from the switched mains.

| Function            | ESP32-C3 pin | Notes                          |
| ------------------- | ------------ | ------------------------------ |
| MAX6675 SO / MISO   | GPIO4        | Data out                       |
| MAX6675 SCK / CLK   | GPIO5        | Clock                          |
| MAX6675 CS          | GPIO3        | Chip select                    |
| SSR control         | GPIO10       | Active HIGH, time-proportioned |

- MCU board: `esp32-c3-devkitm-1`
- Sensor: MAX6675 thermocouple amplifier (K-type)
- Actuator: solid-state relay switching the hotplate element

## Features

- MAX6675 temperature sampling every 250 ms.
- PID control (`br3ttb/PID`) with gain scheduling: Kp/Ki/Kd are linearly
  interpolated between 25 °C and 250 °C setpoints.
- Time-proportioned SSR output using a 250 ms window.
- Default reflow profile (preheat, soak, reflow, cooldown) plus live curve
  editing from the browser.
- Live chart (uPlot) with target profile, measured temperature, and the
  draft curve being edited.
- CSV export of the run history.
- Over-the-air firmware updates via ElegantOTA at `/update`.
- On-board file system (LittleFS) serving the web assets.

## Repository layout

```
.
├── src/main.cpp            # Firmware (single translation unit)
├── include/secrets.h       # WiFi credentials (git-ignored, create locally)
├── include/secrets.example.h
├── data/index.html         # Web UI, flashed to LittleFS
├── data/uPlot.iife.min.js  # Vendored chart library (~50 KB)
├── data/uPlot.min.css      # Vendored chart stylesheet
├── partitions.csv          # Flash partition table
└── platformio.ini          # PlatformIO build configuration
```

## Configuration

### WiFi credentials

`include/secrets.h` is git-ignored. Create it from the example:

```cpp
// include/secrets.h
const char* ssid = "YOUR_WIFI_SSID";
const char* password = "YOUR_WIFI_PASSWORD";
```

### PID gains

Gain scheduling constants live near the top of `src/main.cpp`:

- `Temp_L` / `Temp_H`: interpolation range (25–250 °C).
- `Kp_L, Ki_L, Kd_L`: gains at the low end.
- `Kp_H, Ki_H, Kd_H`: gains at the high end.
- `WindowSize`: SSR time-proportioning window in ms.

### Reflow profile

The default profile is the `profile` vector in `src/main.cpp`. It can also be
replaced at runtime from the web UI (see `POST /setcurve`). Profile points are
`{time_ms, temp_c}` pairs.

## Build and flash

Requires [PlatformIO](https://platformio.org/).

```bash
# Build firmware
pio run

# Build the LittleFS image (web assets) and upload it
pio run -t buildfs
pio run -t uploadfs

# Flash firmware
pio run -t upload

# Serial monitor
pio run -t monitor
```

> The chart library is vendored in `data/` and served from the device, so the
> UI works fully offline. `pio run -t buildfs` packs the current `data/` folder
> into the LittleFS image.

### Manual flashing (esptool)

To flash a prebuilt image directly (for example from a separate environment or
when the PlatformIO upload step is not used), write the binaries with the
offsets defined in `partitions.csv`:

```bash
esptool.py --chip esp32c3 --port /dev/ttyUSB0 --baud 460800 \
  --before default-reset --after hard-reset write-flash -z \
  0x0000   bootloader.bin \
  0x8000   partitions.bin \
  0x10000  firmware.bin \
  0x350000 littlefs.bin
```

> Use `bootloader.bin`, `partitions.bin`, and `firmware.bin` from
> `.pio/build/esp32-c3-devkitm-1/`, and the `littlefs.bin` produced by
> `pio run -t buildfs`. The `0x350000` offset must match the `storage` offset
> in `partitions.csv`; if the partition table changes, recalculate it from the
> `pio run -t uploadfs` log.

## HTTP API

| Method | Path        | Description                                              |
| ------ | ----------- | -------------------------------------------------------- |
| GET    | `/`         | Web UI (`data/index.html`)                               |
| GET    | `/uPlot.iife.min.js` | Vendored chart library                          |
| GET    | `/uPlot.min.css`     | Vendored chart stylesheet                       |
| GET    | `/data`     | Live state as JSON (see below)                           |
| GET    | `/start`    | Start a reflow run (clears history, resets timer)        |
| GET    | `/stop`     | Stop the run and force SSR output to 0                   |
| POST   | `/setcurve` | Replace the profile with a JSON array of `[time, temp]`  |
| GET    | `/update`   | ElegantOTA firmware update page                          |

`GET /data` response:

```json
{
  "temp": 24.5,
  "setpoint": 25.0,
  "output": 0.0,
  "running": false,
  "kp": 15.0,
  "ki": 2.0,
  "kd": 40.0,
  "profile": [[0, 25], [40000, 115]],
  "history": [[0, 24.5], [1000, 26.1]]
}
```

- `history` contains at most the last 300 samples in the response; the device
  keeps up to 3600 samples (about 1 h at 1 sample/s).
- `setcurve` expects a JSON array of two-element arrays, e.g.
  `[[0,25],[40000,115],[160000,200]]`, with at least two points.

## Flash layout

Defined in `partitions.csv` (4 MB flash):

| Partition | Type | SubType | Size    | Offset   |
| --------- | ---- | ------- | ------- | -------- |
| nvs       | data | nvs     | 0x5000  | 0x9000   |
| otadata   | data | ota     | 0x2000  | 0xE000   |
| app0      | app  | ota_0   | 0x1A0000| 0x10000  |
| app1      | app  | ota_1   | 0x1A0000| 0x1B0000 |
| storage   | data | spiffs  | 0x40000 | 0x350000 |

> The `storage` subtype is intentionally `spiffs`: the Arduino-ESP32
> `LittleFS.begin()` locates the partition by the SPIFFS subtype.

## Dependencies

Firmware libraries, managed by PlatformIO (`platformio.ini`):

- `robtillaart/MAX6675`
- `bblanchon/ArduinoJson`
- `ESP32Async/ESPAsyncWebServer` + `ESP32Async/AsyncTCP`
- `br3ttb/PID`
- `ayushsharma82/ElegantOTA`

Web asset, vendored in `data/`:

- uPlot (`uPlot.iife.min.js`, `uPlot.min.css`) — served from the device; no CDN
  at runtime

## Safety notes

- The SSR remains off until a run is started and while a run is stopped.
- This firmware controls a mains-powered heating element. Use appropriate
  fusing, isolation, and a thermal cutoff. Never leave it running unattended.

## Security

The web endpoints and the OTA update page have no authentication and are
intended for a trusted LAN only. Do not expose the device to the internet.
