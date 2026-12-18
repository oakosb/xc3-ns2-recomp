# Controllers on Linux

Most pads are read through SDL's HIDAPI, which opens the gamepad interface's `/dev/hidraw` node read-write.
When that open fails, the failure is quiet and looks like a broken pad rather than a permission problem:

* the pad is still listed by udev, so SDL may still report it (`gamepad N added: "..." kind=...` in `nxrt.log`),
* but every read comes back empty: no buttons, nothing moves, and the **Steam Controller never leaves its
  keyboard/mouse "lizard" mode** (so the desktop cursor moves instead of the game),
* an 8BitDo, PS4/PS5 or Xbox pad in this state simply registers nothing.

## Fix: install the udev rules

```sh
sudo cp dev/udev/60-xc3-ns2-gamepads.rules /etc/udev/rules.d/
sudo udevadm control --reload-rules
sudo udevadm trigger --subsystem-match=hidraw
```

Then unplug and replug the pad. `TAG+="uaccess"` grants the logged-in user of the active seat access, the same
mechanism distributions use for sound and input devices, so no group membership or logout is needed.

Steam's own package installs rules that cover part of this (it is why a pad can work in one port and not
another); the file here covers Valve, Sony, Microsoft, Nintendo, 8BitDo, Logitech, Hori and PowerA.

## Checking what the runtime sees

`nxrt.log` now says, at start-up:

```
platform: gamepads on, 2 joystick(s), hidapi steam off
platform: joystick 5: "Steam Controller" gamepad=1 type=12
platform: joystick 6: "Sony Interactive Entertainment DualSense" gamepad=1 type=5
```

* `0 joystick(s)` with a pad plugged in: SDL cannot see it at all. If the line below it names the pad from
  `/sys/class/input`, the kernel has it but SDL could not open it (permissions, or an SDL built without libudev -
  which is what a distribution's SDL3 package can be).
* a joystick listed with `gamepad=0`: SDL sees the device but has no gamepad mapping for it. Map it with
  `SDL_GAMECONTROLLERCONFIG`, or report the name and VID:PID.

## Steam Controller specifics

The Steam Controller starts in lizard mode (keyboard/mouse) and only becomes a gamepad when a program sends it
the HID feature report that turns that off. SDL does that from its HIDAPI Steam driver, which is **opt-in**
here because 0.2.4 enabled it for everyone and broke other pads:

```ini
[play]
hidapi_steam = 1
```

With the udev rules above and that key set, `nxrt.log` should list the controller as a gamepad and buttons should
reach the game.

## Notes from real pads

**8BitDo Ultimate 2C (USB dongle, 2dc8:310a).** D-input works: the kernel exposes a joystick node and SDL maps it
(`gamepad 3 added: "8BitDo Ultimate 2C Wireless Controller" kind=Xbox`). In X-input mode this dongle did not
enumerate a joystick at all on Linux - it reported the device as `8BitDo IDLE` with only Keyboard and Mouse
interfaces, which is also what it does when no controller is linked. If a pad seems dead, check
`/sys/class/input/event*/device/name` first: Keyboard/Mouse entries mean the device is not in gamepad mode, and
no amount of udev or SDL work will change that.
