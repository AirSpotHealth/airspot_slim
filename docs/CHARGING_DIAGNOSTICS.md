# Enclosed wireless charging investigation — 0.22.10 diagnostic build

This is an investigation build based on 0.22.9, not a charging fix or a manufacturing qualification. It allows a battery-powered Slim to be tested with its enclosure closed and J-Link/PPK2 disconnected. Retrieve the timeline over BLE afterwards. No hardware was flashed as part of preparing the build.

## Existing diagnostics and the changes

Production already has a CRC-checked 16-record NVS fault journal, BLE command 0x37, reset history, retained watchdog/fatal markers, and sensor/I2C/recovery faults. Most journal events are limited to one of each type per boot. Normal sensor history includes periodic charging status, but cannot show short interruptions between measurements.

`CONFIG_AIRSPOT_CHARGING_DIAGNOSTICS=y` enables a separate 192-record `qdiag/000`–`qdiag/191` NVS ring and a 64-event RAM queue. The original `diag` namespace is preserved. The diagnostic build returns its diagnostic ring through the existing read-only command 0x37. Production builds still return the original ring. Configuration is in `application/charging-diagnostics.conf`.

The diagnostic timeline records:

- Interpreted reset flags and the raw Nordic reset-reason register before application clearing.
- Completed startup checkpoints and their result codes, from application entry through driver/service/sensor setup and startup completion. The last checkpoint is also validated and recovered after supported warm resets.
- Every debounced Qi state transition, plus the initial Qi state.
- Raw GPIO edge counts collected by the existing debounce work, including edges rejected as glitches; the event includes the three-sample vote count. No storage writes occur in the GPIO ISR.
- Battery context at startup and the existing battery monitor reporting points (charging change, BLE subscription/session change, periodic one-minute report). During low-battery lockout, entry, charging transitions and one-minute context samples use the existing fresh readings. Values use the protection API: the lower of the averaged ADC reading and its EMA, cached for up to five seconds during ordinary monitoring. ADC errors are explicitly marked. These are battery readings, not MCU/RECT/receiver OUT voltage measurements.
- BLE connection success/failure and disconnection reason.
- Explicit reboot intent for battery recovery, emergency hold, five-button reset, power-on gesture, preference reset and the BLE reset command.
- Existing watchdog/startup/sensor/I2C/sample/recovery/storage/OTA fault events. These remain bounded to one of each original event per boot.
- Fatal reason and, when an exception frame is available, the saved PC/LR instruction addresses, recovered after a validated software/watchdog reset. Zero addresses mean unavailable. Keep the matching ELF for symbolication.
- Queue overflow count when the next event can enqueue it. Schema-2 record flags identify records not known to be durable after storage failures.

This preserves event evidence rather than every RTT log line. It does not add a console/logging dependency to field testing.

## Build and install

From the Slim repository:

```sh
bash scripts/build-charging-diagnostics
```

The build is signed using the existing product key and validated against the existing board layout, MCUboot configuration and public key. Output is `application/build_charging_diagnostics/`:

- `airspot_slim_dfu.zip`: validated OTA package.
- `application/zephyr/airspot_slim.signed.hex`: signed application image.
- `application/zephyr/airspot_slim.elf`: exact diagnostic symbols.
- `firmware-artifact.json`: hashes and validation metadata.

For an identified, connected test Slim, the existing provisioning flow can install it while preserving settings:

```sh
AIRSPOT_BUILD_DIR="$PWD/application/build_charging_diagnostics" bash scripts/airspot flash --serial SERIAL
```

Do not erase settings/history as part of this investigation. Flashing/provisioning itself produces a restart; distinguish that from subsequent charger tests. Confirm a successful boot and a baseline BLE export before closing the enclosure. Disconnect J-Link and PPK2 for the experiment; use the actual battery.

## Export afterwards

Use the same Python environment as the existing AirSpot BLE tools (`bleak` from `scripts/requirements-live.txt`). Close/disconnect the phone app before exporting so it does not occupy the single BLE connection.

