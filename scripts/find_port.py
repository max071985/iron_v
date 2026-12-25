#!/usr/bin/env python3
"""Prints the serial port of the board for the Windows flash/monitor targets (needs pyserial).

The ESP32-C6 native USB-Serial-JTAG (303A:1001) is preferred, then the common USB-UART bridges
(CP210x, CH340, FTDI). Other ports (Bluetooth, modems) are never picked. Prints nothing if no
such port exists.
"""
import sys

ESPRESSIF_USB_JTAG = (0x303A, 0x1001)
UART_BRIDGE_VIDS = (0x10C4, 0x1A86, 0x0403)


def pick(ports):
    """The device name of the best candidate, or None."""
    found = sorted(((p.vid, p.pid) != ESPRESSIF_USB_JTAG, len(p.device), p.device)
                   for p in ports
                   if (p.vid, p.pid) == ESPRESSIF_USB_JTAG or p.vid in UART_BRIDGE_VIDS)
    return found[0][2] if found else None


def main():
    try:
        from serial.tools import list_ports
    except ImportError:
        print('find_port: pyserial is missing (pip install pyserial), or pass PORT=COMx', file=sys.stderr)
        return 1
    port = pick(list_ports.comports())
    if port:
        print(port)
    return 0


if __name__ == '__main__':
    sys.exit(main())
