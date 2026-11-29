# Changelog

## Unreleased

### Added

- **Dual boot without flashing (experimental).** The driver can use the key
  Windows paired the sensor with, read from `/etc/goodix538d/psk`
  (`GOODIX53XD_PSK_FILE` overrides the path) and checked against the hash
  stored on the sensor. When the sensor does not use the driver's key, the
  driver saves the copy of the key that Windows sealed on the sensor, and
  `tools/recover-windows-psk.py` unseals it offline from the Windows
  partition. See [docs/WINDOWS.md](docs/WINDOWS.md). Without the key file
  nothing changes. Driver side tested on a flashed sensor (key file present,
  wrong, malformed, absent); the unsealing itself is not tested on a real
  Windows installation yet.
- Clearer error when the sensor is paired with another key.

## 1.0.1 (2026-11-28)

### Added

- Automated tests (`tools/run-tests.sh`, GitHub Actions workflow), see
  docs/TESTING.md.

### Fixed (found by the tests, sanitizers)

- `goodix_receive_preset_psk_read`: a PSK length near 2^32 in a device reply
  wrapped the length check and made the callback read out of bounds.
- `goodix_receive_pack`: a TLS data message shorter than 9 bytes underflowed
  the payload length.
- `goodix_decode_protocol`: a length field of 0 wrapped to 65535; the
  checksum comparison could never succeed when the byte sum exceeded 0xaa.
- `goodix_receive_reset`: unaligned 16-bit load; `memcpy(NULL, 0)` in the
  encoders.
- `sigfm_deserialize_binary`: truncated or corrupted data was read past the
  end of the buffer, and a huge size in the header allocated what it asked
  for. `sigfm_extract` leaked its result when OpenCV threw.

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