```sh
python3 scripts/charging_diagnostics.py --scan
python3 scripts/charging_diagnostics.py --device AirSpot-XXXXXX \
  --label 'Shipping pad, enclosure closed, centred then sliding' \
  --output /private/tmp/slim-shipping-pad.json
```

The tool accepts an exact advertised name or BLE address/UUID and sends only read command 0x37. It validates packet checksums, record CRCs and sequence numbers, retries if new events change the snapshot, and exports chronological JSON and CSV. It never resets the unit, changes settings or erases records. Take a baseline export first and compare sequence numbers after each test. The export connection itself creates a BLE event; its disconnect will appear in the next export.

For PC/LR addresses, use the matching ELF and the toolchain's `arm-zephyr-eabi-addr2line -f -e application/build_charging_diagnostics/application/zephyr/airspot_slim.elf ADDRESS`.

## Short repeatable experiment

1. Identify the Slim, charger, USB power supply/cable and battery level. Keep the same Slim, sensor mode and enclosure arrangement for comparison.
2. Export a baseline. Disconnect BLE, or reconnect the phone if deliberately testing BLE loss; use the same connection state for both chargers.
3. On the reliable smaller pad, hold stationary for two minutes, then slide slowly through the failing positions for 20–30 seconds. Note visible startup flashes and approximate time.
4. Stop moving, remove from the charger and export immediately with a descriptive label. Removing the charger creates a final ordinary Qi-off transition.
5. Repeat on the intended shipping pad. Repeat each test several times, changing one variable at a time. Do not open the enclosure between comparisons.
6. Compare Qi activity/state events, boot markers, reset flags, fault evidence and voltage context. Preserve the raw JSON even if the interpretation is unclear.

The ring holds the newest 192 events, not an unlimited session. Heavy edge chatter can overwrite old entries quickly. Export after each short movement experiment. Long stationary tests normally produce only one battery context event per minute, plus any actual transitions/faults.

## Interpretation and limits

- Qi loss/recovery with uninterrupted uptime and no boot marker means the firmware observed a charging-detection interruption without an application restart in the retained window. Qi detection is not battery-current measurement.
- New raw-reset/application-entry events establish another application boot. Watchdog/software/lockup and retained fault data guide investigation but do not alone prove firmware versus hardware causation.
- This Nordic hwinfo backend does **not** generate a distinct `RESET_BROWNOUT` flag. Zero/unspecified raw/translated cause must not be presented as proof of brownout. An oscilloscope on the MCU supply may still be necessary.
- The diagnostic worker initializes NVS before the boot battery gate, allowing low-battery lockout to be recorded. Early startup evidence queues in RAM; a power cut before persistence can lose it. The last checkpoint/fatal registers use best-effort no-init RAM and are trusted only after validated warm resets. They cannot survive guaranteed complete battery loss.
- The timeline begins in the application, not before MCUboot. Bootloader failure that never reaches the application cannot be diagnosed by this recorder alone.
- A sudden supply failure can lose queued events. A missing final Qi-off/fatal record is not evidence that no interruption happened. Queue loss is reported on a subsequent successful enqueue; if power disappears first, even that count can be lost.
- The battery sample is still averaged and compared with the EMA and may be up to five seconds old. No high-speed analog capture, charging-current measurement, or direct RECT/OUT measurement is provided.
- Debug writes increase power consumption and storage traffic. Reproduce any conclusion on ordinary firmware too; logging can affect timing/load. This is bounded test instrumentation, not a replacement for electrical measurements.
- Millisecond uptime is 32-bit and wraps after approximately 49.7 days. Use short bench experiments. The export timestamp is host time; individual events are boot-relative, not wall-clock timestamps.
- `durable=false` means persistence was pending/failed; retrieve those records before removing power. NVS storage errors stop further write attempts for that boot while retaining RAM diagnostics. Downgrading to production hides the diagnostic namespace from command 0x37, so export before changing firmware.
