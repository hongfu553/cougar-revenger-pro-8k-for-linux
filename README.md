# cougar-revenger-pro-8k-for-linux

Linux battery support for the **COUGAR Revenger Pro 8K** wireless mouse on its
2.4 GHz dongle (USB `3554:f517`). A small HID kernel driver registers the mouse
battery under `/sys/class/power_supply/`, so UPower and the desktop's power
settings can show its level and charging state.

Unofficial project, not affiliated with or endorsed by COUGAR. Developed on
Ubuntu with kernel 7.0.

## Install

```bash
sudo apt install dkms build-essential linux-headers-$(uname -r)
cd driver
sudo ./install.sh
```

The module is managed by DKMS and rebuilt on kernel updates. The pointer may
freeze for about a second while the driver takes over the dongle.

With Secure Boot enabled, the DKMS signing key must be enrolled once. The
installer tells you what to do if it is not.

Check the result:

```bash
upower -d | grep -A15 -i cougar
```

Uninstall with `sudo ./install.sh uninstall`.

## Module parameters

| Parameter | Default | Meaning |
|---|---|---|
| `poll_interval` | `30` | Seconds between battery queries (5–3600) |
| `smooth` | `Y` | Limit changes of the reported percentage to about 1 % per minute, hiding the jump when the charger is plugged or unplugged |

For example, to make a setting permanent:

```bash
echo "options hid-cougar-revenger smooth=N" | sudo tee /etc/modprobe.d/cougar-revenger.conf
```

While the mouse is asleep or off, the battery is reported as not present and
keeps its last known percentage.

## Files

| Path | Purpose |
|---|---|
| `driver/` | Kernel driver, DKMS files and installer |
| `driver/71-cougar-revenger-upower.rules` | Makes UPower show the device as a mouse, not a keyboard (installed by `install.sh`) |
| `test_battery.py` | Reads the battery directly through hidraw, without the driver |
| `70-cougar-revenger.rules` | Optional: lets the logged-in user run `test_battery.py` without root |
| `PROTOCOL.md` | Notes on the HID protocol |

## License

See [LICENSE](LICENSE). The kernel driver is GPL-2.0-or-later.
