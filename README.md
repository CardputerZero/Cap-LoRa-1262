# Cap-LoRa-1262

LoRa chat application for M5Stack CardputerZero and the SX1262 radio built
into the Cap LoRa-1262 accessory.

## Features

- Send and receive LoRa text messages
- Show radio status, RSSI/SNR, SPI probe results, and initialization diagnostics
- Use an SDL desktop display for UI development without Cap hardware

## Dependencies

Run the bootstrap script once after cloning this repository:

```bash
./bootstrap.sh
```

It fetches `lvgl`, `spdlog`, `smooth_ui_toolkit`, RadioLib, and `pigweed` under
`dependencies/`. RadioLib supplies the SX1262 driver. Device builds compile
Pigweed's `pw_spi_linux`, `pw_i2c_linux`, and `pw_digital_io_linux` Linux
userspace drivers (with their Pigweed dependencies) into the binary; SDL builds
do not use Pigweed.
SDL builds require SDL2 development files.

## Build

For SDL desktop testing:

```bash
cmake -S . -B build/sdl -DCAP_LORA_USE_SDL=ON
cmake --build build/sdl -j8
```

For a native CardputerZero build:

```bash
cmake -S . -B build/cp0 -DCAP_LORA_USE_SDL=OFF
cmake --build build/cp0 -j8
```

The desktop and device binaries are written to `dist/sdl/` and `dist/device/`
respectively.

Run the SDL tests locally with:

```bash
cmake -S . -B build/tests -DCAP_LORA_USE_SDL=ON -DBUILD_TESTING=ON
cmake --build build/tests -j8
ctest --test-dir build/tests --output-on-failure
```

GitHub Actions runs only the device test suite (`CAP_LORA_USE_SDL=OFF`) and
builds the Debian package. SDL builds and tests are reserved for local development.

Startup and shutdown logs are flushed immediately so they survive the forced
shutdown deadline. LVGL warnings and assertion failures include their source
location. The shutdown signal test enables `SPDLOG_LEVEL=debug` to log each
main-loop phase and prints the process exit code and captured logs on failure.
Set `SPDLOG_LEVEL=debug` when running manually to collect the same diagnostics.

## Usage

Run the SDL build with:

```bash
CAP_LORA_SDL_ZOOM=2 ./dist/sdl/Cap-LoRa-1262
```

The radio regulations notice defaults to **Decline**, which exits the app.
Press `C` or Right to select **Accept**, then Enter to confirm. Press `7` or
Space to toggle **Don't show again** before accepting. Select a radio region
to enable LoRa. If you skip setup, the app opens with the radio off.
Open Info and press `S` to return to the region picker. After upgrading from a
version with individual frequency and power settings, select your region again.
The updated notice appears once on upgrade before it can be dismissed again.

Use `Z`/`C` or Left/Right to cycle through regions. The picker shows the
frequency, conducted TX power, duty cycle, and bandwidth before you save.
Press Enter to save or Esc to skip or cancel. Other Cap Chat devices must use
the same region to communicate.

The picker lists the Meshtastic region table through `NP_865` in table order.
Regions that cannot fit a full channel in the Cap's 868–923 MHz hardware
range show the table's frequency range, power limit, and duty cycle with Save
disabled. For supported regions, the carrier is centered in the overlap and
power is capped at the Cap's 22 dBm maximum. The app tracks
transmit airtime over a rolling hour while it is running. Choose the region
for your location and follow the applicable rules for point-to-point
operation. [Meshtastic region table](https://meshtastic.org/docs/configuration/radio/lora/#region) · [Cap specifications](https://docs.m5stack.com/en/cap/Cap_LoRa-1262)

`JP` differs from the Meshtastic table so that it stays within the Cap
LoRa-1262's Japanese technical conformity certification (922.0–923.4 MHz,
1.5–5.0 mW) and ARIB STD-T108:

- 922.2 MHz (unit channel 32), 125 kHz, SF11, 5 dBm (about 3.2 mW).
- Carrier sense before every frame: at least 5 ms of instantaneous RSSI
  below −80 dBm, otherwise the send fails with "Channel busy".
- At most 4 s per transmission (a full 127-byte frame is about 2.9 s at
  SF11) and at least 50 ms pause after each transmission.
- At most 360 s of transmit time per rolling hour (10% duty).

JP devices running an earlier version (921.75 MHz, SF12) cannot talk to
this version.

Key controls:

- `Z`/`C` or Left/Right: switch between Messages and Info
- `F`/`X` or Up/Down: select a message or scroll Info; `Fn+F`/`Fn+X` selects messages
- Enter: compose a message or reply to the selected message
- `Ctrl+C`/`Ctrl+V`: copy the selected message or paste into the editor
- `Fn+H` (`H` on desktop): open Help; Esc closes it
- Esc: close a dialog or exit

