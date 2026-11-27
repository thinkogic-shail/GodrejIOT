# Build firmware files without a device

In VS Code, select the production `esp32dev` environment and click PlatformIO
Build (the checkmark), or run `pio run -e esp32dev`. No device connection is needed.
The post-build packaging step automatically creates these files:

| File in `.pio/build/esp32dev/` | Use | Flash address |
| --- | --- | --- |
| firmware.bin | Application update for an existing device with this project's partition layout | 0x10000 |
| firmware-factory.bin | Complete installation for a new/blank device | 0x0000 |
| firmware-manifest.json | File sizes, SHA-256 checksums, environment and flash addresses | Not flashed |

The script reads PlatformIO's actual flash images and addresses, merges the
bootloader, partition table, initial OTA data and application using the bundled
esptool, then verifies that every input is present at its expected offset.
It also runs on an unchanged build, so missing factory output is regenerated.
All environments inherit packaging, but bench/probe builds stay in their own
environment folders. Distribute `esp32dev` files for production machines.

For an existing-device update, share `firmware.bin`; flash only that file at its
manifest address and do not use Erase All. With the matching partition layout,
saved provisioning, connection settings and configuration remain in NVS.

For a new device, share `firmware-factory.bin`; flash it at 0x0000 using ESP32 mode
in Espressif Flash Download Tool. Provision the device after reboot.
The factory image contains blank padding through the NVS region: flashing it on
an existing device clears saved settings. Use the application-only image for
updates that must preserve those settings.

Build and packaging do not upload anything. Device connection is needed only
for flashing/testing. Generated files stay in the ignored `.pio` build directory.
