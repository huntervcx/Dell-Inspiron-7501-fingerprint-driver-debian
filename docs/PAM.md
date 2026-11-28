# Enabling fingerprint authentication (PAM)

`install.sh` does not touch PAM. Enable only what you want, keep a root
shell open while editing PAM files, and test with a second terminal before
closing it.

## sudo, polkit, su, ... (Debian/Ubuntu)

```bash
sudo pam-auth-update      # tick "Fingerprint authentication"
```

This adds `pam_fprintd` to `common-auth`, used by most services. The
password is still accepted.

To give polkit prompts (KDE/GNOME "administrator" dialogs) a fingerprint
option without enabling it everywhere, put this line before
`@include common-auth` in `/etc/pam.d/polkit-1`:

```
auth    sufficient      pam_fprintd.so max-tries=3 timeout=15
```

## KDE Plasma 6 lock screen

Plasma's lock screen uses a separate PAM service, `kde-fingerprint`, in
parallel with the password. Copy [pam/kde-fingerprint](../pam/kde-fingerprint)
to `/etc/pam.d/kde-fingerprint`, which overrides the copy Plasma ships in
`/usr/lib/pam.d/`. It sets `timeout=-1` so the sensor keeps listening while
the screen is locked.

## SDDM login screen

SDDM can only start one PAM conversation, after you press Enter. With the
lines in [pam/sddm-auth-snippet](../pam/sddm-auth-snippet) in place of
`@include common-auth` in `/etc/pam.d/sddm`:

- typing the password logs in immediately (and unlocks KWallet);
- leaving the field empty and pressing Enter starts the sensor: touch it
  within 15 s (KWallet stays locked).

## Undo

Restore the files you changed (or run `pam-auth-update` again and untick the
entry). Deleting `/etc/pam.d/kde-fingerprint` falls back to Plasma's default.
