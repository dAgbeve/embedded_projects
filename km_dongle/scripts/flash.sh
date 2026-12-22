#!/bin/sh
# Package a hex file and send it to the dongle's bootloader.
# Usage: scripts/flash.sh <path/to/zephyr.hex>
set -eu

hex=$1
zip=${hex%.hex}.zip

port=$(ls /dev/serial/by-id/*Open_DFU_Bootloader* 2>/dev/null | head -n 1)
if [ -z "$port" ]; then
        echo "Dongle is not in the bootloader. Press RESET and try again." >&2
        exit 1
fi

nrfutil nrf5sdk-tools pkg generate --hw-version 52 --sd-req=0x00 \
        --application "$hex" --application-version 1 "$zip"
nrfutil nrf5sdk-tools dfu usb-serial -pkg "$zip" -p "$port"
