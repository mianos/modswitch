#pragma once

#include "sdkconfig.h"

#include "driver/gpio.h"
#include "driver/uart.h"

// Everything board-specific lives here, so porting to another board is
// editing one file rather than hunting through main.cpp.
//
// Which board is built is one Kconfig variable, MODSWITCH_BOARD, set in
// main/Kconfig.projbuild. It defaults to the board matching the IDF target
// (BOARD_RELAY_6CH for esp32s3, BOARD_RELAY_X2 for esp32), so the per-board
// sdkconfig.defaults.<board> files — which also choose the target, flash size
// and partition table — are all that has to be named at build time. See the
// README for the build command.

namespace cfg {

#if CONFIG_BOARD_RELAY_6CH

// ---------------------------------------------------------------------------
// Board: Waveshare ESP32-S3-Relay-6CH (SKU 26756), ESP32-S3-WROOM-1-N16,
// 16MB quad flash, no PSRAM. Pin map is Waveshare's published one:
// https://www.waveshare.com/wiki/ESP32-S3-Relay-6CH
// ---------------------------------------------------------------------------

// Outputs, in coil order: coil 0 drives kChannels[0], and so on.
//
// ESP32-S3-Relay-6CH: six optocoupled relays on GPIO1, 2, 41, 42, 45 and 46
// (CH1..CH6, straight off the Waveshare pinout). Coil 0 is CH1.
//
// ESP32-S3 notes for this pin set:
//   0        BOOT button (strapping: boot mode)
//   3        strapping (JTAG source)
//   19/20    native USB D-/D+ (USB-Serial-JTAG) — the USB-C port
//   21       buzzer
//   38       RGB LED (WS2812)
//   45/46    strapping: 45 selects the VDD_SPI voltage (low = 3.3V) and 46
//            controls ROM message printing. Both are relay outputs here, so
//            both reset low and must never be fitted with a pull-up — a high
//            on 45 at reset would ask for a flash voltage this module cannot
//            use. Their reset pull-downs keep the relays open through boot.
//   (35/36/37 are not on the WROOM-1 module; unlike the classic ESP32 there
//    are no 34-39 input-only pins on the S3.)
//
// Unlike the old ESP32_Relay_30A_X2 board (GPIO12/13), the S3 has no pin that
// is both a strapping pin and unusable. Trust the walk-on-boot test
// (MODSWITCH_WALK_ON_BOOT) over any template if a relay appears on the wrong
// coil.
constexpr gpio_num_t kChannels[] = {
    GPIO_NUM_1,    // CH1 (coil 0)
    GPIO_NUM_2,    // CH2
    GPIO_NUM_41,   // CH3
    GPIO_NUM_42,   // CH4
    GPIO_NUM_45,   // CH5
    GPIO_NUM_46,   // CH6
};
constexpr int kChannelCount = sizeof(kChannels) / sizeof(kChannels[0]);

// true if the board closes a relay when its pin is LOW.
// Waveshare's ESPHome config drives these as plain GPIO outputs with no
// inverted flag, so active-high. Confirm with MODSWITCH_WALK_ON_BOOT if the
// relays behave backwards.
constexpr bool kActiveLow = false;

// UART2, on the board's RS485 pins: GP17 = TXD, GP18 = RXD (J10 A+/B-/earth).
// On the S3 any pin can be routed through the GPIO matrix, so any UART works;
// UART_NUM_2 is kept from the old board so the code path is unchanged.
//
// There is NO DE pin on this board. The transceiver (SP485E-style, U13) has
// automatic direction control: a TXD-derived inverter pulls DE//RE while
// data is being sent. kPinDe is therefore UART_PIN_NO_CHANGE and main.cpp
// leaves the UART in ordinary mode (UART_MODE_UART) instead of
// UART_MODE_RS485_HALF_DUPLEX — the latter is RTS-driven and would toggle a
// pin that goes nowhere.
//
// 120R termination is selectable on the board (H3); fit it only if this node
// is an end of the bus.
//
// Old ESP32_Relay_30A_X2 pins, for reference: TX=32, RX=33, DE=25.
constexpr int kPinTxd = 17;   // -> transceiver DI
constexpr int kPinRxd = 18;   // <- transceiver RO
constexpr int kPinDe  = UART_PIN_NO_CHANGE;   // auto-direction, no DE GPIO

#elif CONFIG_BOARD_RELAY_X2

// ---------------------------------------------------------------------------
// Board: LC Technology ESP32_Relay_30A_X2 (classic ESP32, 2 relays)
// ---------------------------------------------------------------------------

// Outputs, in coil order: coil 0 drives kChannels[0], and so on.
//
// ESP32_Relay_30A_X2: relays on GPIO12 and GPIO13, traced with a multimeter on
// the board itself. Neither published Tasmota map for LC Technology's
// ESP32_Relay_X2 (16/17 or 26/25) applies to this 30A board — trust the
// meter, not the template.
//
// GPIO12 is a strapping pin: at reset it selects the flash voltage, and held
// high it asks for 1.8V, which stops a 3.3V-flash module booting. Safe here
// because its reset default is an internal pull-down, which also keeps the
// relay open through boot. Never fit a pull-up to it.
//
// Do not use GPIO 34-39 for an output: they are input-only on the classic
// ESP32. Avoid 6-11 (SPI flash).
constexpr gpio_num_t kChannels[] = {
    GPIO_NUM_12,   // relay 1
    GPIO_NUM_13,   // relay 2
};
constexpr int kChannelCount = sizeof(kChannels) / sizeof(kChannels[0]);

// true if the board closes a relay when its pin is LOW.
constexpr bool kActiveLow = false;

// UART2, on explicitly assigned pins rather than its GPIO16/17 defaults, so
// the port's placement is written down here rather than implied.
//
// These three avoid:
//   12/13        the relays
//   23           link LED on the candidate relay boards
//   1/3          UART0, the USB-serial console
//   6-11         SPI flash
//   0/2/5/12/15  strapping pins
//   34-39        input-only, so unusable for TX or DE
// Avoiding 16/17 has a second benefit: on a WROVER module those two carry the
// external PSRAM, so nothing here can collide with it whatever module is
// fitted.
constexpr int kPinTxd = 32;   // -> transceiver DI
constexpr int kPinRxd = 33;   // -> transceiver RO
constexpr int kPinDe  = 25;   // -> transceiver DE and /RE, tied together

#else
#error "No modswitch board selected: enable CONFIG_BOARD_RELAY_X2 or CONFIG_BOARD_RELAY_6CH (menu 'modswitch board')"
#endif

// ---------------------------------------------------------------------------
// RS485 / Modbus RTU — common to every board
// ---------------------------------------------------------------------------

// UART2 on both boards: it is the port the old board's firmware used, and on
// the S3 any port can be routed anywhere through the GPIO matrix.
constexpr uart_port_t kUartPort = UART_NUM_2;

// Must match the master. mqttcan ships modbus_baud 19200, modbus_parity none,
// and addresses this node as slave 1.
constexpr int           kSlaveAddr = 1;
constexpr int           kBaud      = 19200;
constexpr uart_parity_t kParity    = UART_PARITY_DISABLE;

// First coil address. The master writes from coil 0 upward in one FC 0x0F
// transaction covering every channel.
constexpr uint16_t kCoilStart = 0;

// Holding registers 0-1 carry a 32-bit Unix epoch, high word first, written by
// the master with FC 0x10. Modbus has no function code for time, so this is a
// convention between our two ends rather than a standard; mqttcan's
// ModbusBus.h declares the same address, and a mismatch would be a silent
// no-op. This node has no clock and no network, so this is the only way its
// logs and its failsafe trips can carry a real timestamp.
constexpr uint16_t kTimeReg      = 0;
constexpr uint16_t kTimeRegCount = 2;

// ---------------------------------------------------------------------------
// Failsafe — common to every board
// ---------------------------------------------------------------------------

// All channels are forced off after this long with no coil write from the
// master.
//
// This is the failsafe for the whole system, not a nicety. The master runs off
// the bike's switched 12V; if this node is fed from a constant circuit, then at
// ignition-off the master simply stops existing and nothing else would ever
// tell this board to turn the lights off. They would burn until the battery
// was flat.
//
// The master re-asserts state every modbus_period_ms (1000ms by default), so
// this must be comfortably longer than that or ordinary bus noise trips it.
// 5 seconds is five missed heartbeats.
// This is the compiled-in default only. The live value is settings.failsafe_ms
// (Settings.h), so the timeout can be tuned over HTTP without a reflash.
constexpr uint32_t kCommsTimeoutMs = 5000;

// ---------------------------------------------------------------------------
// Bring-up
// ---------------------------------------------------------------------------

// 1 = on boot, switch each channel on for a second in turn, lowest coil first,
// then all off. This is how you find out which physical output is coil 0
// without tracing the PCB, and how to check kChannels against a board whose
// pinout is in doubt. On the 6CH board it also confirms kActiveLow.
//
// Leave it 0 in service. On a vehicle it would flash the driving lights every
// time the ignition was switched on.
#define MODSWITCH_WALK_ON_BOOT 0

}  // namespace cfg
