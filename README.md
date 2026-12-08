# RenkuMobileOS

RenkuOS (Haiku) running on the iPhone X (D221, A11 / T8015): a touch home
screen, Wi-Fi, Bluetooth audio, the speaker, the side and volume buttons,
and R World Radio. It boots tethered and runs from RAM; iOS on the phone
stays untouched, and a reboot brings the phone back to iOS.

English · [한국어](README.ko.md)

<p>
<img src="docs/screenshots/home.png" width="200" alt="Home screen">
<img src="docs/screenshots/quick-settings.png" width="200" alt="Quick settings">
<img src="docs/screenshots/radio.png" width="200" alt="R World Radio">
<img src="docs/screenshots/locale.png" width="200" alt="Locale settings">
</p>

Home screen and apps, quick settings pulled down from the status bar,
R World Radio, and Locale settings. The network name is masked in the
quick settings screenshot.

## Tested devices

- iPhone X (with palera1n)

It has not been tested on any other device.

## Install

One command, on macOS or Linux, with the iPhone X on USB:

```
./install.sh
```

It does everything in order:

1. Extracts the Wi-Fi and Bluetooth firmware from the iPhone X IPSW into
   `firmware/`. This runs only the first time: it downloads about 5 GB, the
   system volume. The firmware is Apple's, so it is not in this repository.
2. Builds the system image in Docker (`out/renku.img.gz`) and the D221
   device tree. The first build downloads the Haiku packages it uses
   (about 590 MB, from this repository's
   [packages-1 release](https://github.com/rainygirl/RenkuMobileOS/releases/tag/packages-1))
   and builds the arm64 cross compiler, which takes a while.
3. Asks you to put the phone in DFU mode (side + volume down), boots it
   through checkm8 (palera1n) and PongoOS, and sends the image.
4. Waits for the phone's USB network and sets up the host side, which asks
   for sudo. When it prints `ready`, the phone is at `ssh baron@10.42.0.1`.
5. The first time only: touch needs this phone's own calibration, which is
   in the device tree iBoot boots it with. The first boot has no touch:
   the script reads that device tree from the phone over SSH, makes the
   touch firmware from it and the IPSW's `Firmware/D221_Multitouch.im4p`
   (`tools/mtfw.py`, into `firmware/multitouch/d221.rmtf`), and rebuilds
   the image. Run `./install.sh` again and the phone boots with touch.
   `NO_TOUCH=1` skips this.

After that the firmware and the image are reused: running `./install.sh`
again only boots the phone. `./install.sh --qemu` boots the
same build in QEMU instead.

### What you need

- palera1n, python3 with pyusb, git, dtc, clang (used as a C
  preprocessor), and Docker (or `DOCKER_HOST` pointing at a machine with
  Docker)
- macOS `hdiutil` or Linux `apfs-fuse` to read the IPSW. Set `NO_WIFI=1` to
  skip the firmware and boot without Wi-Fi or Bluetooth.

### Optional

- **Wi-Fi at boot:** put `WIFI_SSID=...` and `WIFI_PASSWORD=...` in
  `local/wifi.conf`. That file stays local.
- **R World Radio:** the build clones
  [rworldradio](https://github.com/rainygirl/rworldradio) into
  `local/rworldradio` and puts its RenkuMobileOS edition into the image.
  `NO_RADIO=1` leaves it out.

## Using it

- **Side button:** one press turns the screen off. The next press turns it
  back on, with the home screen over the running apps.
- **Volume buttons:** change the volume of every output, the speaker and
  Bluetooth alike. A level bar shows next to the buttons.
- **Pull down from the status bar:** opens quick settings. It has Wi-Fi,
  Bluetooth, Silent and Pointer toggles, a volume slider, and
  notifications.
- **Home screen:** shows Radio, Terminal and Settings. A running app is
  marked with a yellow triangle before its name.
- **Settings:** Wi-Fi, Bluetooth, Backgrounds, Locale, Time, and the debug
  pointer switch.

## Credits

- **RenkuOS:** the RenkuOS parts follow RenkuOS's own credits.
- **Haiku:** the Haiku code follows Haiku's own credits.
- **Wallpaper:** "Webb Takes a Stunning, Star-Filled Portrait of the
  Pillars of Creation (Full View)". Credit: NASA, ESA, CSA, STScI;
  J. DePasquale, A. Koekemoer, A. Pagan (STScI). It is licensed
  [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/) and was
  cropped and resized for the iPhone X. See
  `data/renkumobile/backgrounds/CREDITS`. ESA/Webb, NASA, CSA and STScI do
  not endorse this project.
- **stb_image** (`src/apps/renkushell/stb_image.h`): Sean Barrett, public
  domain or MIT. It decodes the wallpaper.

## License

- **RenkuMobileOS:** MIT.
- **RenkuOS:** the RenkuOS parts follow the RenkuOS license.

## AI disclosure

Claude was used in the development of this program.

## Development

`tools/dev.sh` rebuilds the launcher (`src/apps/renkushell`) and swaps it
in on the running phone over USB, with no reboot.
