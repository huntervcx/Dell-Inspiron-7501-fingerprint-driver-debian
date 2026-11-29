# Changelog

## 1.0.0 (2026-11-28)

### Added

- **Debian package (experimental).** `packaging/debian/build.sh` builds a
  `libfprint-2-2` package with the driver; a GitHub Actions workflow builds
  it for Debian 13, Debian 12 and Ubuntu 24.04 and attaches it to releases.
  See [docs/PACKAGING.md](docs/PACKAGING.md).

### Fixed

- `./install.sh deps` did not install the `udev.pc` build dependency
  (`systemd-dev`), so the build could fail on a minimal system.

## 2026-11-28

### Fixed

- **Fingerprint stopped working when the screen stayed locked for more than
  3 minutes.** libfprint's default thermal model assumes a sensor heats up
  while it waits, and after 3 minutes it cancelled the wait with "Device
  disabled to prevent overheating". The lock screen then removed the
  fingerprint option and only the password was left (seen after a reboot
  with the screen locked and turned off). This sensor waits in hardware
  finger detection and does not heat up, so the driver now disables that
  model (`temp_hot_seconds = -1`, as libfprint's synaptics, fpcmoc and
  elanmoc drivers do). Tested with a wait of more than 3 minutes, then in
  real use.

  To update an existing installation:

  ```bash
  git pull
  rm -rf build
  ./install.sh build && ./install.sh install
  ```

  The enrolled fingerprint and learned poses are kept; no re-enrollment is
  needed.

## 2026-11-28 — first public version

- `goodixtls53xd` driver for Goodix 27c6:538d: chip configuration from the
  OTP, base refresh validated by a TX-off frame, hardware finger detection,
  exposure control, suspend/resume.
- Matcher for small sensors: band-pass + oriented Gabor preprocessing,
  masked NCC, elastic block verification, chain decision rule, template
  learning, enrollment duplicate check.
- `install.sh`, PAM examples, documentation, `tools/fp-report.sh`.
