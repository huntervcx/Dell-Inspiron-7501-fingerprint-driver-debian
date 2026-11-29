# How the driver works

Source: `libfprint/drivers/goodixtls/goodix53xd.c` (acquisition),
`libfprint/sigfm/sigfm.cpp` (preprocessing and matching),
`libfprint/fpi-print.c` (decision rule and template learning),
`libfprint/fpi-image-device.c` (enrollment duplicate check).

## The sensor

Capacitive, 64 x 80 pixels (about 3.4 x 4.2 mm), 12-bit samples, talking
over USB through a TLS-PSK channel (protocol from the `goodixtls` work of
goodix-fp-linux-dev). Such a small area only ever sees a patch of the
finger, which is why the matcher is not the usual minutiae/SIFT kind.

## Acquisition

1. **Chip configuration from the OTP.** Each sensor stores calibration in
   its OTP: low and high DAC values, image and FDT tcodes, FDT delta and
   offset. They are decoded and patched into the configuration template
   (with its checksum) before upload. Using another unit's values gives
   noticeably worse images.
2. **Base (background) frame.** Low DAC, TX enabled, register
   `0x022c = 0x030a`. It is refreshed after every finger lift and accepted
   only if it agrees with a TX-off frame (mean absolute difference < 200;
   about 4 on an empty sensor), so a frame taken while a finger was still
   touching never becomes the base.
3. **Finger detection (FDT).** While waiting, the sensor itself watches 8
   channels. The driver first arms "always fire" thresholds to read their
   rest levels, then arms `rest level - 8`. No USB traffic until a touch. If
   the event cannot be parsed the driver falls back to polling frames.
4. **Finger frames.** High DAC, flags `0x41`, register `0x0305`; 2 frames per
   touch, the one with the best quality is kept. The DAC is adjusted between
   touches to keep the mean in 1100-2700.
5. **Reference.** `frame - (base + 0x1BB7)` gives the residual that goes to
   preprocessing.

Suspend/resume: on suspend the sensor is stopped cleanly; on resume the
whole activation runs again (reset, TLS, configuration, fresh base) and a
pending verification continues, so lock screens keep their fingerprint
option after the lid is opened.

Long waits (no thermal throttling): libfprint assumes by default that a
sensor heats up when it stays active, and after 3 minutes of continuous
waiting it cancels the operation with "Device disabled to prevent
overheating". A lock screen that keeps the sensor listening (the
`timeout=-1` of `pam/kde-fingerprint`) then drops the fingerprint option,
and only the password is left when you come back. This sensor waits in
hardware finger detection with no image traffic and does not heat up, so
the driver turns this model off (`temp_hot_seconds = -1` in
`fpi_device_goodixtls53xd_class_init()`), like libfprint's synaptics,
fpcmoc and elanmoc drivers. A wait can now last as long as the screen stays
locked (tested well beyond 3 minutes).

## Preprocessing

Gaussian band-pass (0.8 / 3.0 px), local contrast normalisation, Gabor
filter oriented along the local ridge direction (period 9.5 px), border crop
of 6 px, 8-bit quantisation at the 0.5/99.5 percentiles. A quality score
(orientation coherence x100, 0 when there is no energy in the ridge band) is
computed before Gabor; touches below 38 are asked again.

## Matching

For each template and each rotation in +-18 deg (3 deg steps):

1. masked normalised cross-correlation (each shift normalised over its own
   overlap);
2. the 8 best distinct alignments are kept (the highest peak is often a
   chance alignment on a ridge texture);
3. each one is verified elastically: 20 px blocks re-align locally (+-6 px)
   and the displacement field must fit an affine model (2.5 px tolerance)
   with at least 8 coherent blocks.

The score is 1000 x the elastic index; impostors almost always get 0. Both
directions (probe vs template and template vs probe) are computed in
parallel on all cores and the max is kept.

## Decision

Accept when the best template scores **>= 970**, or when **3 templates score
>= 900** (a genuine finger matches a chain of overlapping enrollment touches;
a collision only hits one or two).

## Template learning

When the *enrolled* templates alone give best >= 970 and at least 2 >= 900,
the probe is stored as a learned pose (unless it is a near-duplicate,
>= 990). Up to 20 learned poses, oldest dropped first, stored in
`/var/lib/fprint/sigfm-learned/<sha256 of the enrolled print>`. Learned poses
help the decision but can never cause further learning, so the template
cannot drift step by step towards another finger.

## Enrollment

15 touches. A touch scoring >= 950 against an already enrolled one adds no
coverage, so it is rejected once with a "retry" prompt.

## Tuning and debugging

- Debug log: `sudo systemctl edit fprintd`, add
  `Environment=G_MESSAGES_DEBUG=all` under `[Service]`, restart fprintd, then
  `journalctl -fu fprintd`. Scores and decisions are logged as
  `sigfm decision ...`.
- Image dumps: also set `Environment=GOODIX53XD_DUMP_DIR=/var/lib/fprint/debug`.
  After each touch the driver writes `goodix53xd-raw.pgm`,
  `goodix53xd-base.pgm` and `goodix53xd-final.pgm` there. These are images
  of your fingerprint: remove the variable and the directory when done.
- Offline replay: the build produces
  `builddir/libfprint/sigfm/sigfm-replay53xd <session dir> [learn]`, which
  runs the recognition pipeline on a directory of raw frames (file layout
  described at the top of `libfprint/sigfm/replay53xd.cpp`).
- Constants: `GOODIX53XD_*` at the top of `goodix53xd.c`, `k*` at the top of
  `sigfm.cpp`, decision thresholds in `fpi_print_sigfm_match()`.

## Tests

Unit tests (synthetic data only, run under ASan/UBSan in CI) cover the
matcher, the OTP/frame/FDT helpers and the protocol parsing:
`tools/run-tests.sh [plain|asan|all]`. See [TESTING.md](TESTING.md).
