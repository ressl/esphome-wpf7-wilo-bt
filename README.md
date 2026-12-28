# Stiebel Eltron WPF 7 and Wilo Stratos PICO with ESPHome
![C](https://img.shields.io/badge/C-A8B9CC)

![Illustration of the indoor heat pump, circulation pump, ESP32-S3 board and Home Assistant dashboard](docs/images/heating-system.webp)

One **ESP32-S3** connects a **Stiebel Eltron WPF 7** ground-source heat pump and a **Wilo Stratos PICO** circulator to **Home Assistant**. It talks to the WPM i controller over Elster CAN and to the Wilo-Smart Connect module BT over Bluetooth LE.

ESPHome combines the heat pump’s supply and return temperatures with the Wilo’s measured flow to estimate heat output without a separate flow meter. With an electricity meter, it also calculates the live coefficient of performance (COP).

[Hardware and connections](#hardware) · [Quick start](#quick-start) · [Dashboard preview](#dashboard-variants) · [Flow warning](#flow-warning)

[Agent guide](https://github.com/ressl/esphome-wpf7-wilo-bt/blob/main/AGENTS.md) · [Documentation index](https://ressl.github.io/esphome-wpf7-wilo-bt/llms.txt)

**Unversioned** · [Changelog](CHANGELOG.md) · [Checks](https://github.com/ressl/esphome-wpf7-wilo-bt/actions/workflows/project.yml)

**Choose your starting point.** For a new build, check the controller, pump
module and board against the hardware list first. If the sensors already
report to Home Assistant, start with the [dashboard variants](#dashboard-variants).
Heat output and COP are estimates based on the available measurements.

---

## Trace a heat-output estimate

Follow the supply and return temperatures from the heat pump and the flow from the circulation pump in the [dashboard example](#dashboard-variants). Compare a period with steady flow to a period with no flow. Treat the result as an estimate.

## Key Features

### 1. Wilo-Smart Connect Module BT (`components/wilo_bt`)
- Custom ESPHome `BLEClientNode` component (`esp-idf`, PSRAM offload, gentle Wi-Fi/BLE coexistence that stops BLE scanning while connected).
- Implements the full **Wilo BLE credit-based transport**, session bootstrap, 4-digit display PIN authentication, and **RFC 7252 CoAP + CBOR** protocol documented in [docs/wilo/PROTOCOL_SPEC.md](docs/wilo/PROTOCOL_SPEC.md).
- **Live Telemetry:** Flow rate (`m³/h`), delivery head (`m`), medium temperature (`°C`, `0x03A2`), electrical power (`W`), resettable energy counter (`kWh`, `0x0A23`), motor speed (`RPM`), operating hours (`h`), setpoint (`m` & `%`), and control mode (`Δp-c`, `Δp-v`, `n-const`, `Dynamic Adapt`).
- **Real Fault & Warning Diagnostics:** Reads `0x0C8B` (`Failure.List`) + indexed `0x0C8C` detail lookups (`< 500` = Fault, `>= 500` = Warning) with German trouble-code descriptions ([docs/wilo/trouble_codes.json](docs/wilo/trouble_codes.json)).
- **Verified Pump Controls (`CoAP 0.03 PUT`):** Pump Run ON/OFF (`0x0669`), delivery head & percent setpoint (`0x0079`, clamped to pump limits `0x06F5`..`0x06F6`), control mode (`0x0001`), night setback (`0x025A`), pressure-independent valve (`0x0191`), air venting (`0x0605`), manual restart (`0x05C9`), and energy counter reset (`0x0A22`).
- Can also be used **standalone** without a heat pump — see [esphome/examples/wilo_stratos_pico_standalone.yaml](esphome/examples/wilo_stratos_pico_standalone.yaml).

### 2. Stiebel Eltron WPF 7 / WPM i CAN Bridge (`esphome/`)
- Based on [ha-stiebel-control](https://github.com/bullitt186/ha-stiebel-control) (LGPL-3.0) and upgraded to **ESP-IDF** with ComfortSoft-verified WPM i register decoding ([docs/wpf7/WPM_I_REGISTERS.md](docs/wpf7/WPM_I_REGISTERS.md)):
  - **`0x0a20` (`SAMMEL_RELAISSTATUS`) Relay Bitmask:** Native binary sensors for Compressor (`0x000C`, Bits 2 & 3), Brine Pump (`0x0100`, Bit 8, polled every 10 seconds), Buffer Pump (`0x0040`), Heating Circuit Pump (`0x0020`), Backup Heater DHC1 (`0x0001`), and DHC2 (`0x0002`), plus human-readable status text.
  - **`0x0268` (`MASCHINENDRUCK`) R410A Refrigeration Diagnostics:** High-pressure gauge sensor (`bar`), NIST-fitted R410A condensing temperature (`°C`, max error `0.015 °C`), condenser approach (`T_kond − T_VL`), and hot-gas superheat (`T_HG − T_kond`).
  - **Runtime & Heating Parameters:** Compressor runtime (`0x01c4`), DHC1/DHC2 runtimes (`0x0259`/`0x025a`), remaining anti-short-cycle standstill timer (`0x01cc`), heating curve slope (`0x010e`), flow setpoint (`0x0004`), summer mode flag (`0xfdb4`, `et_little_bool`), and WPM i error decoder (`0x0001`).
  - **Control & Diagnostics:** Native API operating mode select, room setpoints, SG Ready setpoint boost, daily WPM i clock sync with readback, read-only CAN scanner, and passive CAN bus monitor.

### 3. Live WPF 7 ↔ Wilo Coupling & Home Assistant Automation (`homeassistant/`)
- **Live thermal power and COP** use fresh Wilo flow including `0 m³/h`. If flow is unavailable, the heat estimate and derived COP use the labelled `0.90 m³/h` fallback. The minimum-flow guard always requires a measurement. `thermal_power_live` reports zero at idle, and is unavailable when the compressor state or a required temperature is unknown. Missing electrical power suppresses COP while a confirmed compressor run still allows thermal power estimation.
- **Home Assistant Packages ([homeassistant/packages/](https://github.com/ressl/esphome-wpf7-wilo-bt/tree/main/homeassistant/packages)):**
  - `heizung.yaml`: Utility meters for electricity, thermal energy (Riemann left integration), Wilo auxiliary energy, daily/monthly/year-to-date performance factors (**AZ / JAZ**), rolling 7/30-day balances, compressor runtime and start counters.
  - `wpf7_wilo_steuerung.yaml`:
    - **Minimum-flow protection** warns after 15 continuous seconds below `0.75 m³/h` during demand. When enabled, it requests a `0.5 m` increase up to `3.5 m` with fresh telemetry in pressure mode. A missing reading leaves an active warning in place. It clears at `0.78 m³/h` or confirmed idle.
    - **Standby setback** requests operating head when demand is observed. CAN polling, HA and BLE introduce latency, so a fixed lead time before compressor start cannot be guaranteed. The overrun timer starts when brine pump, compressor relay, burner, Shelly demand above 200 W and low-flow alarm are all clear. Unknown inputs prevent a reduction.
    - **Fault & Backup Heater Alerts:** Persistent notifications on active WPM i faults (`0x0001`) or DHC1/DHC2 backup heater activation.
  - `wpf7_raumfuehrung.yaml`: Slow PI room-temperature controller that shifts `RAUMSOLLTEMP_I` / `_NACHT` without needing physical FEK/FE7 hardware.
- **3-Tab Home Assistant Sections Dashboard ([homeassistant/dashboard/](https://github.com/ressl/esphome-wpf7-wilo-bt/tree/main/homeassistant/dashboard)):**
  - *Übersicht* shows demand, room target and measured temperature, power, CAN freshness, pump and SG Ready status. It flags pending resets, controller faults, mismatched setpoints and low flow. Separate charts show rooms, heating circuit, flow, efficiency, daily balances and the weekly heating curve.
  - *Wilo Pumpe* shows flow under load, direct BT controls, protection and standby controls, the 24-hour pump chart and BLE diagnostics.
  - *Diagnose & Wartung* contains operating mode, room control, SG Ready, reset status, the R410A circuit, WPM i relays and CAN/ESP32 diagnostics.

---

## Hardware

[![The ESP32-S3 connects to the WPM i over CAN, the Wilo over Bluetooth LE and Home Assistant over Wi-Fi. The optional Shelly meter feeds Home Assistant.](docs/images/connections.svg)](docs/images/connections.svg)

The ESP32-S3 reads measurements and sends settings over CAN and Bluetooth LE. If you use a Shelly Pro 3EM, Home Assistant forwards its power readings to ESPHome over the native API and tracks energy use in kWh.

| Component | Tested Model | Notes |
|---|---|---|
| MCU / CAN Board | Waveshare ESP32-S3-RS485-CAN (`esp32-s3-devkitc-1`, 16 MB Flash, Octal PSRAM) | CAN TX `GPIO15`, RX `GPIO16`, 20 kbps |
| Heat Pump | Stiebel Eltron WPF 7 (WPM i, Device ID `190-08`) | Connected via Elster CAN bus (`CAN H` / `CAN L` / `GND`) |
| Circulation Pump | Wilo Stratos PICO + Wilo-Smart Connect module BT (`4239241`) | BLE GATT (`0000xxxx-0000-1000-8000-0023f5000001`) |
| Power Meter (optional) | Shelly Pro 3EM | Imported from Home Assistant for COP / JAZ calculation |

---

## Repository Structure

```text
.
├── components/wilo_bt/                  # Standalone ESPHome external component (C++ / Python)
├── esphome/
│   ├── heatingpump.yaml                 # Combined WPF 7 CAN + Wilo BT ESPHome config
│   ├── secrets.yaml.example             # Template for local credentials, MAC & optional PIN
│   ├── heatpump-include/                # Modular YAML packages & C++ Elster/CAN headers
│   └── examples/
│       └── wilo_stratos_pico_standalone.yaml
├── homeassistant/
│   ├── packages/                        # Energy/JAZ, PI room control, Wilo protection & alarms
│   └── dashboard/                       # 3-tab Sections dashboard JSON + generator script
├── docs/
│   ├── images/                          # System illustration and editable SVG diagrams
│   ├── wilo/                            # Full Wilo BT protocol spec, 206 registers & trouble codes
│   └── wpf7/                            # Verified WPM i CAN register & relay documentation
├── tests/                               # Host-side C++17 & Python unit tests
└── tools/
    └── analyze_wilo_pklg.py             # Offline Apple PacketLogger (.pklg) Wilo BLE decoder
```

---

## Quick Start

### 1. Configure Secrets & Build ESPHome Firmware

```bash
cp esphome/secrets.yaml.example esphome/secrets.yaml
# Edit esphome/secrets.yaml with your Wi-Fi, API key, MQTT (optional), and Wilo BLE MAC address
```

Review board pins (`tx_pin`, `rx_pin`), timezone, and your Shelly power meter entity ID in [esphome/heatingpump.yaml](esphome/heatingpump.yaml). Then compile and flash:

```bash
cd esphome
esphome run heatingpump.yaml
```

> **Wilo Session PIN Authentication:** When the ESP32 connects to the Wilo-Smart Connect module BT, the pump displays a 4-digit PIN. Enter it in the **Wilo Session PIN** entity in Home Assistant and press **Wilo Authentifizieren** (or configure a fixed `pin: !secret wilo_pin` if your pump retains a pairing PIN).

### 2. Install Home Assistant Packages & Dashboard

Update the firmware, all three packages and dashboard together. Existing installations can have a mix of `stiebel_eltron_wpf_7_` and `utility_room_stiebel_eltron_wpf_7_` prefixes. Check the actual entity IDs in Home Assistant, especially these new binary sensors under the latter prefix.

| Suffix | Used for |
| --- | --- |
| `wp_relaisdaten_aktuell` | Relay data received in the last 35 seconds |
| `wp_brennerdaten_aktuell` | Burner data received in the last 150 seconds |
| `wp_storungsdaten_aktuell` | Fault data received in the last 150 seconds |
| `wp_reglerdaten_aktuell` | Fresh MANAGER mode and day/night setpoints that agree with the controls |
| `sg_ready_eingriff_aktiv` | A pending transition, active SG Ready override or saved baseline |

`heizung.yaml` provides `sensor.wpf7_shelly_leistung` for the compressor status, standby control and dashboard. It checks `last_reported` on every power change and every 10 seconds. A missing or nonnumeric reading or a report at least 90 seconds old makes power unknown. An installation without a power meter can still estimate heat using the relay state. It cannot confirm the all-clear for automatic standby reduction.

Daily, monthly and yearly performance factors require both utility meters to have reset at the start of the same calendar period. Annual totals show their actual start dates. `sensor.wpf7_bilanz` uses Recorder hourly changes for up to 30 consecutive complete local days ending yesterday. It stops at a missing hour or a missing baseline and divides total heat by total electricity. The 7-day and 30-day cards show progress until enough data is present. These cards require Recorder statistics for both annual meters. Old statistics are preserved.

The flow reserve compares the current reading with the 0.75 m³/h warning threshold only under load. The historical value averages the most recent uninterrupted set of completed five-minute intervals with positive heat output and measured flow within the last 12 hours. An operating setpoint at or above 3.5 m leaves no room for the automatic increase. The dashboard does not change the protection limit or pump setpoints.

The Wilo package also needs the existing `sensor.utility_room_stiebel_eltron_wpf_7_wilo_regelungsart_code`. It creates `sensor.wpf7_gesamtanforderung`, `sensor.wpf7_fehlertext` and `binary_sensor.wpf7_wilo_bereit`. Choose the operating and standby setpoints, overrun time and protection switches explicitly when setting up the packages.

1. Copy the files from [homeassistant/packages/](https://github.com/ressl/esphome-wpf7-wilo-bt/tree/main/homeassistant/packages) into your Home Assistant `/config/packages/` directory and enable packages in `configuration.yaml`:
   ```yaml
   homeassistant:
     packages: !include_dir_named packages
   ```
2. Adjust entity IDs in the packages to match your Home Assistant device prefix (e.g. Shelly power meter and living-room temperature sensor).
3. Import [homeassistant/dashboard/dashboard_heatingpump.json](homeassistant/dashboard/dashboard_heatingpump.json) (requires HACS cards `mushroom` and `apexcharts-card`), or regenerate/validate it via:
   ```bash
   python3 homeassistant/dashboard/build_dashboard.py
   # Existing multi-room installations only
   python3 homeassistant/dashboard/build_dashboard.py --extra-rooms sensor.kids_temperature sensor.craft_temperature -o /tmp/wpf7-multi.json
   # Optional live validation against your Home Assistant instance:
   HASS_URL="https://ha.example.local" HASS_TOKEN="..." python3 homeassistant/dashboard/build_dashboard.py --validate
   ```

---

## Dashboard variants

[![Illustrated Home Assistant overview with six status cards, a heating circuit chart and estimated COP](docs/images/dashboard.svg)](docs/images/dashboard.svg)

This compact example uses simulated readings. At 0.840 m³/h with a 6 K temperature difference, the estimated heat output is 5.86 kW. Dividing by 1.82 kW of electrical input gives a **COP of 3.22**.

| What to change | Dashboard location |
| --- | --- |
| Room temperature target | **Übersicht** → Raumführung |
| Pump head and control mode | **Wilo Pumpe** → Direktsteuerung (Wilo BT) |
| Standby head, overrun and flow protection | **Wilo Pumpe** → Automatik & WPF-7-Schutz |
| Operating mode, room control, reference room (multi-room only) and SG Ready | **Diagnose & Wartung** → Regelung & Sollwerte |

The default JSON targets the single-room package in this repository. `--extra-rooms` expects the existing multi-room controller with `input_select.wpf7_raumfuehrung_modus`, `sensor.wpf_7_fuhrungstemperatur` and its `anzahl_gueltig` attribute. The two sensor IDs must match the rooms used by that controller. Both variants generate the three WPF views only. On a shared dashboard, merge those views by path (`heizung`, `wilo`, `diagnose`) to preserve unrelated views.

The WPM i standstill register `0x01cc` counts down in seconds. The ESPHome sensor reports that raw value with a legacy `min` label. The overview and diagnostics format the raw seconds as minutes and seconds. Other consumers of the native sensor still see the old unit.

The room card always shows both WPM i readbacks. With the controller enabled, a mismatch lasting 20 seconds raises an indicator when the CAN data are current, the WPM i is in automatic mode and SG Ready is normal. This indicator issues no control commands.

## Readback and recovery

- **SG Ready** reads the current mode and day setpoint together before changing the controller. A request remains pending until both values match. The ESP-IDF bridge commits the baseline, pending operation and retry count in one NVS record (`wpf7_control/sg_v1`) before writing. On first upgrade it imports the restored globals. Invalid or incomplete records suspend SG Ready. The original baseline stays saved until a confirmed return to `2 - Normal`. After three write rounds the bridge continues reading and waits for an explicit retry. Emergency operation (`Notbetrieb`) cancels the request and preserves an existing baseline.
- **Room control and standby setback** retain an outstanding reset when switched off. The corresponding `input_boolean.wpf7_raumfuehrung_reset_pending` or `input_boolean.wpf7_wilo_reset_pending` clears on confirmed readback after at least 15 seconds or on re-enabling the controller. Recovery runs every minute. The room controller waits for automatic mode and no SG Ready intervention. A pending reduction in head waits for confirmed idle and overrun.
- **Wilo controls** display pump feedback. After a mode change, wait for fresh mode and limit maps before requesting a new setpoint. The bridge discards queued setpoints if their mode or limits no longer match when BLE credits arrive. Head in metres is enabled only for pressure modes 8, 9, 10, 16 and 17. Constant speed uses percent. Dynamic Adapt has no manual setpoint. Live readings expire after three polling periods (at least 15 seconds) and are cleared on disconnect.
- **CAN scans** publish a `scan_id` on both `heatingpump/scan/status` and every retained result. Only use hits matching the current status ID. An unavailable value deletes its topic. `stored` counts distinct replayable topics, and `not_stored` counts hits omitted when the 4096-entry replay cache is full.
- **PacketLogger** groups telemetry by BLE connection and separates reused handles. For multi-session captures, use `analysis.connections[i].latest_values`. `analysis.latest_values` remains available for a single session. The decoder reassembles split ATT notifications and Wilo segments separately. The latest successful read of each register takes precedence over late responses to earlier requests. Write acknowledgements appear in the command history. Malformed packets are listed separately.

### Flow warning

[![Under continuous demand, flow drops below 0.75 m³/h at 5 seconds. The warning starts at 20 seconds, stays on at 0.76 and clears at 0.78 m³/h.](docs/images/flow-guard.svg)](docs/images/flow-guard.svg)

The first low reading starts a 15-second timer. In this example, flow rises to 0.76 m³/h after the warning appears. That is above the trigger threshold but below the recovery threshold. The [firmware](esphome/heatpump-include/ha-stiebel-control/wpf7_logic.h) clears it at 0.78 m³/h or on confirmed idle. A missing measurement interrupts the timer but preserves an active warning.

## Integration checks

Use simulated states or a test instance before enabling the controls on a running system.

- With all demand sources idle, interrupt the overrun with a short burst above 200 W. A reduction requires the full overrun again. Repeat with unavailable power or relay data and check that no reduction is issued.
- Disable room control during SG Ready or with the bridge offline. Check that the pending flag survives until both day and night read back 21 °C in automatic mode. An initially disabled controller should leave manual settings alone.
- Drop the Wilo link during an active low-flow alarm. The flow should become unknown and the warning should stay open. A measured zero on reconnect must remain zero.
- Change one active WPM i fault code to another. After 30 seconds, the existing notification should contain the new code. An unavailable code should leave that notification open.

## Running Unit Tests

All protocol encoders/decoders and WPF 7 thermodynamic/relay helpers can be tested locally on macOS/Linux without ESP32 hardware:

```bash
# Wilo BT CoAP/CBOR/framing unit tests
c++ -std=c++17 -Wall -Wextra -Werror -Icomponents/wilo_bt \
  components/wilo_bt/wilo_protocol.cpp tests/test_wilo_protocol.cpp \
  -o /tmp/test_wilo_protocol && /tmp/test_wilo_protocol

# WPF 7 relay, flow, readback, clock, CAN scan and COP unit tests
c++ -std=c++17 -Wall -Wextra -Werror tests/test_wpf7_logic.cpp \
  -o /tmp/test_wpf7_logic && /tmp/test_wpf7_logic

# Offline .pklg analyzer tests
python3 -m unittest discover -s tests -v
```

---

## Credits & License

- Elster CAN protocol table (`ElsterTable.h`, `KElsterTable.*`) originally by **Jürg Müller** (LGPL-3.0).
- Base ESPHome CAN integration (`ha-stiebel-control`) originally by **Bastian Stahmer** (LGPL-3.0).
- Wilo-Smart Connect BT ESPHome component (`wilo_bt`), protocol documentation, WPF 7 / WPM i extensions, and Home Assistant packages/dashboard by **Robert Ressl**.

Licensed under the **GNU Lesser General Public License v3.0 (LGPL-3.0)** — see [LICENSE](LICENSE).

---

**Robert Ressl** · [ressl.ch](https://ressl.ch) · [@ressl](https://github.com/ressl)

## Support the project

If this helped you, [star the repository](https://github.com/ressl/esphome-wpf7-wilo-bt) to help others find it.
You can also support ongoing work through [GitHub Sponsors](https://github.com/sponsors/ressl)
or [Buy Me a Coffee](https://buymeacoffee.com/ressl). Both are optional.
