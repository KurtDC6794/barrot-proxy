# barrot-proxy

A small Linux userspace fix for Bluetooth USB adapters with the Barrot BR8554
chip (USB ID `33fa:0010`, sold for example as the UGREEN BT5.4 adapter).

**Status: experimental.** See "What is tested" below.

## Symptoms

The adapter is detected, then keeps disconnecting and reconnecting:

```
Bluetooth: hci0: command 0x2041 tx timeout
Bluetooth: hci0: Opcode 0x2041 failed: -110
Bluetooth: hci0: start background scanning failed: -110
usb 1-4: USB disconnect, device number 28
```

Check your adapter with `lsusb -d 33fa:0010`.

## How it works

The adapter says it supports the Bluetooth LE "extended" scan and connect
commands, but stops answering when Linux uses them.

`barrot-proxy` takes the real adapter over (`HCI_CHANNEL_USER`), presents a
virtual one to Linux (`/dev/vhci`), and edits the adapter's replies:

- hides LE extended scan and extended create connection
- hides the LE Extended Advertising and LE Coded PHY features
- turns a "Controller Busy" error on LE Read Remote Features into success

Linux then uses the older commands. No kernel module is patched or rebuilt, and
kernel updates do not require rebuilding the proxy.

As a consequence, LE Coded PHY and LE extended advertising are not available.

## Requirements

- a kernel with `CONFIG_BT_HCIVHCI` (the `hci_vhci` module)
- systemd and udev
- a C compiler, make, and the BlueZ development headers
  (`bluez-libs` on Arch, `libbluetooth-dev` on Debian and Ubuntu)

## Install

```sh
make
make check          # offline tests, no adapter needed
sudo make install
```

Then unplug the adapter and plug it in again. Check it with:

```sh
systemctl status barrot-proxy
bluetoothctl list
journalctl -u barrot-proxy -b
```

## Uninstall

Unplug the adapter first, then run `sudo make uninstall`. Without the proxy the
adapter goes back to disconnecting.

## Troubleshooting

- The adapter stays off: check `rfkill list` for a soft block.
- `journalctl -u barrot-proxy` shows `WARNING: kernel sent extended command`:
  please open an issue with your kernel version.
- Captures made with `btmon` can contain your pairing keys. Do not attach them
  to public issues without removing those.

## What is tested

- Adapter `33fa:0010`, bcdDevice 88.91, Linux 7.3.9 (CachyOS)
- Xbox One controller (model 1708): pairing and input, in short manual sessions.

The "Controller Busy" edit is covered by the offline tests only; the error has
not occurred in a live run.

Not tested yet: long sessions with this version, automatic start, suspend and
resume, audio devices and headset microphones, `33fa:0012`, other
distributions.

On hot-plug, the Bluetooth daemon can occasionally reach the adapter before the
proxy does. If the adapter starts disconnecting, plug it in again.

## Credits

The three edits follow the analysis in
[omocatodico/btusb-barrot](https://github.com/omocatodico/btusb-barrot), which
fixes the same problem with a patched kernel driver, and whose author sent a
[patch series](https://github.com/bluez/bluetooth-next/pull/1035) upstream.
Once the kernel carries a complete fix, you no longer need this tool.

## License

GPL-2.0-or-later. See [LICENSE](LICENSE).