The SDL build displays the complete LoRa UI and uses a simulated backend for
initialization, send, and receive/echo testing. It does not access SPI, GPIO,
or I2C; real hardware initialization is performed only by a device build on a
CardputerZero or CardputerQ with the Cap attached.

## Hardware

The device build initializes the Cap's SX1262 over SPI and controls reset,
busy, IRQ, and power through the CardputerZero GPIO/I2C interfaces (or the
CardputerQ M5IO-HUB bridge, see below). The backend accepts these optional
environment-variable overrides (the defaults match the CardputerZero Cap
wiring):

| Variable | Purpose |
| --- | --- |
| `LORA_SPI_DEV` | Explicit SPI device path (otherwise probes `/dev/spidev0.1`, then `/dev/spidev0.0`) |
| `LORA_RST_CHIP`, `LORA_RST_OFFSET` | GPIO chip and line for SX1262 reset |
| `LORA_BUSY_CHIP`, `LORA_BUSY_OFFSET` | GPIO chip and line for SX1262 BUSY |
| `LORA_IRQ_CHIP`, `LORA_IRQ_OFFSET` | GPIO chip and line for SX1262 IRQ |
| `HAT_5VOUT_CHIP`, `HAT_5VOUT_OFFSET` | Explicit active-low GPIO override for the 5V rail; both values must be set |

The Debian package launches the app as the APPLaunch user. That user must be a
member of the `video`, `input`, `gpio`, `spi`, and `i2c` groups, as configured
by the CardputerZero image. The package udev rule grants the `gpio` group
write access to `ext_5v_out/brightness`; on CardputerQ the BSP udev rule
(`modules/CardputerQ/99-cardputerq-spidev.rules`) grants access to
`/dev/spidev2.0`. The UI and radio protocol code do not run as root.

Radio initialization errors and SPI/GPIO diagnostics are shown in the app.

## CardputerQ support

The device backend auto-selects a board profile from the kernel devicetree
`compatible` property (`/sys/firmware/devicetree/base/compatible`), using the
same first-entry rule as the CardputerQ launcher: `arduino,imola` selects the
CardputerQ wiring and `raspberrypi,0-compute-module` the original
CardputerZero wiring. When the property is missing or unrecognised the
backend falls back to probing the CardputerQ-only devices (`/dev/spidev2.0`
and `/dev/gpiochip2`), and `CAP_LORA_BOARD=cardputerq` or
`CAP_LORA_BOARD=cardputerzero` forces the choice. On CardputerQ the Cap
LoRa-1262 sits on the top HAT/CAP_EXT connector:

| Signal | CardputerQ resource |
| --- | --- |
| SPI | `/dev/spidev2.0` (M5IO-HUB FUNC=3 bridge, Mode 0, 1 MHz) |
| RST | `/dev/gpiochip2` line 0 |
| IRQ | `/dev/gpiochip2` line 1 |
| BUSY | `/dev/gpiochip2` line 2 (not polled; fixed settle delay) |
| HAT_EN / 5V | `/sys/class/leds/ext_5v_out/brightness` (gpiochip2 line 13) |
| I2C / PI4IO | not used; initialization degrades without it |

Notes:

- The M5IO-HUB SPI bridge returns a non-SX1262 value in the SX1262 status byte
  slot (MISO byte 1). The backend normalizes only that slot before RadioLib
  inspects it; the MISO data layout is otherwise unchanged (no byte shift).
- The Cap self-reports `SX1261 V2D 2D02`; the CardputerQ profile caps TX power
  at 14 dBm (`min(region preset power, 14)`). The Info page still shows the
  region table value (22 dBm for EU_868); the init log reports the actual
  14 dBm.
- `/dev/spidev2.0` is root-only by default. The app still runs as the `arduino`
  APPLaunch user; the CardputerQ BSP udev rule
  (`modules/CardputerQ/99-cardputerq-spidev.rules` in the
  `m5stack-linux-dtoverlays` BSP, installed to `/etc/udev/rules.d/` by
  `make install-rules`) grants the `gpio` group access to the node. The app
  package ships no spidev rule (its `70-cap-lora-1262.rules` keeps only the
  upstream `ext_5v_out` line). No sudo rule is needed.
- Configuration remains `~/.config/Cap-LoRa-1262/radio` (`skip-notice-v2` plus
  `region=EU_868`) and `nickname`. Select a region on first launch; both ends
  must use the same region (frequency, bandwidth, spreading factor, sync word).
