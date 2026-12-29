# RT3290-wifi-on-macOS-Tahoe
Open-source macOS kernel extension (IOEthernetController) and menu bar Wi-Fi utility for Ralink / MediaTek RT3290 PCIe cards. Tested on macOS Tahoe (26).
# RT3290-macOS

An open-source macOS kernel extension (`RT3290Scan.kext`) and companion menu bar application (`RT3290 WiFi.app`) for **Ralink / MediaTek RT3290** PCIe Wi-Fi cards.

> **⚠️ Compatibility Notice:** Currently developed and tested exclusively on **macOS Tahoe (26.x)**. Earlier versions of macOS (Sequoia, Sonoma, Ventura, etc.) are untested. Feedback, kernel panics, and test logs from other macOS versions are welcome via GitHub Issues!

---

## Features & Current Status (v0.9 Alpha)

* **Architecture:** Exposes the RT3290 PCIe card to macOS as a standard Ethernet interface (`IOEthernetController` / `enX`), bypassing private `IO80211Family` kernel APIs.
* **Wireless Standards:** Supports **802.11g** and **802.11n** (20 MHz channel width, Short GI, single-stream MCS 0–7, A-MSDU frame unpacking).
* **Security:** WPA2-PSK (AES-CCMP) 4-way handshake and per-TID QoS replay protection.
* **Userspace Companion (`RT3290 WiFi.app`):** Menu bar utility for scanning nearby SSIDs and authenticating networks.

### Known Issues & Limitations
* **"No Networks" Scan Glitch:** Occasionally, `RT3290 WiFi.app` may glitch out and display **"No Networks"** during a scan. Triggering a fresh scan, quitting and reopening `RT3290 WiFi.app`, or rebooting usually restores normal scanning.
* **No Native AirPort UI:** Because macOS sees the adapter as a wired Ethernet interface, the native macOS Wi-Fi menu bar icon will not control it—use `RT3290 WiFi.app` instead.
* **Apple Continuity Features:** AirDrop, Apple Watch Unlock, Handoff, and Wi-Fi Location Services are not supported.
* **Bluetooth:** The Bluetooth controller on RT3290 combo cards is not currently handled by this kext.
* **802.11n Stage 1:** Currently limited to 20 MHz channels without TX A-MPDU aggregation.

---

## Repository Structure

```text
RT3290-macOS/
├── RT3290Scan/          # Kernel extension source (RT3290Scan.cpp, rt2860reg.h, wpa.h, aes.h, firmware.h, build.sh)
└── RT3290WiFi/          # Menu bar companion app source
```

---

## Installation (Pre-Built Binaries)

1. Download **`RT3290Scan.kext.zip`** and **`RT3290 WiFi.app.zip`** from the [Releases](../../releases) page and unzip them.
2. Copy `RT3290Scan.kext` into your EFI's `EFI/OC/Kexts/` folder.
3. Add `RT3290Scan.kext` to your OpenCore `config.plist` under **`Kernel -> Add`**.
4. **SIP & Secure Boot (Unsigned Kext):**
   * Because `RT3290Scan.kext` is unsigned, set `Misc -> Security -> SecureBootModel` to `Disabled` in OpenCore.
   * Disable kext signing enforcement in SIP (`csr-active-config` = `03080000` or `030A0000` depending on your Tahoe setup).
5. *(Optional for iMessage / App Store)* If your machine has no built-in Ethernet port (`en0`), inject `built-in` = `01000000` under `DeviceProperties` for your RT3290 PCI path so macOS treats it as `en0`.
6. Reboot, move **`RT3290 WiFi.app`** to `/Applications`, and launch it to scan and connect to your Wi-Fi network.

---

## Troubleshooting

* **`RT3290 WiFi.app` shows "No Networks":**
  1. Wait a few seconds and trigger a rescan from the menu bar app.
  2. Quit `RT3290 WiFi.app` completely and relaunch it.
  3. Check `ioreg -l | grep RT3290Scan` in Terminal to verify the kext is still attached to the PCIe card (sleep/wake cycles may temporarily stall radio scanning). If it remains stuck, reboot.

---

## Building from Source

### Prerequisites
* Xcode or Apple Command Line Tools (`xcode-select --install`)
* macOS SDK matching your target kernel

### Build the Kext
```bash
cd RT3290Scan
chmod +x build.sh
./build.sh
```
Replace your existing `RT3290Scan.kext` in `EFI/OC/Kexts/` with the newly built kext and reboot.

---

## Credits & Licensing

* **License:** Licensed under the [BSD 2-Clause License](LICENSE).
* **Hardware Registers & Reference:** Based on open-source Ralink RT2860/RT3290 documentation and BSD/Linux driver references (`ral(4)` / `rt2800pci`).
* **Firmware (`firmware.h`):** Contains embedded Ralink/MediaTek RT3290 microcontroller firmware (`rt3290.bin`), which remains the property of MediaTek Inc. / Ralink Technology Corp.
