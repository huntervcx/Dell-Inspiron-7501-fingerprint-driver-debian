# Debian package (experimental)

A `libfprint-2-2` package that carries the `goodixtls53xd` driver, built by
GitHub Actions for Debian 13 (trixie), Debian 12 (bookworm) and Ubuntu 24.04
(noble). It is an alternative to `./install.sh` for people who prefer `apt`
to manage the library. The source build in the README stays the reference
method.

> **Status: new and experimental.** The package builds on the three systems.
> It has been installed and tested with a finger only on Debian 13, on the
> test laptop; on Debian 12 and Ubuntu 24.04 only the build is checked. Flash the
> sensor first (see [FIRMWARE.md](FIRMWARE.md)); the package does not do it.

## Install

1. Download the `.deb` for your distribution from the
   [Releases](https://github.com/huntervcx/Dell-Inspiron-7501-fingerprint-driver-debian/releases/latest) page (or from the artifacts of a workflow run
   in the Actions tab). The file name ends in `trixie_amd64.deb`,
   `bookworm_amd64.deb` or `noble_amd64.deb`. Take the one that matches your
   system (`. /etc/os-release; echo $VERSION_CODENAME`).
   Each release also has a `SHA256SUMS` file; to check the download:

   ```bash
   sha256sum -c --ignore-missing SHA256SUMS
   ```

2. Install it, with `fprintd` if you do not have it yet:

   ```bash
   sudo apt install ./libfprint-2-2_<version>_amd64.deb fprintd libpam-fprintd
   ```

   `apt` replaces your distribution's `libfprint-2-2` and restarts `fprintd`.
3. Continue with [step 4 of the README](../README.md#step-4-enroll-a-finger)
   (enroll) and [PAM.md](PAM.md).

## What the package contains

It has the same name as the distribution's package and installs to the same
places:

```
/usr/lib/<multiarch>/libfprint-2.so.2{,.0.0}
/usr/lib/udev/rules.d/70-libfprint-2.rules
/usr/lib/udev/hwdb.d/60-autosuspend-libfprint-2.hwdb
/usr/share/doc/libfprint-2-2/{copyright,changelog.gz}
```

It does **not** contain headers, `pkg-config` files, the `libfprint-2.so`
development link or GObject introspection data. Nothing is installed under
`/usr/local`.

Things to know:

- **Only the 538d driver is compiled in.** While this package is installed,
  other fingerprint readers (Elan, Synaptics, Goodix MOC, ...) are not
  supported by libfprint. This is the same build as `./install.sh`, whose
  `libfprint` also supports only this sensor. Do not use the package if your
  machine has another reader you rely on.
- `libfprint-2-dev` and `libfprint-2-tests` depend on the exact distribution
  version of `libfprint-2-2`, so if you have them installed `apt` will
  propose to remove them (this package ships no development files).
  `gir1.2-fprint-2.0` accepts any recent version and can stay.
- If `./install.sh install` was used before, run `./install.sh uninstall`
  first: a copy in `/usr/local/lib` would take precedence over the package.
- Your enrolled fingerprints in `/var/lib/fprint` are kept when installing or
  removing the package.

## Version number

```
2:1.94.5+goodix538d.<rev>~<codename>        e.g. 2:1.94.5+goodix538d.1~trixie
```

- `1.94.5` is the libfprint version of the base commit.
- Epoch `2`: Debian's own versions have epoch `1` and trixie already ships
  `1:1.94.9-1`, which is newer than this fork's base. With epoch `1` the
  package would sort *below* the distribution's and `fprintd` (which depends
  on `libfprint-2-2 (>= 1:1.94.9)` on trixie) would refuse it. Epoch `2`
  sorts above any current or future `1:x` version, so a distribution update
  never silently replaces the driver, and it needs no `apt-mark hold`.
- `<rev>` is the release tag without the leading `v` (tag `v1.2` gives
  `goodix538d.1.2`); builds that are not from a tag use `0.<run number>`.
- `~<codename>` marks the distribution the package was built on (it also keeps
  the three builds distinguishable). Within one distribution, newer releases
  sort higher.

## Go back to the distribution's libfprint

```bash
apt-cache policy libfprint-2-2        # the distribution's version is in the list
sudo apt install --allow-downgrades libfprint-2-2=<distribution version>
```

For example on Debian 13 `libfprint-2-2=1:1.94.9-1`. Take the exact string
from `apt-cache policy`. If you ran `sudo apt-mark hold libfprint-2-2`, run
`sudo apt-mark unhold libfprint-2-2` first. Restart the service afterwards
(`sudo systemctl restart fprintd`). Then undo the PAM changes you made
([PAM.md](PAM.md#undo)).

## How the package is built

`packaging/debian/build.sh` does everything and works on any of the three
distributions (run it as a normal user inside a clean chroot, container or VM;
it installs nothing):

1. clones `goodix-fp-linux-dev/libfprint` branch `0x00002a/libfprint-sigfm` at
   the commit pinned in `install.sh`, and applies
   `patches/0001-goodixtls53xd-538d.patch`;
2. copies the files of `packaging/debian/` into the tree as `debian/` and
   writes `debian/changelog` (version as above, distribution = codename);
3. runs `dpkg-buildpackage -b -us -uc` and copies the `.deb` to `dist/`.

Why a script and not a `debian/` directory at the top of this repository:
this repository holds only the driver (`src/` and one patch), not libfprint
itself, so `dpkg-buildpackage` would have no upstream source to build. The
script rebuilds exactly the tree that `install.sh` builds, so both methods
produce the same library. The package uses `debhelper-compat 13` and
`meson`, with the same options as `install.sh` plus
`-Dudev_rules=enabled -Dudev_hwdb=enabled` and Debian's udev paths (a
single-driver build would otherwise not install them).

Build it yourself on Debian/Ubuntu:

```bash
sudo apt install git build-essential dpkg-dev debhelper fakeroot lintian \
  meson ninja-build pkg-config libglib2.0-dev libgusb-dev libgudev-1.0-dev \
  libudev-dev libpixman-1-dev libnss3-dev libcairo2-dev libssl-dev libopencv-dev
packaging/debian/build.sh
lintian --pedantic dist/*.deb
```

Set `PKG_REV=2` (for example) to change the revision in the version.

## GitHub Actions

`.github/workflows/debian-package.yml`:

- runs `tools/make-patch.sh --check` (patch and `src/` agree);
- builds the package in `debian:trixie`, `debian:bookworm` and `ubuntu:24.04`
  containers and uploads each `.deb` as an artifact (on pushes to `main` and
  to the packaging branch, on pull requests and on demand);
- when a tag `v*` is pushed, publishes a GitHub Release for that tag with the
  three `.deb` files, a `SHA256SUMS` file, install instructions and generated
  notes. GitHub does not allow `~` in file names, so the files are named with
  a `.` there; the version inside the package keeps the `~`.

To publish a release:

```bash
git tag v1.0.1
git push origin v1.0.1
```

## Known limits

- amd64 only has been considered; the sensor is found in x86 laptops. Other
  architectures were not tried.
- Debian 12 and Ubuntu 24.04 are built by CI but not tried on a machine with
  the sensor.
- Package signatures: the `.deb` files are not signed. `SHA256SUMS` only
  detects a damaged download.
- The package restarts `fprintd` when it is installed or upgraded. Removing
  it does not.
