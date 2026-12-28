<div align="center">

<img src="docs/img/banner.png" alt="HearBridge PS5">

**Bluetooth headphones for a jailbroken PS5: game and system audio, on the console chip or a USB dongle.**

Developed by **X-F1REBALL-X**

</div>

**HearBridge family:** [PS5](https://github.com/X-F1REBALL-X/HearBridge-PS5) · [PS4](https://github.com/X-F1REBALL-X/HearBridge-PS4) · [Browser](https://github.com/X-F1REBALL-X/HearBridge-Browser)

HearBridge PS5 is a payload (ELF) that plays your PS5's game and system audio on regular Bluetooth headphones, using the console's own Bluetooth or a USB stick. You control it from a web page served by the console.

<table align="center">
<tr>
<td><img src="docs/img/ui-1.4.3-home.png" alt="Home" width="440"></td>
<td><img src="docs/img/ui-1.4.3-headsets.png" alt="Headsets" width="440"></td>
</tr>
<tr>
<td><img src="docs/img/ui-1.4.3-sound.png" alt="Sound &amp; games" width="440"></td>
<td><img src="docs/img/ui-1.4.3-connection.png" alt="Connection" width="440"></td>
</tr>
</table>

## Highlights

- One file for every PS5 (Marvell/NXP or MediaTek Bluetooth).
- **USB Bluetooth adapters:** Realtek RTL8761BU (bundled firmware), CSR8510 and Barrot BR8554/BR8654 (33fa:0010, UGREEN CM748/CM749), plus the console chip.
- **LDAC** on headsets that support it (990 / 660 / 330 kbps, adaptive bitrate).
- **LHDC v5** on headsets that support it (48 kHz, adaptive bitrate).
- **AAC** on headsets that support it. Auto picks AAC over SBC when the headset offers it.
- **Adapter picker** in Settings with instant switching; one pairing shared across adapters.
- Headset connect and disconnect auto mode.
- Interface layout updates for TV use.
- Optional **ESP32-S3** or **ESP32-S2** board that shows up on the PS5 as USB headphones, so Tempest 3D Audio can turn on while HearBridge still sends the sound to your real Bluetooth headset.
- Side menu (Home, Headsets, Sound & games, Connection, Backup) that fits the TV with no scrolling, plus a phone layout with a bottom menu.
- Game profiles, battery percent, night mode and one-tap headset switching.
- Auto-reconnect on startup with a USB Bluetooth adapter, plus device renaming from the web UI.

## Install

1. Download **HearBridge-1.5.3.elf** from the [latest release](https://github.com/X-F1REBALL-X/HearBridge-PS5/releases/latest).
2. Send it to your ELF loader on port 9021.
3. Open **http://&lt;console-ip&gt;:6767** or the **HearBridge** tile, then pair your headphones in **Settings**.

Everything else, from features to troubleshooting, is in the **[guide](https://x-f1reball-x.github.io/HearBridge-PS5/)**.

## 3D Audio (USB Headphones)

When a USB headset or USB audio sink is selected as the PS5's audio output, HearBridge captures the PS5's Tempest 3D Audio stream from `uaudio0` (`bufsoft`) by itself. Nothing needs to be switched in HearBridge.

Any cheap ESP32-S3 board (DevKitC-1, SuperMini and others) or ESP32-S2 board (ESP32-S2 Mini) works once it is flashed with the sink firmware from `tools/esp32-sink`: `HearBridge_USB_Sink_ESP32S3.bin` or `HearBridge_USB_Sink_ESP32S2.bin`, flashed at offset `0x0`. Any USB audio adapter the PS5 lists as **USB Headphones** works too.

1. Flash the ESP32 board on its UART port, then plug its native USB port into the PS5.
2. In the PS5 **Settings > Sound > Audio Output**, pick **USB Headphones (PS5 Audio Sink)**.

Live Status shows **3D Audio (USB)** while the USB stream is active. If the USB device is unplugged, HearBridge falls back to **Stereo** on its own, and switches back to **3D Audio (USB)** when it is plugged in again.

Full build and flash notes are in `tools/esp32-sink`.

To flash an ESP32-S3 or ESP32-S2 straight from the browser, open the [guide and web flasher](https://x-f1reball-x.github.io/HearBridge-PS5/#sink) in Chrome or Edge on a computer. Connect the board through its UART port, press the flash button for your chip, and pick the serial port. The same section has the `.bin` files to download if you want to flash by hand at offset `0x0`.

## Internal chip vs USB dongle

The DualSense always uses the console's internal Bluetooth chip. If HearBridge streams audio over that same chip, the controller and the headphones share one radio. This can cause audio stutter, controller disconnects, and controllers that can't reconnect until a reboot.

**For gaming, use a USB Bluetooth dongle.** The controller stays on the internal chip and the headphones run on the dongle, so both stay stable.

The internal chip works fine without a controller, for example for media or Remote Play.

## USB Bluetooth adapter

Plug in a USB stick and HearBridge can use it instead of the console chip. The stick is not shared with the DualSense, so the controller keeps connecting normally while audio streams.

Supported sticks today:

- **Realtek RTL8761BU**, including rebadged sticks like TP-Link UB500 / UB600 and ASUS BT600. The chip is detected from the stick itself, not the USB id. Firmware is **bundled in the ELF** and written to `/data/hearbridge/firmware/` on start.
- **CSR8510**, works as a plain USB HCI adapter with no extra firmware.
- **Barrot BR8554/BR8654** (USB `33fa:0010`, e.g. UGREEN CM748/CM749), works as a plain USB HCI adapter with no extra firmware. Its BD_ADDR is cloned with vendor command `0xFC80` cmd `0x0005` followed by an HCI Reset (RAM only; rewritten at every bring-up).

Under **Settings → Details → Bluetooth adapter** pick **Auto**, **Console chip**, or a listed stick (for example Realtek / CSR). The change is saved to `/data/hearbridge/adapter` and Bluetooth restarts right away. Pairing is shared across adapters, so you do not have to pair the same headset again after switching.

You can still set the preference by hand with one line in `/data/hearbridge/adapter`:

```text
auto        # USB stick when present, else the console chip
internal    # always the console chip
usb         # always a USB adapter
ugen1.2     # one specific ugen node
```

### Realtek ROM-only adapters

Some Realtek sticks start in ROM mode and need a patch before they can scan. HearBridge uploads it the same way Linux `btrtl` does. For RTL8761BU the files are bundled:

```text
/data/hearbridge/firmware/rtl8761bu_fw.bin
/data/hearbridge/firmware/rtl8761bu_config.bin
```

Other Realtek USB parts the loader knows still need their blobs from
[`linux-firmware` `rtl_bt`](https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/tree/rtl_bt)
placed under `/data/hearbridge/firmware/`. Only RTL8761BU has been tested on hardware.

## Debug

An empty file `/data/hearbridge/hci_debug` turns on the HCI trace at `/api/hcilog` and raw HCI commands at `/api/hci`. They answer the console itself only (127.0.0.1 or the console's own address, so the PS5 browser works either way). Write `lan` in the file to reach them from another machine on your network too.

## Build

```sh
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk   # ps5-payload-sdk v0.50
make ps5      # dist/HearBridge-<version>.elf
make test
```

## Credits

- [ZiZc3](https://github.com/ZiZc3): MediaTek scan-pause, USB pipe fix, and HCI debug tool ([#6](https://github.com/X-F1REBALL-X/HearBridge-PS5/pull/6))
- [jamesst20](https://github.com/jamesst20): USB Bluetooth adapter path, Realtek ROM uploader, and chip detection ([#45](https://github.com/X-F1REBALL-X/HearBridge-PS5/pull/45), [#51](https://github.com/X-F1REBALL-X/HearBridge-PS5/pull/51))
- [keravyn-ops](https://github.com/keravyn-ops): SBC build fix for newer compilers ([#47](https://github.com/X-F1REBALL-X/HearBridge-PS5/pull/47))
- [Vampinity](https://github.com/Vampinity): USB 3D audio (`uaudio0`) research and initial idea ([#48](https://github.com/X-F1REBALL-X/HearBridge-PS5/issues/48), [#62](https://github.com/X-F1REBALL-X/HearBridge-PS5/pull/62))
- [nicolasjweber](https://github.com/nicolasjweber): deferred log rotation, saved device renaming, and USB auto-reconnect ([#64](https://github.com/X-F1REBALL-X/HearBridge-PS5/pull/64), [#65](https://github.com/X-F1REBALL-X/HearBridge-PS5/pull/65), [#66](https://github.com/X-F1REBALL-X/HearBridge-PS5/pull/66))
- [johnneerdael](https://github.com/johnneerdael): Sony LDAC and LHDC v5 codec support ([#69](https://github.com/X-F1REBALL-X/HearBridge-PS5/pull/69), [#70](https://github.com/X-F1REBALL-X/HearBridge-PS5/pull/70))
- [ZigZagBoi1](https://github.com/ZigZagBoi1): ps5-payload-sdk v0.50 for firmware 14.xx ([#83](https://github.com/X-F1REBALL-X/HearBridge-PS5/pull/83))

Third-party components:
- RTL8761BU firmware from [linux-firmware](https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/tree/rtl_bt) (`rtl_bt`, Realtek Semiconductor Corporation, [licence](assets/firmware/LICENCE.rtlwifi_firmware.txt)).
- LDAC encoder from [AOSP libldac](https://android.googlesource.com/platform/external/libldac) (Sony Corporation, Apache-2.0, `src/third_party/libldac/LICENSE` and `NOTICE`).
- LHDC v5 encoder in `src/third_party/lhdcv5/` (Apache-2.0, `LICENSE` and `NOTICE`).
- AAC-LC encoder from VisualOn vo-aacenc (Apache-2.0, `src/third_party/vo-aacenc/LICENSE` and `NOTICE`).

## License

GPL-3.0-or-later. See [LICENSE](LICENSE) and [NOTICE](NOTICE).

[Support the project on Ko-fi](https://ko-fi.com/xf1reballx). The project stays free and open source.
