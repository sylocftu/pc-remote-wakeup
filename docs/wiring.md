# Hardware Wiring: ESP32-S3 ↔ W5500 SPI Ethernet

This guide covers wiring an **ESP32-S3-N16R8** dev board to a **W5500 SPI Ethernet module** (the common blue board with an HR911105A RJ45 jack) and verifying the physical link before running [operations checks](operations.md).

## Pin Mapping (`include/config.h`)

The default pin assignments in [`include/config.h`](../include/config.h#L15-L19) use consecutive GPIOs along one edge of the ESP32-S3-DevKitC-1 header so wires stay short and adjacent:

| W5500 pin | ESP32-S3 pin | `config.h` macro | Notes |
|---|---|---|---|
| `GND` | `GND` | — | Common ground |
| `3.3V` | `3V3` | — | Power option A (~130–150 mA draw) |
| `5V` | `5Vin` | — | Power option B (only if module has an onboard 3.3 V regulator, e.g. AMS1117). **Never connect both `3.3V` and `5V`.** |
| `MISO` / `MI` | `GPIO4` | `ETH_SPI_MISO` | Master In, Slave Out |
| `MOSI` / `MO` | `GPIO5` | `ETH_SPI_MOSI` | Master Out, Slave In |
| `SCS` / `CS` / `SS` | `GPIO6` | `ETH_SPI_CS` | SPI chip select |
| `SCLK` / `SCK` | `GPIO7` | `ETH_SPI_SCK` | SPI clock |
| `RST` | `GPIO15` | `ETH_RST_PIN` | Optional active-low hardware reset; set `ETH_RST_PIN -1` if unwired |
| `INT` | — | — | Not used (the firmware polls over SPI) |

> [!CAUTION]
> Choose **either** `3.3V → 3V3` **or** `5V → 5Vin` on the W5500 module, never both at once. The W5500 draws ~130–150 mA during link activity; weak jumper connections or an underpowered supply can cause brownout resets (`Reset reason: 9`).

## Board Pinouts & Header Orientation

| ESP32-S3-N16R8 Pinout | W5500 Module Pinout (Top View) |
|---|---|
| ![ESP32-S3-N16R8 pinout](images/esp32-s3-n16r8.webp) | ![W5500 Ethernet module pinout](images/w5500-pinout.webp) |

### Reading the Two Pinouts Together

- **ESP32-S3-N16R8** ([`esp32-s3-n16r8.webp`](images/esp32-s3-n16r8.webp)): looking at the top-left edge from `3V3` downward, `GPIO4`, `GPIO5`, `GPIO6`, `GPIO7`, and `GPIO15` sit consecutively right next to each other. Note the two bottom Type-C ports: **`USB`** (native USB OTG on `GPIO19`/`GPIO20`) and **`UART`** (CH343 USB-to-UART bridge used by `Serial` by default).
- **W5500 2×5 Header** ([`w5500-pinout.webp`](images/w5500-pinout.webp)): looking down at the yellow 2×5 header with the `C14` capacitor at the top and `C12` at the bottom:
  - Left column (top to bottom): `GND`, `INT`, `RST`, `GND`, `5V` (some board revisions label the top-left `GND` pin as `NC` on the silkscreen)
  - Right column (top to bottom): `SCLK`, `CS`, `MOSI`, `MISO`, `3V3`
  - Double-check your module's underside silkscreen (as visible in [`wiring-top-view.webp`](images/wiring-top-view.webp)) so you do not mirror the two rows when soldering or plugging Dupont wires.

### Reset Behavior

If `ETH_RST_PIN` is wired (`GPIO15` by default), `setupEthernet()` in [`src/main.cpp`](../src/main.cpp) pulses it low for 10 ms and waits 200 ms for the W5500 PLL to lock before calling `SPI.begin(...)`. If you omit the `RST` wire to save a pin, set `#define ETH_RST_PIN -1` in [`include/config.h`](../include/config.h).

## Example Perfboard Build

For permanent installation, soldering the modules onto a 5×7 cm (`2.54 mm` pitch) perfboard keeps SPI leads short and eliminates loose Dupont contacts (the most common cause of intermittent `no W5500 detected` errors after days of uptime):

| Top View (ESP32-S3 + W5500) | Bottom View (Short Point-to-Point Leads) |
|---|---|
| ![Top view of perfboard build](images/wiring-top-view.webp) | ![Bottom view of perfboard build](images/wiring-bottom-view.webp) |

If you prototype with Dupont jumper wires first, keep all SPI leads under **~15 cm** and avoid routing them loosely across the WiFi antenna area.

## Remapping Pins on ESP32-S3-N16R8

`SPI.begin(ETH_SPI_SCK, ETH_SPI_MISO, ETH_SPI_MOSI, ETH_SPI_CS)` routes SPI through the ESP32-S3's GPIO matrix, so any free GPIOs can be substituted in [`include/config.h`](../include/config.h). Avoid these reserved pins on the N16R8 module:

- **`GPIO26–32`**: internal SPI flash
- **`GPIO33–37`**: internal octal PSRAM
- **`GPIO19`, `GPIO20`**: native USB (`D−` / `D+`)
- **`GPIO0`, `GPIO3`, `GPIO45`, `GPIO46`**: boot strapping pins
- **`GPIO1`, `GPIO2`**: default `ACTIVITY_LED_PIN` / `STATUS_LED_PIN` if you uncomment `ENABLE_STATUS_LED` in [`include/config.h`](../include/config.h#L56-L61)

## Ethernet Cable & Bring-Up Check

1. Connect a standard Ethernet patch cable directly from the W5500's RJ45 jack to the target PC's wired NIC (auto-MDIX handles straight-through vs crossover automatically on modern NICs).
2. Flash the firmware and capture the boot log with [`scripts/serial_capture.py`](../scripts/serial_capture.py) (see [development.md](development.md#serial-monitoring)):
   - **Expected**: `Ethernet: W5500 detected, IP 192.168.250.1, link up`
   - **`Ethernet: no W5500 detected`**: check `MISO`/`MOSI` (make sure they are not swapped), `CS`/`SCK` continuity, lead length (< ~15 cm), and `3.3V`/`5V` power.
   - **`link down`**: check the RJ45 cable and verify the PC's BIOS/UEFI has Wake-on-LAN enabled and ErP / Deep Sleep disabled (the jack's link LED should stay lit even while the PC is off).
3. Once the PC is booted and configured with `192.168.250.2/24`, run the full checklist in [operations.md](operations.md).
