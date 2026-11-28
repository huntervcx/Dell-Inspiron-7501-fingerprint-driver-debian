#!/usr/bin/env python3
"""Recover the key Windows paired a Goodix 27c6:538d sensor with.

With this key the driver talks to a sensor that is still paired with
Windows, so the same sensor keeps working in both systems (dual boot) and no
firmware flash is needed. Nothing is written to the sensor or to Windows.

How it works: when the Windows driver pairs the sensor, it generates a random
32-byte key, writes it to the sensor, and also stores on the sensor a copy
sealed with DPAPI (the Windows data protection API). When the Linux driver
finds a sensor that does not use its key, it saves that sealed copy to
/var/lib/fprint/goodix538d/. This tool unseals it offline, using the files of
the Windows installation (the SYSTEM and SECURITY registry hives and the DPAPI
master key of the service account), and writes the key to /etc/goodix538d/psk.
Windows does not need to run.

Usage (as root, Windows partition mounted read-only):
  fprintd-verify                      # once, so the driver saves the sealed key
  sudo mount -o ro /dev/nvme0n1pX /mnt/win
  sudo tools/recover-windows-psk.py --windows /mnt/win
  sudo umount /mnt/win
  sudo systemctl restart fprintd

Requires impacket (Debian/Ubuntu: python3-impacket).

The approach follows the recovery tool of the goodix55b4 Milan driver
(https://github.com/TheWeirdDev/libfprint-goodix55b4-milan); the 538d Windows
driver seals its key the same way.
"""
import argparse
import hashlib
import os
import sys
import uuid

try:
    from impacket.dpapi import DPAPI_BLOB, MasterKey, MasterKeyFile
    from impacket.examples.secretsdump import LocalOperations, LSASecrets
except ImportError:
    sys.exit("impacket is required (Debian/Ubuntu: sudo apt install python3-impacket)")

STATE_DIR = "/var/lib/fprint/goodix538d"
DEFAULT_BLOB = os.path.join(STATE_DIR, "windows-sealed-psk.bin")
DEFAULT_HASH = os.path.join(STATE_DIR, "windows-psk-hash.bin")
DEFAULT_OUT = "/etc/goodix538d/psk"
PSK_LEN = 32
# Every DPAPI blob starts with version 1 and the DPAPI provider GUID
# {df9d8cd0-1501-11d1-8c7a-00c04fc297eb}; the master key GUID follows.
DPAPI_PREFIX = bytes.fromhex("01000000d08c9ddf0115d1118c7a00c04fc297eb")
DPAPI_MASTERKEY_GUID = slice(24, 40)
# The Windows driver runs as a service; its DPAPI master keys live in one of
# these directories (LocalSystem, LocalService, NetworkService).
PROTECT_DIRS = (
    "Windows/System32/Microsoft/Protect/S-1-5-18",
    "Windows/ServiceProfiles/LocalService/AppData/Roaming/Microsoft/Protect/S-1-5-19",
    "Windows/ServiceProfiles/NetworkService/AppData/Roaming/Microsoft/Protect/S-1-5-20",
)


def find(root, rel):
    """Case-insensitive lookup of rel ('a/b/c') under root: Windows paths are
    case-insensitive, Linux mounts usually are not."""
    path = root
    for part in rel.split("/"):
        try:
            match = [e for e in os.listdir(path) if e.lower() == part.lower()]
        except (NotADirectoryError, FileNotFoundError, PermissionError):
            return None
        if not match:
            return None
        path = os.path.join(path, match[0])
    return path


def find_master_key(windows, guid):
    for rel in PROTECT_DIRS:
        base = find(windows, rel)
        if not base:
            continue
        for dirpath, _, files in os.walk(base):
            for f in files:
                if f.lower() == guid.lower():
                    return os.path.join(dirpath, f)
    return None


def dpapi_system_keys(system_hive, security_hive):
    keys = {}

    def on_secret(_type, secret):
        if secret.startswith("dpapi_machinekey:"):
            machine, user = secret.splitlines()
            keys["machine"] = bytes.fromhex(machine.split(":")[1].strip()[2:])
            keys["user"] = bytes.fromhex(user.split(":")[1].strip()[2:])

    boot_key = LocalOperations(system_hive).getBootKey()
    LSASecrets(security_hive, boot_key, None, isRemote=False, history=False,
               perSecretCallback=on_secret).dumpSecrets()
    if not keys:
        sys.exit("no DPAPI_SYSTEM secret in %s (is it from the same Windows "
                 "installation as %s?)" % (security_hive, system_hive))
    return keys


def unseal(blob, windows):
    guid = str(uuid.UUID(bytes_le=blob[DPAPI_MASTERKEY_GUID]))
    system = find(windows, "Windows/System32/config/SYSTEM")
    security = find(windows, "Windows/System32/config/SECURITY")
    mk_path = find_master_key(windows, guid)
    for name, path in (("SYSTEM registry hive", system),
                       ("SECURITY registry hive", security),
                       ("DPAPI master key " + guid, mk_path)):
        if path is None:
            sys.exit("%s not found under %s. Pass the root of the Windows "
                     "installation that paired the sensor (the directory that "
                     "contains Windows/)." % (name, windows))

    keys = dpapi_system_keys(system, security)
    data = open(mk_path, "rb").read()
    mkf = MasterKeyFile(data)
    mk = MasterKey(data[len(mkf):][:mkf["MasterKeyLen"]])
    key = mk.decrypt(keys["user"]) or mk.decrypt(keys["machine"])
    if not key:
        sys.exit("could not decrypt DPAPI master key %s with the DPAPI_SYSTEM "
                 "keys of this installation" % guid)
    psk = DPAPI_BLOB(blob).decrypt(key)
    if psk is None or len(psk) != PSK_LEN:
        sys.exit("the sealed key did not decrypt to %d bytes" % PSK_LEN)
    return psk


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--windows", required=True,
                    help="root of the Windows installation that paired the "
                         "sensor, mounted read-only")
    ap.add_argument("--blob", default=DEFAULT_BLOB,
                    help="sealed key saved by the driver (default %(default)s)")
    ap.add_argument("--hash", default=DEFAULT_HASH,
                    help="key hash saved by the driver (default %(default)s)")
    ap.add_argument("--out", default=DEFAULT_OUT,
                    help="key file to write (default %(default)s)")
    ap.add_argument("--force", action="store_true",
                    help="replace an existing key file")
    args = ap.parse_args()

    if os.path.exists(args.out) and not args.force:
        sys.exit("%s already exists; pass --force to replace it" % args.out)
    try:
        blob = open(args.blob, "rb").read()
        expected = open(args.hash, "rb").read()
    except OSError as e:
        sys.exit("%s\nThe driver saves these files when it finds a sensor "
                 "paired with Windows: run fprintd-verify once (it fails), "
                 "then run this tool again." % e)
    if not blob.startswith(DPAPI_PREFIX) or len(expected) != PSK_LEN:
        sys.exit("%s is not a Windows DPAPI blob" % args.blob)

    psk = unseal(blob, args.windows)
    if hashlib.sha256(psk).digest() != expected:
        sys.exit("the unsealed key does not match the key the sensor uses "
                 "(was the sensor paired again since?)")

    os.makedirs(os.path.dirname(args.out) or ".", mode=0o755, exist_ok=True)
    tmp = args.out + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write(psk.hex() + "\n")
    os.replace(tmp, args.out)
    print("wrote %s (key verified against the sensor). Restart fprintd: "
          "sudo systemctl restart fprintd" % args.out)


if __name__ == "__main__":
    main()