- Init/RX/TX diagnostics are logged as `[cap_lora] SX1262 init ok ...`,
  `[cap_lora] RX ...` and `[cap_lora] TX ...`. An SX1262 RX TIMEOUT interrupt
  re-arms continuous reception automatically.

Build and test the device variant on the host (aarch64 cross toolchain):

```bash
cmake -S . -B build/cross -DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake \
  -DCAP_LORA_USE_SDL=OFF -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build/cross -j8
# host-side tests for the device configuration (separate output directory):
cmake -S . -B build/device-tests -DCAP_LORA_USE_SDL=OFF -DBUILD_TESTING=ON \
  -DCAP_LORA_OUTPUT_DIR=$PWD/dist/host-tests
cmake --build build/device-tests -j8
ctest --test-dir build/device-tests --output-on-failure
```

`build/cross/cap_lora_hw_probe` is a standalone radio bring-up probe. On
CardputerQ:

```bash
adb push build/cross/cap_lora_hw_probe /tmp/
adb shell 'echo arduino | sudo -S -p "" /tmp/cap_lora_hw_probe \
  --region EU_868 --seconds 12 --send hello'
```

It prints the detected version, effective RF parameters, and any RX/TX frames.
This path was verified against an M5Stack Unit C6L chat peer at 869.525 MHz /
SF12 / BW125 / CR4/5 / sync 0x34 / preamble 20 / TX 22 dBm (EU_868 region): the
CardputerQ app message (`hellocpq`) was received and acknowledged by the C6L,
and C6L beacons/ACKs appeared in the app's Messages page (-7 to -9 dBm RSSI,
4.5 to 7.5 dB SNR). The Unit C6L transmits a beacon for about 1.7 s every 8 s;
messages sent during that window are lost, so retry collided frames.

End-to-end verification (2026-12-30, PASS): test project and evidence are in
`/home/nihao/w2T/arduino/cpq-lora-e2e/` — baseline (`results/baseline/`),
runs `results/runs/run-20261230-171542/` (latest, compatible-based detection)
and `results/runs/e2e-20261230-170217/` (summary, merged timeline, screenshots,
journal and C6L serial logs), and build/test/diff review
(`results/verification/`). The installed binary
`f9ed3bf5e024f4ad0ad3b1fd3eb9a3ce` matches the aarch64 Release build in
`dist/device/`; SDL tests 8/8 and device-backend host tests 9/9 pass. The
CardputerQ BSP owns the spidev permission rule:
`modules/CardputerQ/99-cardputerq-spidev.rules` in the
`m5stack-linux-dtoverlays` BSP (installed to `/etc/udev/rules.d/` by
`make install-rules`), so new CardputerQ images grant `/dev/spidev2.0` to
group `gpio`; the app package no longer ships a spidev rule (its
`70-cap-lora-1262.rules` keeps only the upstream `ext_5v_out` LED line). After
changing rules, reload and trigger:
`udevadm control --reload-rules && udevadm trigger --action=add --sysname-match=spidev2.0`.

## Package

The executable is installed below `/usr/share/Cap-LoRa-1262/`. The package
installs its icon in APPLaunch's shared image directory and its desktop entry
under `/usr/share/APPLaunch/applications/`; these are the paths used by the
CardputerZero launcher for dynamic applications. Keeping only these launcher
integration files in APPLaunch preserves separation from the LoRa source and
executable.

When removing the legacy built-in LoRa page from APPLaunch, keep the
launcher's `lora` display-order token. The desktop entry uses `Name=LoRa`, and
that token keeps this external application in the same position as the former
built-in entry. Disable APPLaunch's `CONFIG_CP0_LVGL_INIT_LORA` (and its
RadioLib component if no other consumer remains) before deleting the shared
cp0 LoRa sources.

Build the CardputerZero `arm64` Debian package on an x86 Linux or WSL2 host with
the Docker wrapper:

```bash
./packaging/docker/package_deb.sh
```

The Docker packager downloads the CardputerZero BSP over HTTPS and verifies the
published SHA-256 for `v0.0.4`. For another BSP release, set both
`BSP_VERSION`/`BSP_URL` and its 64-character `BSP_SHA256` before running the
wrapper. An unverified archive is refused by default; only a trusted local
mirror should use `CAP_LORA_ALLOW_UNVERIFIED_BSP=1`.

To package natively on a CardputerZero instead, run:

```bash
./packaging/deb/package_deb.sh
```

The generated package is written to `dist/`:

```text
dist/m5cardputerzero-cap-lora-1262_<version>_m5stack1_arm64.deb
```

See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for dependency licenses.
