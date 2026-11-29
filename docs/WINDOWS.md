# Dual boot: keep the Windows pairing (no flash)

> **Experimental, not tested yet on a real dual-boot machine.** The driver
> side (key file, saving the sealed key) is tested; the offline unsealing has
> only been checked against fake data. Reports are very welcome.

The usual setup ([FIRMWARE.md](FIRMWARE.md)) re-flashes the sensor with a
known key, after which Windows takes the sensor back the next time it starts,
and you have to flash again. If you dual boot, you can instead **reuse the key
Windows paired the sensor with**: no flash, nothing written to the sensor or
to Windows, and the reader keeps working in both systems.

## How it works

When the Windows driver pairs the sensor it:

1. generates a random 32-byte key;
2. writes it to the sensor (the key the sensor uses for its encrypted link);
3. also stores on the sensor a copy of that key **sealed with DPAPI**, the
   Windows data protection API, plus the SHA-256 of the key.

DPAPI seals data with secrets that live in the Windows installation itself.
With that installation's files you can unseal it offline, from Linux:

- the `SYSTEM` and `SECURITY` registry hives
  (`Windows/System32/config/`);
- the DPAPI master key of the service account the driver runs as
  (`Windows/System32/Microsoft/Protect/S-1-5-18/` or the LocalService /
  NetworkService profiles).

The Linux driver then reads the key from `/etc/goodix538d/psk` and checks it
against the SHA-256 stored on the sensor before using it.

The same mechanism was first used for the Goodix 55b4 sensor by
[libfprint-goodix55b4-milan](https://github.com/TheWeirdDev/libfprint-goodix55b4-milan);
analysing the 538d Windows driver shows that it seals its key the same way.

## Requirements

- The sensor is paired by Windows and works there (do **not** run the flash
  tool).
- The Windows driver installed the firmware this driver expects,
  `GF5298_GM168SEC_APP_13016` (Dell driver 3.20.30.110 does). If not, the
  log says `Invalid device firmware`.
- The Windows partition can be mounted read-only from Linux. With BitLocker
  you need to unlock it first (e.g. `dislocker` or `cryptsetup bitlk`), with
  the recovery key.
- If Windows "fast startup" or hibernation is on, mount read-only only
  (read-write is refused or unsafe in that state).
- `python3-impacket` (`sudo apt install python3-impacket`).

## Steps

1. Check the sensor (README step 1), then build and install the driver **from
   source** (README step 3, method B), **skipping step 2** (the flash). While
   this feature is not merged, the released packages do not include it: clone
   its branch with `git clone -b windows-pairing <repository URL>`.
2. Let the driver save the sealed key: run `fprintd-verify` once. It fails
   with "sensor paired with another key"; the log
   (`journalctl -u fprintd -b`) says the sealed key was saved to
   `/var/lib/fprint/goodix538d/windows-sealed-psk.bin`.
3. Mount the Windows partition read-only and recover the key:

   ```bash
   lsblk -f                                  # find the NTFS partition
   sudo mkdir -p /mnt/win
   sudo mount -o ro /dev/nvme0n1pX /mnt/win
   sudo tools/recover-windows-psk.py --windows /mnt/win
   sudo umount /mnt/win
   sudo systemctl restart fprintd
   ```

   The tool checks the recovered key against the hash stored on the sensor
   before writing `/etc/goodix538d/psk` (root only, mode 600).
4. Enroll your finger on Linux (`fprintd-enroll`). Enrollments are separate:
   Windows Hello keeps its own.

## If Windows pairs the sensor again

Reinstalling Windows or its fingerprint driver generates a new key. Linux
then reports "sensor paired with another key" again: repeat steps 2-3 (with
`--force` to replace the old key file).

## Going back to the default setup

`sudo rm /etc/goodix538d/psk`, then flash the sensor as described in
[FIRMWARE.md](FIRMWARE.md).

## Security note

The recovered key is stored in clear in `/etc/goodix538d/psk` (root only).
Anyone who can read it, or read the Windows partition, can talk to the
sensor; this is not worse than the default all-zero key, which everyone
knows.
