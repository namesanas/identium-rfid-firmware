# Flashing the custom board's ESP32-C3

`switch_firmware.cmd` writes the WiFi firmware (`wifi_coprocessor`) to the
custom board's ESP32-C3 through a 3.3 V USB-to-serial adapter.

1. Wire CN11: pin 3 to the adapter's GND, pin 4 to its RX, pin 5 to its TX.
   Leave the adapter's VCC disconnected.
2. Unplug the board's power and fit **J2**.
3. Hold **RST (KEY1)**, plug the power back in, and keep holding.
4. Double-click `switch_firmware.cmd` and type the adapter's COM number, such as
   `14` for COM14. Enter picks COM14 when it is connected, or the only port there
   is. `R` looks again after you plug something in.
5. When it says **Finished and verified**, unplug the power, remove J2, release
   RST and plug the power back in.

The ESP32-C3 only checks J2 when it starts, so fit J2 before powering the board.
RST keeps the STM32 from resetting the ESP32-C3 while it is being flashed.

## Image

The tool writes `build_esp32c3/wifi_coprocessor_esp32c3_merged.bin` at `0x0`,
which also clears the settings stored on the ESP32-C3. The STM32 supplies the
WiFi settings again. Before flashing, the tool checks that the image is a
complete ESP32-C3 build and matches the latest `wifi_coprocessor.bin`. After a
rebuild, merge it again from an ESP-IDF terminal in `build_esp32c3`:

```powershell
python -m esptool --chip esp32c3 merge-bin -o wifi_coprocessor_esp32c3_merged.bin "@flash_args"
```

## Command line

```powershell
python Tools/switch_firmware.py --port COM14
```

`--dry-run` checks the image and shows the command without opening the port.
`--baud` changes the speed (115200 by default). If esptool is installed
elsewhere, pass `--python C:\path\to\its\python.exe`.

## Classic ESP32 images

This tool no longer flashes the classic bench ESP32. Its two full-flash images,
including the only backup of the original `mubr_handheld` firmware and settings,
are still in `firmware_images`. Keep that folder. To restore one over COM10, with
the STM32 PA15 -> ESP32 EN jumper disconnected:

```powershell
python -m esptool --chip esp32 -p COM10 -b 460800 write-flash --flash-mode keep --flash-freq keep --flash-size keep 0x0 firmware_images\mubr_handheld_v0.7.1_COM10_20261116_101734_4MB.bin
```
