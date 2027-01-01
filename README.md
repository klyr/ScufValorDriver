# SCUF Valor driver for macOS

A kernel extension that makes the SCUF Valor wired controller (`1b1c:3a35`)
appear as an Xbox Wireless Controller (`045e:0b13`), with sticks, triggers,
rumble and the Share button. A headset plugged into the controller appears as a
sound output and a microphone. Includes `scuf`, a command-line tool to inspect
and test it.

## Warning

This is a kernel extension: a bug can crash your Mac or stop it from booting.
Use it at your own risk.

## Requirements

- Intel Mac (developed on macOS 14.7.6)
- Xcode Command Line Tools
- The kext is signed ad hoc, so macOS security must be relaxed to load it
  (developed with System Integrity Protection disabled)

## Install

    make
    sudo make install

Approve the extension in System Settings > Privacy & Security if asked, then
restart.

## Uninstall

    sudo make uninstall

If the Mac cannot boot, start in Recovery and delete
`Library/Extensions/ScufValorDriver.kext` from the data volume.

## Usage

    scuf details
    scuf test
    scuf rumble [strong] [weak]

## Headset

Plug the headset into the controller, wait about 5 seconds, then select "SCUF
Valor Headset" in System Settings > Sound > Output, and "SCUF Valor Microphone"
in Input. `scuf details` shows the state of the headset: `ready` means that the
sound output is available.

The microphone is only read while an app records. `Missing packets` in `scuf
details` counts the milliseconds without sound in the last recording.

## Xbox button

macOS may open Launchpad when the Xbox button is pressed. To turn that off for
all game controllers, then reconnect the controller:

    defaults write com.apple.GameController bluetoothPrefsMenuLongPressAction -integer 0

## Limitations

- The back paddles are remapped inside the controller and report as ordinary
  buttons.
- Only headsets that accept 48 kHz stereo are supported. The microphone must use
  24 kHz mono.
- Apple silicon is not supported.

## Credits

Parts of the controller protocol code are adapted from two Linux drivers. Thanks
to their authors and contributors:

- [xpad](https://github.com/torvalds/linux/blob/master/drivers/input/joystick/xpad.c),
  by Marko Friedemann and others
- [xone](https://github.com/medusalix/xone), by Severin von Wnuck-Lipinski and
  others

The full copyright notices are in `src/ScufValorDriver.cpp`.

## License

GPL-2.0-or-later, the same license as `xpad` and `xone`. See [LICENSE](LICENSE).

Not affiliated with or endorsed by SCUF, Corsair or Microsoft.
