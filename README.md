# modswitch

A generic **Modbus RTU switch node**. It listens on RS485 as a Modbus slave and
drives relay channels from coils. (Formerly `mosnode`.)

Built as the front-of-bike half of [mqttcan](../mqttcan): that board watches a
BMW R1200GS's CAN bus, counts a triple click of the high beam, and writes the
coils here; this one switches the auxiliary driving lights. Nothing about it is
specific to that — it is coils to outputs.

Two boards are supported from the same source tree:

| Board id | Hardware | Target | Relays | Flash |
|---|---|---|---|---|
| `relay-x2` | LC Technology **ESP32_Relay_30A_X2** — ESP32-WROOM-32, 7–28 V input, two SONGLE SLA-05VDC-SL-C relays (20 A as SPDT, 5 V coil) | ESP32 | 2 (coils 0–1) | 4 MB, dual-OTA |
| `relay-6ch` | Waveshare **ESP32-S3-Relay-6CH** — ESP32-S3-WROOM-1-N16, six optocoupled relays | ESP32-S3 | 6 (coils 0–5) | 16 MB, dual-OTA |

Everything except the pin map, flash size and partition table is shared. The
board is selected by **one Kconfig variable** (`MODSWITCH_BOARD`, menu
`modswitch board` in `main/Kconfig.projbuild`); `main/Config.h` branches on
`CONFIG_BOARD_RELAY_X2` / `CONFIG_BOARD_RELAY_6CH`. Each board has its own
`sdkconfig.defaults.<board>` (which sets the target, flash size and partition
file) and `partitions.<board>.csv`.

## The protocol

State, not events. The master writes **every coil's desired value** roughly once
a second whether or not anything changed, so this node needs no resync logic of
any kind: it browns out, reboots, or gets plugged in ten minutes late, and it is
correct again within one heartbeat. No handshake, no sequence numbers, no
recovery path to get wrong.

| | |
|---|---|
| Unit id | `1` |
| Serial | 19200 8N1 |
| Function codes | `0x0F` write multiple coils from coil 0; `0x10` write holding registers 0–1 for the clock; `0x01` read coils works but the master never uses it |
| Coils | `relay-x2`: `0`–`1` → relays 1–2. `relay-6ch`: `0`–`5` → relays 1–6. Coil set ⇒ relay closed |
| Holding regs | `0`–`1` → 32-bit Unix epoch, high word first |

## The clock

This node has no RTC and no reliable time source, so without the master it has
no idea what time it is. Modbus has **no function code for time** — the spec has
no notion of it — so the master writes a 32-bit Unix epoch into holding
registers 0–1 with FC 0x10, roughly once a minute. The address is a shared
constant on both sides (`cfg::kTimeReg` here, `modbusbus::kTimeReg` in mqttcan);
a mismatch would be a silent no-op.

The point is not tidy log lines. It is that **`failsafe_trips` becomes "the link
dropped at 14:49:30"** instead of a bare number you cannot place in a ride.

Incoming epochs are sanity-gated rather than trusted: a half-written pair or a
corrupt frame that happened to pass CRC would otherwise throw the clock to 1970
or 2106 and every timestamp after it. Until a plausible one arrives, `/status`
reports `"unknown"` rather than presenting 1970 as a fact.

**A clock write does not feed the failsafe.** Only a coil write does. The
watchdog measures how fresh the *lamp command* is, and a clock update is not a
lamp command — a master that somehow kept sending the time while no longer
driving the coils must still trip it.

`tz` (default `AEST-10AEDT,M10.1.0,M4.1.0/3`, matching mqttcan) is what turns
the UTC epoch into a local timestamp for reporting.

## The failsafe

**All channels are forced off after `failsafe_ms` (default 5000) with no coil
write.** This is the safety property the whole system rests on, not a nicety.

The mqttcan master runs from the bike's *switched* 12 V. If this node is fed
from a *constant* circuit, then at ignition-off the master simply stops
existing — and without a watchdog here, nothing would ever tell the lights to go
out. They would burn until the battery was flat.

`off_when: ignition off` in the master's decode table is **not** the failsafe; it
cannot be, because it needs the master to be alive to act. This is.

Keep `failsafe_ms` comfortably above the master's `modbus_period_ms` (1000 ms) or
ordinary bus noise trips it. The default is five missed heartbeats.

The failsafe clears the coil image too, not just the outputs, so what the node
*reports* and what it is *doing* never disagree. The master's next heartbeat
restores the true state anyway.

`POST /output` **feeds** the watchdog but is not exempt from it: the watchdog
guards against losing *all* control, not Modbus specifically, and an HTTP client
actively setting outputs is a controller. A channel set that way holds for
`failsafe_ms` from the last command and is then dropped like any other, so one
call is a pulse, not a latch. For a long bench test, repeat the call or raise
`failsafe_ms` first.

