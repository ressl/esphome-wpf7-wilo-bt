# Changelog

## Unreleased

- Fix the WPM i clock sync. The controller drops some of several writes sent back to back, which left its clock up to one hour off. The sync now writes one field at a time, reads the clock back and retries, and runs at 03:10 instead of on the hour.
- Let the "Update Uhrzeit" and "Update Datum" buttons run the same sync. The `input_datetime.heatingpump_time` and `input_datetime.heatingpump_date` helpers are no longer used.
- Publish MQTT messages from a separate task (`idf_send_async`), so a stalled network no longer blocks the main loop until the task watchdog restarts the ESP32.
- Add a walkthrough, documentation checks and an automatically refreshed index for agents.
- Run offline tests on pushes and pull requests.
- Return only the Bluetooth receive credits the Wilo module has used, and send one tracked request at a time, to avoid dropped connections.
- Grant extra Bluetooth receive credits only after three expired requests in a row without any data, and retry failed credit writes.
- Prepare signed checksums and a software inventory for future releases.

There are no tagged releases yet. Record the Git commit when reproducing a result.
