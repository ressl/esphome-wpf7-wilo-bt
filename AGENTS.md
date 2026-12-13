# Working on WPF 7 and Wilo with ESPHome

Start with [hardware and connections](README.md#hardware). The ESPHome
configuration is in `esphome/`. The Wilo component is in `components/wilo_bt/`.
Home Assistant packages and the dashboard generator are under `homeassistant/`.
The project includes a [Wilo reference](docs/wilo/PROTOCOL_SPEC.md)
and [WPM i register notes](docs/wpf7/WPM_I_REGISTERS.md).

## Checks

- Use `python3 -m unittest discover -s tests -v` for the offline Python checks.
- The [unit test section](README.md#running-unit-tests) gives the C++ command for the Wilo protocol test. Use synthetic readings and preserve units.
- Check dashboard changes against example data before suggesting a deployment. Distinguish estimated values from direct measurements.

Keep real household data and credentials out of fixtures. Firmware uploads
and changes to a live heating system are separate from offline verification.
Preserve source credits for the CAN integration and protocol tables.