## Verified end to end

Against the real mqttcan master over RS485 on the **ESP32_Relay_30A_X2**
(`relay-x2`), 2026-09-22/23:

| | |
|---|---|
| Link | 111 writes at the master, 111 at the node, `modbus_err: 0`; a further window +29 ok / +0 err |
| Clock | two time writes sent, `time_syncs: 2` on the node, correct local time |
| Gesture | injected triple click → both relays closed, held 20 s by the heartbeat alone; single click → both open |
| Failsafe | master's RS485 stopped at 18:18:48 with both relays closed → still closed at +3 s, **open at +5 s** (`last_trip_at` 18:18:53) |
| Recovery | master restarted → relays restored on the next heartbeat, `tripped` back to false |

That last row is the "state, not events" design paying for itself: the node
converged on the correct state with no handshake and no recovery path, because
there is nothing to recover.

On the **Waveshare ESP32-S3-Relay-6CH** (`relay-6ch`) only the bring-up has
been run so far: the image boots over USB-Serial-JTAG, joins Wi-Fi, reports 6
channels, and each of coils 0–5 drives the matching bit in the coil image over
`POST /output`. A Modbus end-to-end run with a master is still owed.

## Pins

### `relay-x2` — ESP32_Relay_30A_X2 (classic ESP32)

| Function | GPIO |
|---|---|
| Relays 1–2 | 12, 13 |
| RS485 TX → transceiver DI | 32 |
| RS485 RX → transceiver RO | 33 |
| RS485 DE + /RE (tied) | 25 |
| Console UART0 | 1, 3 |

