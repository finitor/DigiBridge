# DigiBridge

DigiBridge is an ESP32-S3 or ESP32-P4-ETH (preferred) network bridge that connects a PC to a **DigiRig Mobile** USB interface (CAT serial + bidirectional 48 kHz audio) on a conventional amateur radio over Wi-Fi or wired ethernet.  

There are 4 protocols explored here, each has their pros and cons:

**TCI (Transceiver Control Interface)** - works well but has limited rig control support

**Icom LAN (RS-BA1)** - aka IcomNet.  Better than TCI having more rig control support but requiries remapping Icom commands to your rig's equivalent.

**USBIP** - works but lacks good network failure handling such as loss of connection during transmit will not shut off the transmitter.

**HamLib NET** - CAT and 48KHz audio within hamlib - early beta.  This is likely the final answer but is in development.  For now it takes a modified build of WSJT-X 3.3.0 beta+ or newer.

In this project, the first radio (aka rig) is an Elecraft K3.

It allows hamlib, TCI-compatible or Icom LAN-compatible desktop software (such as SDR / digital-mode clients) to control radio frequency, mode, PTT, antenna/squelch/power/S-meter, and RX/TX audio over a local network without running USB cables to the shack PC.

This works for an Elecraft K3 today, with a `rig` console selector (`K3` / `RigTBD`) in place so additional radios can be added cleanly.

