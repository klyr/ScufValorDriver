# SCUF Valor driver for macOS

A kernel extension that makes the SCUF Valor wired controller (`1b1c:3a35`)
appear as an Xbox Wireless Controller (`045e:02e0`), with sticks, triggers and
rumble. Includes `scuf`, a command-line tool to inspect and test it.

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

## Xbox button

macOS may open Launchpad when the Xbox button is pressed. To turn that off for
all game controllers, then reconnect the controller:

    defaults write com.apple.GameController bluetoothPrefsMenuLongPressAction -integer 0

## Limitations

- The back paddles are remapped inside the controller and report as ordinary
  buttons.
- Apple silicon is not supported.

## Credits

The controller protocol follows the work of the Linux `xpad` and `xone` drivers.

Not affiliated with or endorsed by SCUF, Corsair or Microsoft.