The relay pins were **traced with a multimeter** on the ESP32_Relay_30A_X2.
Neither published Tasmota map for LC Technology's
[`ESP32_Relay_X2`](https://templates.blakadder.com/ESP32_Relay_X2.html)
(16/17, or 26/25) applies to this 30 A board; driving 16/17 produced only a
faint tick and no contact closure.

**GPIO12 is a strapping pin.** At reset it selects the flash voltage, and held
high it asks for 1.8 V, which stops a 3.3 V-flash module booting. It is safe
here because its reset default is an internal pull-down, which also keeps relay
1 open through boot. Never fit a pull-up to it.

The RS485 pins are assigned explicitly rather than left on UART2's GPIO16/17
defaults. This board has a DE pin, so the UART runs in `UART_MODE_RS485_HALF_DUPLEX`.

### `relay-6ch` — Waveshare ESP32-S3-Relay-6CH

| Function | GPIO |
|---|---|
| Relays 1–6 | 1, 2, 41, 42, 45, 46 |
| RS485 TX → transceiver DI | 17 |
| RS485 RX → transceiver RO | 18 |
| RS485 DE | none — auto-direction transceiver |
| Console | USB-Serial-JTAG (the USB-C port) |

Pin map from [Waveshare's wiki](https://www.waveshare.com/wiki/ESP32-S3-Relay-6CH).
There is **no DE pin**: the on-board transceiver has automatic direction
control, so `kPinDe` is `UART_PIN_NO_CHANGE` and the UART runs in plain
`UART_MODE_UART`. 120R termination is selectable on the board (H3).

**GPIO45/46 are strapping pins** (45 selects the VDD_SPI voltage, 46 controls
ROM printing). Both are relay outputs here, so both reset low and must never be
fitted with a pull-up; their reset pull-downs keep the relays open through
boot. Other board pins: 0 BOOT, 3 strapping, 19/20 native USB, 21 buzzer,
38 RGB LED.

Relays are driven active-high (`kActiveLow = false`), matching Waveshare's own
ESPHome config. Set `MODSWITCH_WALK_ON_BOOT` to 1 in `main/Config.h` to cycle
each channel at boot if a relay ever appears on the wrong coil.

Reading Tasmota templates: on ESP32 the GPIO array is **not** indexed by GPIO
number. Its slots run `0,1,2,3,4,5,9,10,12,13,…,27,6,7,8,11,32…39`.

ESP32 pins float from power-on until firmware runs. The firmware parks each
output at its inactive level before enabling the pad, with a matching internal
pull, but only a physical pull-down on the relay driver's input covers the
window before that. Check the board has one.

## Wiring the load

The relay contacts are isolated from the board, so the lamp circuit and the
board's own supply are independent:

- Board `7-28V` input ← **switched** 12 V.
- Relay **COM** ← battery positive through a fuse sized for the lamp.
- Relay **NO** → lamp positive; lamp negative → ground.

Use **NO**, not NC: a de-energised relay — no power, no firmware yet, failsafe
tripped — then means lamp off.

The 7–28 V input has little headroom over an automotive load dump. Fit a TVS
across it.

## HTTP

Wi-Fi uses the shared `WiFiManager`: on a blank-NVS node it opens a captive
portal access point (`modswitch-setup`), then reconnects to the saved network.
The board's DHCP hostname comes from the settings' `sensor_name` (default
`mod6`) and is applied at boot, so a `/config` change to `sensor_name` needs a
reboot. There is no mDNS.

| | |
|---|---|
| `POST /firmware` | OTA — raw `.bin` body, reboots into it |
| `GET /firmware` | running version / partition / `ota_state` — **check this is `valid` after an OTA before powering down** |
| `GET`/`POST /config` | settings, NVS-backed |
| `GET /status` | channel states, coil image, write count, failsafe trips, clock and `last_trip_at` |
| `POST /output` | `{"channel":0,"set":"on"\|"off"\|"toggle"}` |
| `POST /uart_test` | transmit on RS485 so the module's TX LED lights — bring-up only |
| `GET /healthz`, `POST /reset`, `POST /set_hostname` | shared `WebServer` base |

`POST /uart_test` **returns 409 while a master is driving the bus.** It puts raw
bytes on the shared pair for seconds at a time, which collides with every Modbus
transaction for the duration and trips the failsafe — on a moving vehicle, that
is the lights going out. It was written when reaching it meant a serial cable;
over Wi-Fi it needs to refuse by itself. Add `"force":true` to override, and the
node is considered idle once nothing has written a coil for `failsafe_ms`.

```sh
curl -s http://mod6.mianos.com/status | jq
curl -X POST -d '{"channel":0,"set":"on"}' http://mod6.mianos.com/output
curl -X POST --data-binary @build-relay-6ch/modswitch.bin http://mod6.mianos.com/firmware
curl -X POST -d '{"failsafe_ms":8000}' http://mod6.mianos.com/config
```

`POST /reset` clears Wi-Fi credentials and reboots into provisioning. It is not
a reboot — do not reach for it to restart the board.

## Startup order, and why

Outputs are parked, then Modbus and the failsafe start, and **only then** Wi-Fi.

This node's job is to switch its outputs on command and drop them when command is
lost. None of that may wait on an access point, a DHCP lease, or a provisioning
flow that might never complete. A network failure cannot take the actuator with
it.

## Build and flash

Each board builds into its own directory from the same tree; nothing is
board-specific at build time except the board id you name.

With `esp.sh` (development builds run on `esp-builder`):

```sh
./esp.sh modswitch relay-6ch      # ESP32-S3 board
./esp.sh modswitch relay-x2       # classic ESP32 board
```

That produces `build-relay-6ch/modswitch.bin` and `sdkconfig.relay-6ch` (or
`build-relay-x2/` and `sdkconfig.relay-x2`). `sdkconfig.defaults` holds the
common settings; `sdkconfig.defaults.<board>` adds the target, flash size,
console and partition table for that board. The `MODSWITCH_BOARD` Kconfig
choice defaults to the board matching the IDF target, so naming the board's
defaults file is enough.

By hand with plain `idf.py`:

```sh
export SDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.relay-6ch"
idf.py -B build-relay-6ch -D SDKCONFIG=$PWD/sdkconfig.relay-6ch build
```

**Flash over the wire once, then use OTA.** The partition tables are dual-OTA:

- `relay-x2`: 4 MB — two 1.875 MB slots against a ~1 MB image.
- `relay-6ch`: 16 MB — two 4 MB slots against a ~1 MB image.

For the wired flash, if the USB-serial adapter has no auto-reset, hold
**BOOT**, tap **RST**, then release BOOT to enter download mode. On the
ESP32-S3 board the USB-C port is native USB-Serial-JTAG, so no adapter is
needed and esptool resets it automatically.

OTA rollback is armed (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`). A new image
marks itself valid once it has an IP. Connectivity is the right health check
even though the real job is Modbus, because an image that cannot reach the
network can only be replaced over a serial cable.

**That wait has no deadline, deliberately.** The bootloader already covers both
real failure modes: an image that crashes never reaches the check and is rolled
back on the next boot, and one that runs but cannot join Wi-Fi stays
unconfirmed and is rolled back at the next power cycle. A timeout on top of
that adds exactly one behaviour — rebooting a node that is working fine,
mid-ride, because it happens to be out of range. On a node holding the driving
lights on, that is the lamps going dark for the two seconds it takes to get
back to the coil task. Nothing is worth that.

**Serial gotcha that cost an hour:** an `idf.py monitor` left open on
`/dev/tty.usbserial-*` locks the same device as `/dev/cu.usbserial-*`, and both
esptool and any other reader then get complete silence. It presents exactly like
a dead board. Check `lsof /dev/cu.usbserial-*` before believing a hardware
theory.
