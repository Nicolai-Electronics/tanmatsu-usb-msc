# Tanmatsu USB mass-storage (MSC)

Turns a [Tanmatsu](https://docs.tanmatsu.cloud) badge into a USB MSC device. The device enumerates as a standard USB Full-Speed (USB 1.1) mass-storage (MSC) device on the host PC, exposing both the FAT filesystem on the internal flash as well as the SD card if inserted.

Note: this app was generated using Claude.

## How it works

The ESP32-P4 inside Tanmatsu has two USB controllers sharing one physical port:

- **USB Serial JTAG** — used for debug/flashing (default at boot)
- **USB OTG Full-Speed (1.1)** — used by this application

On startup the firmware switches the shared PHY from the JTAG controller to the OTG 1.1 controller (`USB_DEVICE` mode), then initialises [TinyUSB](https://github.com/hathach/tinyusb) as a MSC device.

## Building

```
make DEVICE=tanmatsu
```

Flash and monitor:

```
make flashmonitor DEVICE=tanmatsu PORT=/dev/ttyACM0
```

> **Note:** Once the firmware is running, the USB port enumerates as a disk drive and the JTAG console is no longer available over USB. Use a UART adapter for serial logs if needed.

## Leaving

Eject the drives on the computer. The app then closes them and returns to the launcher by itself, unless the computer still uses the other drive. An unmount alone does not end the app, because the computer may mount the drive again.

You can also press Esc or F1, or the power button on Tanmatsu. If the computer still uses a drive the app asks for a second press, and it does not leave while the computer is writing.

`make test` runs a test of this logic on a PC.

## License

The contents of this repository may be considered in the public domain or [CC0-1.0](https://creativecommons.org/publicdomain/zero/1.0) licensed at your disposal.

At Nicolai Electronics we love open source so we recommend licensing your work based on this template under terms of the [MIT license](https://opensource.org/license/mit).