For LAN connected radios this project has little use.  For traditional analog interfaced radios, this allows a wireless interface with a local computer for use by programs that support TCI client functionality such as SDROxide (https://github.com/dividebysandwich/sdroxide).  That allows you to operate the radio from multiple locations without a normal computer nearby physically wired to the radio.

This is tested with SDROxide.  I plan to test with other client-enabled apps.

I have a related project https://github.com/K7MDL2/TCI-BLE-CI-V-Bridge that is a TCI client itself for the purpose of bridging a Xiegu GPA-100 HF amplifier via BLE (aka Bluetooth) to a TCI server enabled radio for band-following and PTT over BT and/or GPIO PTT.  It also provides optional Band and PTT breakout with configurable patterns with console and web page administration.  I may integrate the web and GPIO features in this project.  For now I have an external band decoder on my K3 radios handling things so I do not need it today.  It would be easy to add.  If you have a particular need, open an issue to request a feature idea.  There is also a Discussions area open.

This project was born from the desire to use sdroxide or WSJT-X with a pair of Elecraft K3 rigs on more than 1 computer. Since they are non-networked like most radios in existance today, using analog audio and RS232 interfaces, they are tied to a single computer.  I run the same programs on both Windows and Linux computers side-by-side for daily radio operating and for SDR app testing and development.  Hard to do if I have to keep switching radio hardware back and forth all day between multiple computers.  

So I built a TCI interface.  TCI has several controls limitations - it was built for SDRs were most everything is done in the app. IcomNet with mapping to the K3 was a better solution and was quick to add.  But now have to add more rig support and that will be time consuming, and likely result in high support for oddities that will certainly arise.  Look at hamlib history.  hamlib is working on network audio transport but it is not generally available today yet.

After letting the above experience soak in, I think I have a better path in mind.  

The released DigiBridge is an ESP32-S3 for TCI and Icom LAN bridge, primarily for a K3 and DigiRig. USB/IP and ESP32-P4 support works but does not handle transmit protections during conenction failures.  I currently have a Waveshare ESP32-P4-WIFI6-POE-ETH module near the radio connected to a DigiRig Mobile as before.  This converts analog and serial for many types of radios. The CPU board has USB OTG 2.0 support with a Type A USB socket and proper current limiting, a USB C programming/debugging connector, Wifi6, BLE 5, and wired ethernet for the most reliable connections with lowest latency.  The WiFi and BLE are offloaded on a ESP32-C6 module.  The P4 is also faster than the S3.  

````
PC application ↔ Ethernet ↔ DigiBridge ↔ USB ↔ DigiRig ↔ Radio
````

USBIP solution:
The goal is for Windows or Linux applications to use the DigiRig’s serial and audio interfaces as if they were connected locally. USB/IP would be user-selected and exclusive of the existing TCI/Icom LAN server modes. Retaining those servers is no longer a priority.  USB/IP should be native to most versions of Windows and Linux.  I got USBIP working well but has a difficult issue - how to stop a transmitter in TX mode during a loss of network connection, there is nothing on the radio side that is watching and knows how to talk to each specific radio model connected.

HamLib solution:
This will likely be the final solution.  It is hamlib's new NET interface that carries CAT over a network connection as before, but now also carries audio.  It is in development still but I have it working well so far with WSJT-X built from source with some local fixes.  I will be monitoring hamlib's NET progress and help along the way if I can.  In the meantime the IcomNet config is pretty good, you have to do a mapping between the Icom commands and your rigs equivalent, not that hard.

Rig-local features
- Band decoder: configurable per-band outputs for amplifiers, transverters, antenna switches and other equipment.
- PTT breakout: hardware PTT input from the radio routed to one or more configurable outputs. DigiRig RTS/DTR could also be a source when the PC software uses those lines.
- Band information: source still needs a decision. Passive CAT observation requires rig-specific parsing and configuration; an optional TCI client is possible but cannot be assumed available. Since only freyuency and PTT are needed, it is reasonable to build a parser that can snoop the USB coms and coer 95% of CAT-enabled radios as measured by hamlib rig coverage.
- GPA-100 BLE: a possible later addition, subject to confirming hardware and software support.
- Virtual USB/IP devices: a possible future way to expose GPIO or other functions to the PC, not yet designed or tested.

Operator controls, paddles and a MIDI console are better placed near the PC rather than on the radio-side bridge.

In summary, I see the next release of DigiBridge transitioning to hamlib NET and possibly retain the TCI server and add a TCI client, both would be configured options.  The details of each rig operation is left to the control program that already well understands each rig type.  It is possible to emulate USB HID relays and add MIDI if ever needed.  A USB powered hub can expand remote USB device coverage so you could plug in a USB HID relay board.

I am not affiliated with DigiRig, just a happy customer. DigiRig and DigiRig Mobile are products of [digirig.net](https://digirig.net/).

I am not affiliated with, endorsed by, or sponsored by Icom Incorporated (or Elecraft, Inc.). Icom, IC-705, CI-V, and RS-BA1 are trademarks or registered trademarks of Icom Incorporated; Elecraft and K3 are trademarks of Elecraft, Inc. All product names remain the property of their respective owners. DigiBridge's network and CAT protocol implementations are clean-room implementations following published programming guides and open protocol specifications.

---

## Features

- **HamLib NET**: early dev version of hamlib CAT control with added 48KHz audio for networked radios.  Testing on local built WSJT-X 3.3.0-bata13 only so far.
- **USB Host for DigiRig Mobile**: Hosts the DigiRig's internal USB hub, Silicon Labs CP210x CAT serial port, and 48 kHz USB Audio Class (UAC1) codec directly on the ESP32-S3 (or P4) native USB port (Core 1 pinned UAC driver with 10 ms isochronous URBs and PSRAM audio buffering).
- **TCI v1.9 Server (WebSocket TCP port `50001`)**:
  - 48 kHz stereo `float32` TCI receive and transmit audio streaming (single active client) backed by a 64-slot PSRAM ring buffer.
  - Elecraft K3 CAT frequency/mode readback and control, plus gated CAT PTT.
  - Half-duplex option to pause network RX audio during TCI-source TX.
  - Bounded TX buffering with automatic RX/unkey safeguards on audio stall (1500 ms), client disconnect, or control/output failure.
- **Icom LAN / RS-BA1 Server (UDP ports `50001` / `50002` / `50003`)**:
  - Emulates an Icom IC-705 (`0xA4`) over UDP with 48 kHz 16-bit mono LPCM audio (`768 kbps`, 4× lighter than TCI stereo float32) — ideal for AF-mode operation in SDRoxide.
  - Full CI-V ↔ Elecraft K3 CAT translation: VFO A/B (including 6-byte 10 GHz+ BCD), mode & DATA, PTT, RF power (`PC`), squelch (`SQ`), RF gain (`RG`), piecewise K30 S-meter (`SM`), `ANT1/2` (`AN`), `RX ANT` (`AR`), RIT, `TUNE`, split (`FT`), and preamp/attenuator (`PA`/`RA`).
  - Skips redundant K3 CAT writes when cached radio state already matches for fast PTT key-down.
  - Configurable username/password stored in NVS (`icom auth`; default `digibridge`/`digibridge`).
- **Live Protocol & Rig Profile Switching**:
  - Switch network protocol live (`proto tci`, `proto icom`, or `proto both`) without rebooting.
  - Select radio CAT profile live (`rig K3` or `rig RigTBD`), independent of the active network protocol.
- **Persistent NVS Configuration**:
  - Wi-Fi SSID/password, static IP or DHCP, BSSID pin, TX power ceiling/auto backoff, TCI port, protocol mode, rig profile, Icom LAN credentials, Web UI auth hash, and RX/TX audio levels are all saved in NVS and restored on boot.
  - Automatic Wi-Fi TX power management (starts at `14 dBm`, steps down `14 -> 11 -> 8 dBm` on close-range/power-rail stalls, and steps up to `20 dBm` if RSSI drops `<= -70 dBm`), saving the settled level to NVS.
- **Interactive Serial Console & LAN Web UI**: Built-in `help`, `status` rollup, `log`, `proto`, `rig`, `tci`, `icom`, `wifi`, `audio`, `web`, and `reboot` commands — accessible over USB serial or via a password-protected HTTP status/configuration web page (`http://<ip>/`).

> **Security & RF Safety Notice**
>
> - DigiBridge does **not** implement IQ streaming, authentication, or TLS encryption. Use only on a **trusted local network** — never expose port `50001` to the internet.
> - Software unkey/watchdog safeguards are **not** hardware interlocks. Keep RF transmission safely inhibited until your board, cabling, and audio levels are verified.

---

## Supported Hardware

| Hardware | Status | Notes |
| --- | --- | --- |
| **ESP32-P4-ETH variant** | Supported | Native USB host supplies current-limited host 5V |
| **ESP32-S3-DevKitC-1** (default) | Supported | Native USB host on `GPIO19`/`GPIO20`, console on `UART0` (`GPIO43`/`GPIO44`), 8 MB Octal PSRAM (N16R8) enabled for audio rings. No software host VBUS/mux GPIOs — supply host 5 V VBUS via the board's USB-OTG jumper or external supply. |
| **ESP32-S3-USB-OTG** | Supported | Uses onboard USB mux and current-limited host power GPIOs (`GPIO12`/`13`/`17`/`18`) and `partitions-otg.csv` (8 MB). **Do not apply `config/sdkconfig.otg` to a DevKitC-1.** |
| **DigiRig Mobile** | Supported | CP210x (`10c4:ea60`) CAT + C-Media UAC1 (`0d8c:013c`) 48 kHz audio. |
| **Elecraft K3** | Verified | 38400 8N1 CAT (`FA`, `MD`, `DT`, `TQ`, `TX`/`RX`, `PC`, `SQ`, `RG`, `SM`, `AN`, `AR`, `FT`, `PA`, `RA`, `RT`, `RO`, `SWT`). Other radios are not yet qualified (`RigTBD` placeholder available via `rig`). |

---

## Current Status

### Icom LAN (RS-BA1 / CI-V ↔ Elecraft K3 CAT)

| Feature | CI-V ↔ K3 CAT | Status | Notes |
| --- | --- | --- | --- |
| **VFO Frequency** | `0x03` / `0x05` ↔ `FA` | Working | 5-byte & 6-byte BCD (up to 10 GHz+); redundant writes skipped |
| **VFO A ↔ B** | SDRoxide / `0x05` | Working | Verified |
| **Mode & DATA** | `0x04` / `0x06`, `0x1A 06` ↔ `MD` / `DT` | Working | LSB/USB/AM/CW/FM/DATA-A; redundant writes skipped |
| **PTT** | `0x1C 00` ↔ `TX;` / `RX;` / `TQ;` | Working | Fast key-down + 40 ms `TQ;` fast-poll |
| **TUNE** | `0x1C 01` ↔ `SWH16;` / `RX;` | Working | Verified |
| **Drive (RF Power)** | `0x14 0A` ↔ `PC000`–`PC100` | Working | Redundant writes skipped (no key-down lag) |
| **Squelch** | `0x14 03` ↔ `SQ000`–`SQ255` | Working | Verified |
| **S-Meter** | `0x15 02` ↔ `SM;` | Working | Piecewise K30 scale (`0..6→0..120`, `6..15→120..241`) |
| **ANT 1 / ANT 2** | `0x12 00/01` ↔ `AN1;` / `AN2;` | Working | Verified |
| **RX ANT** | `0x12 xx 00/01` ↔ `AR0;` / `AR1;` | Working | Verified |
| **RIT** | `0x21` / SDRoxide | Working | Verified |
| **RX / TX Audio** | UDP `50003` (48 kHz mono LPCM) | Working | Clean at `14 dBm` (`underruns=0`, `complete_gaps=0`); survives `<15 s` Wi-Fi blips |
| **RF Gain** | `0x14 02` ↔ `RG000`–`RG255` | Implemented (untested) | Ready in firmware; not yet sent by SDRoxide |
| **Preamp / ATT** | `0x16 02` ↔ `PA`, `0x11` ↔ `RA` | Implemented (untested) | Ready in firmware; not yet sent by SDRoxide |
| **Split / Repeater Offset** | `0x0F` ↔ `FT0;` / `FT1;` | Handled in SDRoxide | SDRoxide disables rig split (`0x0F 00`) and retunes VFO A in software on key-down |
| **Mic Gain** | *(not sent by SDRoxide)* | Handled in SDRoxide | Scaled digitally in SDRoxide; K3 hardware `LINE IN` / `MIC` level remains fixed |
| **CTCSS Tone** | *(not sent by SDRoxide)* | Not working on K3 | SDRoxide injects 67–250 Hz into TX audio; K3's ~300 Hz FM HPF blocks it (set PL tone on K3) |
| **TX Meters (PO / SWR / ALC)** | `0x15 11` / `12` / `13` | Not yet implemented | Placeholder `0` replies; can be mapped to K3 TX meter commands |

### TCI v1.9 Server (WebSocket TCP `50001`)

| Feature | Status | Notes |
| --- | --- | --- |
| **RX / TX 48 kHz Stereo Audio** | Working | 64-slot PSRAM SPSC RX ring + Core 1 UAC 10 ms URBs (`underruns=0`, `dropped=0`) |
| **VFO A / Mode / DATA / PTT** | Working | Verified with SDRoxide (`144.390`, `14.074`, `7.074 MHz`, FT8 + repeater PTT) |

### Console & Web UI

| Command / Area | Status | Notes |
| --- | --- | --- |
| `status`, `help`, `log`, `reboot` | Working | Verified over USB serial and Web UI |
| `proto [tci\|icom\|both]` | Working | Live switch + NVS saved; Web UI dropdown auto-syncs from `/status` |
| `rig [K3\|RigTBD]` | Working | Live switch + NVS saved; independent of `proto`; Web UI dropdown included |
| `tci`, `tci port`, `tci disconnect` | Working | Verified |
| `icom`, `icom auth` | Working | Credentials saved in NVS (`icom auth` restricted to USB serial) |
| `wifi`, `wifi set`, `wifi ip`, `wifi clear` | Working | Verified |
| `wifi txpower <2-20\|auto>` | Working | `auto` starts at `14 dBm` (`14 -> 11 -> 8` on stalls; up to `20` if RSSI `<= -70 dBm`) |
| `wifi bssid <mac\|auto>` | Working | No-op when already `auto` or pinning the already-associated AP; always reconnects |
| `audio`, `audio rx`, `audio tx` | Working | Works even when TCI server is disabled (`proto icom`) |
| `web`, `web auth`, `web clear` | Working | Salted SHA-256 Basic Auth; `CONFIG_LWIP_MAX_SOCKETS=16` prevents `ENFILE (23)` |

---

## Pure-Network Client Connection Scenarios

DigiBridge requires **no USB cables to your shack PC** — all CAT control and 48 kHz RX/TX audio run over your LAN. Choose the topology that matches your software:

### 1. SDRoxide over Icom LAN UDP *(Recommended — Verified On-Air)*
- **DigiBridge**: `proto icom` or `proto both` (UDP `50001`/`50002`/`50003`, emulated IC-705 `0xA4`, default login `digibridge`/`digibridge` — change via USB serial `icom auth`).
- **SDRoxide**: Add an **Icom LAN (IC-705)** radio pointing to `<digibridge-ip>:50001`, set audio mode to **AF — the radio demodulates** (`48 kHz` mono LPCM = `768 kbps`, 4× lighter than TCI).
- **Best for**: Lowest Wi-Fi bandwidth and many most key K3 CAT controls (`ANT1/2`, `RX ANT`, `Squelch`, `Drive`, `S-meter`, `RIT`, `TUNE`, `PTT`).

### 2. SDRoxide over TCI v1.9 *(Verified On-Air)*
- **DigiBridge**: `proto tci` or `proto both` (WebSocket TCP `ws://<digibridge-ip>:50001/`).
- **SDRoxide**: Add a **TCI** radio pointing to `<digibridge-ip>:50001`.
- **Best for**: Direct TCI compatibility (48 kHz stereo `float32` audio + VFO/mode/DATA/PTT).

### 3. WSJT-X Improved / JTDX via SDRoxide Built-in TCI Server *(Zero Virtual Cables — Verified On-Air)*
- **Path**: `WSJT-X Improved (TCI)` → `SDRoxide (127.0.0.1:50001)` → `Icom LAN UDP` → `DigiBridge` → `K3`.
- **SDRoxide**: Connect to DigiBridge over **Icom LAN**, then enable **Settings → Servers → Built-in TCI server** (`127.0.0.1:50001`, **Allow clients to transmit**).
- **WSJT-X Improved / JTDX**: Set **Rig** = `TCI Client`, **Network Server** = `127.0.0.1:50001`, **PTT Method** = `CAT` (or `TCI`), **Split** = `Fake It`, and **Audio Input/Output** = `TCI Audio`.
- **Best for**: Running digital modes alongside SDRoxide's full radio UI with zero virtual audio cables and lightweight UDP over Wi-Fi. *(Verified with on-air 40 m FT8 QSOs.)*

### 4. WSJT-X Improved / JTDX Direct to DigiBridge via TCI
- **Path**: `WSJT-X Improved (TCI)` → `DigiBridge (<digibridge-ip>:50001)` → `K3`.
- **DigiBridge**: `proto tci` or `proto both`.
- **WSJT-X Improved / JTDX**: Same `TCI Client` + `TCI Audio` settings, pointed directly at `<digibridge-ip>:50001` (no SDRoxide needed).

### 5. Standard WSJT-X / fldigi / Hamlib Apps via SDRoxide `rigctld` + Virtual Audio
- **Path**: `WSJT-X (Hamlib NET rigctl)` → `SDRoxide (127.0.0.1:4532)` → `Icom LAN UDP` → `DigiBridge` → `K3`.
- **SDRoxide**: Enable **Settings → Servers → Hamlib rigctld server** (`127.0.0.1:4532`, **Allow clients to transmit**).
- **WSJT-X**: Set **Rig** = `Hamlib NET rigctl`, **Network Server** = `127.0.0.1:4532`, **PTT Method** = `CAT`, and route RX/TX audio through 48 kHz virtual audio cables (e.g., VB-Audio Cable A/B).
- *(Note: DigiBridge does not speak Hamlib `rigctld` directly — pointing Hamlib straight at `<digibridge-ip>:50001` will not work.)*

### 6. wfview / Icom RS-BA1 over Icom LAN UDP *(Expected Compatible — Untested)*
- DigiBridge implements the standard Icom LAN (RS-BA1) 3-port UDP protocol (`50001`/`50002`/`50003`, CI-V `0xA4`, 48 kHz 16-bit mono LPCM) with Icom's passcode login.
- **wfview** and **Icom RS-BA1** are expected to connect using `<digibridge-ip>`, port `50001`, and your `icom auth` credentials (not yet bench-verified). On the PC side, wfview can also expose Hamlib `rigctld` and virtual audio to other amateur radio apps.

---

## Quick Start

### Flash Prebuilt Firmware (No Build Tools Needed)

Prebuilt **ESP32-S3-DevKitC-1** binaries (TCI v1.9 + Icom LAN + Elecraft K3 CAT + Web UI) are included in [firmware/esp32s3-devkitc1/](firmware/esp32s3-devkitc1/README.md):

- **Browser (no install)**: Open [Espressif esptool-js](https://espressif.github.io/esptool-js/) in Chrome/Edge, connect to the board's **USB-UART** port, and flash `firmware/esp32s3-devkitc1/digibridge-devkitc1-merged.bin` at offset **`0x0`** (or `digibridge.bin` at **`0x10000`** to update an existing board without erasing NVS).
- **Command line (`pip install esptool`)**:

  ```bash
  # First-time flash (all-in-one merged image)
  esptool --chip esp32s3 -p COM56 -b 460800 write-flash --flash-mode dio --flash-freq 80m --flash-size 8MB 0x0 firmware/esp32s3-devkitc1/digibridge-devkitc1-merged.bin

  # Firmware update only (preserves saved NVS Wi-Fi, audio, and auth settings)
  esptool --chip esp32s3 -p COM56 -b 460800 write-flash --flash-mode dio --flash-freq 80m --flash-size 8MB 0x10000 firmware/esp32s3-devkitc1/digibridge.bin
  ```

  See [firmware/esp32s3-devkitc1/README.md](firmware/esp32s3-devkitc1/README.md) for full details and SHA-256 checksums. After flashing, open a **115200 8N1** serial terminal on the USB-UART port and follow **Steps 3–4** under **Flash & First Boot** below.

---

### Building from Source — Prerequisites

- **ESP-IDF v6.1** (target: `esp32s3`)
- VS Code with the Espressif ESP-IDF extension, or an ESP-IDF v6.1 shell (`idf.py`)

### Build with `idf.py` (CLI)

1. Set the target (first time only):

   ```bash
   idf.py set-target esp32s3
   ```

2. Build using the board and feature overlays in [config/](config):

   - **ESP32-S3-DevKitC-1 — full TCI RX + TX + CAT** (recommended):

     ```bash
     idf.py -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;config/sdkconfig.devkitc1;config/sdkconfig.tci-rx;config/sdkconfig.tci-tx;config/sdkconfig.psram-net" build
     ```

   - **ESP32-S3-USB-OTG — full TCI RX + TX + CAT**:

     ```bash
     idf.py -B build-otg -D SDKCONFIG=build-otg/sdkconfig -D "SDKCONFIG_DEFAULTS=sdkconfig.defaults;config/sdkconfig.otg;config/sdkconfig.tci-rx;config/sdkconfig.tci-tx" build
     ```

   - **Receive-only TCI**: omit `config/sdkconfig.tci-tx`.
   - **TCI RX + CAT tuning/mode without PTT/TX audio**: replace `config/sdkconfig.tci-tx` with `config/sdkconfig.tci-control`.

   > **Note**: `SDKCONFIG_DEFAULTS` is only applied when generating a new `sdkconfig`. Delete `sdkconfig` (or use a fresh `-B <build-dir> -D SDKCONFIG=<build-dir>/sdkconfig`) when switching profiles. If your DevKitC-1 module has 8 MB flash instead of 16 MB, set **Serial flasher config -> Flash size** to `8 MB` in `idf.py menuconfig` (`partitions.csv` fits in both 8 MB and 16 MB).

3. Optional interactive configuration:

   ```bash
   idf.py menuconfig
   ```

   Normal user settings are under **DigiBridge** (**Target board**, TCI RX/TX audio, Icom LAN server, CAT frequency/mode control, CAT PTT, half-duplex RX mute). Retained bench tests and instrumentation are under **DigiBridge -> Diagnostics**.

### Build with VS Code (ESP-IDF Extension)

1. Open the repository folder in VS Code with ESP-IDF v6.1 configured (select `idf.port` for your board, e.g. `COM56`). Using the default `build/` directory and root `sdkconfig` works out of the box once `sdkconfig` is generated.
2. *(Optional)* To keep an isolated build directory/profile (for example when switching between DevKitC-1 and USB-OTG), add these overrides to `.vscode/settings.json` (applied when generating a new `sdkconfig`; `CONFIG_DIGIBRIDGE_ICOM_LAN` is enabled by default):

   ```json
   {
       "idf.port": "COM56",
       "idf.buildPath": "build-tci",
       "idf.sdkconfigFilePath": "build-tci/sdkconfig",
       "idf.sdkconfigDefaults": [
           "sdkconfig.defaults",
           "config/sdkconfig.devkitc1",
           "config/sdkconfig.tci-rx",
           "config/sdkconfig.tci-tx"
       ]
   }
   ```

3. Run **ESP-IDF: SDK Configuration Editor (menuconfig)** if you want to change board or feature options, then run **ESP-IDF: Build your project**, **ESP-IDF: Flash your project**, and **ESP-IDF: Monitor your device**.

### Flash & First Boot

1. Connect the board's **USB-UART** port to your PC for flashing and console monitoring, and connect the **DigiRig Mobile** to the ESP32-S3 **native USB** port.
2. First-time flash (writes bootloader, partition table, and app):

   ```bash
   idf.py -p <PORT> flash monitor
   ```

   Subsequent firmware updates (preserves saved NVS Wi-Fi/audio settings):

   ```bash
   idf.py -p <PORT> app-flash monitor
   ```

3. On first boot, enter your Wi-Fi SSID and password when prompted (password is not echoed). Credentials are saved to NVS and restored automatically on future boots. If Wi-Fi fails to connect within 15 seconds on boot, the console automatically prompts for new credentials.
4. Configure local credentials over the **USB serial console** (both are refused over HTTP and saved to NVS):
   - **Icom LAN login**: Run `icom auth` to change the default `digibridge` / `digibridge` username and password (1–16 chars; password is not echoed).
   - **LAN Web UI login**: Run `web auth` to set a username and password (stored as a salted SHA-256 hash) and unlock `http://<ip>/`.

---

## Serial Console Commands

Once booted, the console displays a `>` prompt. Run `log off` or `log error` if you want to prevent periodic logs from scrolling menus off screen.

| Command | Description |
| --- | --- |
| `help` / `?` | Show all available console commands. |
| `status` | Print a rolled-up snapshot of board, uptime, heap, log level, protocol, rig profile, Wi-Fi, TCI, Icom LAN, and audio RX/TX state. |
| `log [off\|error\|warn\|tci\|info]` | Show or set background log output (`tci` shows `tci_rx` stats plus warnings/errors). |
| `proto [tci\|icom\|both]` | Show or switch the active network protocol live and save to NVS (default: `icom`; `icom-net`/`icomnet`/`icom-lan` accepted as aliases for `icom`). |
| `rig [K3\|RigTBD]` | Show or switch the radio CAT profile live and save to NVS (independent of `proto`). |
| `tci` | Show TCI server endpoint, connected client `IP:port`, streaming state, and K3 VFO A. |
| `tci port <1-65535\|default>` | Set and save the TCI server port in NVS (`default` = `50001`) and restart the server live. |
| `tci disconnect` | Immediately disconnect the currently connected TCI client. |
| `icom` | Show Icom LAN (IC-705 `0xA4`) UDP server status, username, connected client, audio streaming, and TX state. |
| `icom auth` | **USB serial console only.** Set and save the Icom LAN username and un-echoed password in NVS (default `digibridge`/`digibridge`). |
| `wifi` | Show associated SSID, BSSID, channel, RSSI, IPv4 (`static` or `DHCP`), and Wi-Fi TX power mode/limit. |
| `wifi set` | **USB serial console only.** Prompt for new Wi-Fi SSID and un-echoed password, save to NVS, and reconnect live without rebooting. |
| `wifi ip <ip> [mask] [gw]` | Set and save a static IPv4 address in NVS (omitted `mask`/`gw` inherit current values or `/24` + `.1`). |
| `wifi ip dhcp` | Switch back to DHCP and save in NVS. |
| `wifi bssid <mac\|auto>` | Pin and save a specific AP BSSID (`aa:bb:cc:dd:ee:ff`) in NVS, or return to `auto`. |
| `wifi txpower <2-20\|auto>` | Pin and save Wi-Fi max TX power in dBm (`2-20`), or enable automatic close-range backoff (`auto`); `wifi tx` is an alias. |
| `wifi clear` | **USB serial console only.** Erase saved Wi-Fi SSID and password from NVS (next reboot will prompt). |
| `audio` | Show RX software attenuation and TX USB codec state (dB, mute, range). |
| `audio rx <0-100>` | Set and save software RX attenuation (`0` = mute, `100` = unity). |
| `audio tx <0-100>` | Set and save USB codec TX volume (`0` = mute, `1-100` = quantized codec dB range). Must be run while TX is idle. |
| `web` | Show Web UI login status (configured username or locked). |
| `web auth` | **USB serial console only.** Set initial Web UI username/password or reset password (stored as a salted SHA-256 hash in NVS). |
| `web clear` | **USB serial console only.** Erase Web UI login credentials and lock the web server. |
| `reboot` | Safely stop TX and restart DigiBridge. |

### LAN Web UI (`http://<ip>/`)

When `CONFIG_DIGIBRIDGE_WEB_UI` is enabled (on by default in `DigiBridge -> Enable LAN web status and config UI`, port `80`), DigiBridge runs a lightweight, lower-priority HTTP server separate from the TCI WebSocket server (`50001`).

- **Initial login setup (USB serial console only)**: The web UI is **locked (`403 Forbidden`)** until you run `web auth` on the USB serial console to set a username and password. Both initial setup and password resets are restricted strictly to the USB serial console (`web auth` and `web clear` are refused over HTTP).
- Once configured, open `http://<device-ip>/` in a browser on your LAN and sign in with your username and password (HTTP Basic Auth) to view live auto-refreshing status, adjust audio/Wi-Fi/TCI settings, or run console commands without a USB serial cable attached.

---

## Troubleshooting

### TCI RX audio formats and slow Wi-Fi links

RX audio is 48 kHz float32 stereo (about 3.1 Mbit/s) unless the client asks for less with `audio_stream_sample_type:int16;` and/or `audio_stream_channels:1;` (int16 mono is about 0.8 Mbit/s). WSJT-X and JTDX never ask and assume float32 stereo, so they need the better link. The choice lasts for one connection. On boards with PSRAM, `config/sdkconfig.psram-net` enlarges the TCP send buffer to keep more audio moving when Wi-Fi delays rise.

### TCI audio dropouts on mesh Wi-Fi (`wifi bssid`)

If `status` or `TCI interval` shows periodic 1–2 second `send max` spikes or weaker-than-expected RSSI, the ESP32-S3 may have associated with a distant mesh satellite instead of the nearest 2.4 GHz access point:

1. Run `wifi` to see the current AP `BSSID`, channel, and `RSSI`.
2. Pin the board to your nearest 2.4 GHz AP's BSSID (saved in NVS across reboots):

   ```text
   wifi bssid aa:bb:cc:dd:ee:ff
   ```

3. For best results on mesh routers, also disable mesh steering for the board's MAC address and pin it to the nearby 2.4 GHz node in the router UI.
4. To undo BSSID pinning and allow automatic AP selection again:

   ```text
   wifi bssid auto
   ```

### Sustained packet loss at strong RSSI (`wifi txpower auto`)

On boards sharing a single USB 5 V rail between the ESP32-S3 and DigiRig Mobile (such as an ESP32-S3-DevKitC-1 with a bridged USB-OTG jumper) or operating very close to an AP, `20 dBm` Wi-Fi TX bursts can cause sustained TCP stalls (`send avg >= 50 ms` with heavy packet drops):

- **Automatic mode (default)**: `wifi txpower auto` starts at `14 dBm`, steps down `14 -> 11 -> 8 dBm` whenever `RSSI >= -65 dBm`, dropped frames exceed 20%, and `send avg >= 50 ms`, and steps up to `20 dBm` if RSSI drops `<= -70 dBm`. Settled levels are saved to NVS and reused automatically on future boots.
- **Re-run auto discovery**: Run `wifi txpower auto` to clear the saved level, reset to `14 dBm`, and re-discover the best level for a new location.
- **Manual override**: Run `wifi txpower 11` (or any integer `2`–`20` dBm) to pin and save a fixed TX ceiling.

### Brief `K3 reported TX/pseudo-TX ON (TQ)` on client disconnect

When a TCI client disconnects or resets (`errno=104`), DigiBridge unconditionally sends a safety `RX;` CAT command. On an Elecraft K3 that is already idle in RX, the radio can briefly reply `TQ1;` (its "pseudo-TX" state) for ~600–700 ms before returning to `TQ0;` (`TX/pseudo-TX OFF`) without actually keying or transmitting. This is normal K3 behavior and harmless.

---

## Libraries, Components, and Licenses

### Firmware Dependencies (Compiled into Image)

| Library / Component | Version (Locked) | Source | License | Purpose |
| --- | --- | --- | --- | --- |
| **ESP-IDF** (`esp_driver_gpio`, `esp_driver_uart`, `esp_timer`, `esp_wifi`, `esp_event`, `esp_netif`, `nvs_flash`, `esp_http_server`) | `6.1.0` (`>=6.1`) | Espressif ESP-IDF | Apache-2.0 *(includes FreeRTOS: MIT; lwIP: BSD-3-Clause; Wi-Fi/PHY binaries: Espressif proprietary)* | Core RTOS, Wi-Fi, TCP/IP, HTTP/WebSocket server, NVS, UART/GPIO drivers |
| **`espressif/usb_host_cdc_acm`** | `2.4.1` (`^2`) | ESP Component Registry | Apache-2.0 | USB CDC-ACM host class driver |
| **`espressif/usb_host_cp210x_vcp`** | `2.2.0` (`^2`) | ESP Component Registry | Apache-2.0 | Silicon Labs CP210x USB-UART driver for DigiRig CAT |
| **`espressif/usb_host_vcp`** | `1.0.0~6` (`^1`) | ESP Component Registry | Apache-2.0 | C++ Virtual COM Port wrapper for USB serial |
| **`espressif/usb_host_uac`** | `1.5.1` (`1.5.1`) | ESP Component Registry | Apache-2.0 | USB Audio Class 1.0 host driver for DigiRig audio |
| **`espressif/usb`** *(transitive)* | `1.6.1` | ESP Component Registry | Apache-2.0 | ESP32-S3 USB Host Library and HCD |
| **`espressif/cmake_utilities`** *(transitive)* | `0.5.3` | ESP Component Registry | Apache-2.0 | CMake build helpers required by `usb_host_uac` |

### Optional Host Diagnostic Tools (`diagnostics/requirements.txt`, Not in Firmware)

| Library | Source | License | Purpose |
| --- | --- | --- | --- |
| **`numpy`** | PyPI | BSD-3-Clause | Audio/IQ/timing analysis in `diagnostics/host/` |
| **`websockets`** | PyPI | BSD-3-Clause | Async TCI WebSocket client for host test scripts |
| **`pyserial`** | PyPI | BSD-3-Clause | Serial port access for host diagnostic scripts |
| **`sounddevice`** | PyPI | MIT *(wraps PortAudio: MIT)* | Optional host audio capture/playback utilities |

> Protocols implemented natively in this repository (no third-party code copied): **TCI v1.9** (WebSocket text/binary), **Icom LAN (RS-BA1) / CI-V**, and **Elecraft K3 CAT**.

---

## Repository Layout

| Path | Description |
| --- | --- |
| [firmware/](firmware/esp32s3-devkitc1/README.md) | Prebuilt flashable binaries (`digibridge-devkitc1-merged.bin`, `digibridge.bin`, bootloader/partition images, `SHA256SUMS.txt`) and flashing instructions |
| [main/](main) | Firmware source (`main.cpp`, `board_config.h`, `tci_rx.cpp`, `tci_control.h`, `icom_lan.h`, `icom_lan.cpp`, `web_ui.h`, `web_ui.cpp`, `audio_capture.cpp`, `Kconfig.projbuild`) |
| [config/](config) | Board (`sdkconfig.devkitc1`, `sdkconfig.otg`) and application (`sdkconfig.tci-rx`, `sdkconfig.tci-control`, `sdkconfig.tci-tx`) overlays |
| [diagnostics/](diagnostics/README.md) | Retained bench diagnostics, USB timing instrumentation, Kconfig (`DigiBridge -> Diagnostics`), offline unit tests, and host tools |
| [docs/development.md](docs/development.md) | Engineering changelog, validation records, hardware notes, and bench measurements |

---

## License

DigiBridge is licensed under the **GNU General Public License v3.0 or later (`GPL-3.0-or-later`)** — see [LICENSE](LICENSE) for full terms. Third-party ESP-IDF components (Apache-2.0, MIT, BSD-3-Clause) and host tools remain under their respective GPLv3-compatible licenses listed above, and Espressif's platform Wi-Fi/PHY libraries are linked as system libraries of ESP-IDF.
