# Tests

Automated tests for the driver, the matcher and the protocol parsing. They
use **synthetic data only** (generated ridge patterns, random bytes, a
hand-built OTP): no fingerprint image is stored in the repository, and no
sensor is needed. They run inside the libfprint meson test suite and ship in
the patch (`src/tests/goodix53xd/`).

## Run them

```
tools/run-tests.sh          # plain build + tests
tools/run-tests.sh asan     # AddressSanitizer + UndefinedBehaviorSanitizer
tools/run-tests.sh all      # both
```

The script builds the same tree as `./install.sh build` (upstream + patch,
in `build/libfprint`, override with `TREE=...`) but in its own meson build
directories, and **installs nothing** (no root, no `/usr/local`, no fprintd,
no USB access). It takes about a minute the first time.

By hand, in an already built tree:

```
meson setup builddir-asan . -Ddrivers=goodixtls53xd -Ddoc=false \
    -Dgtk-examples=false -Dintrospection=false \
    -Db_sanitize=address,undefined -Db_lundef=false
ninja -C builddir-asan
meson test -C builddir-asan --suite goodix53xd --print-errorlogs
```

Each test is also a normal executable in `builddir*/tests/goodix53xd/`, with
GLib's usual options (`-p /goodix53xd/otp/full`, `--verbose`).

`-Db_sanitize=thread` builds, but `test-sigfm` reports races inside
`sigfm_match_many`: they come from OpenCV's thread pool, which is not
instrumented (false positives), so thread sanitizing is not part of the
suite.

## What is tested

| Test | Covers |
|------|--------|
| `sigfm` (C++) | preprocessing of a synthetic residual; self match is high; a shifted and rotated copy of the same pattern matches; unrelated ridge patterns and noise stay far below the decision thresholds; serialize/deserialize round trip, copy; truncated, corrupted and random serialized data is rejected; `sigfm_match_many` equals `sigfm_match_score` in both directions; constant, all-zero, tiny, NaN/Inf and invalid-size inputs (no crash, no out-of-bounds write) |
| `goodix53xd` | OTP decoding on hand-built OTPs (DAC low/high, HV flag, tcodes, FDT delta/offset, exposure bounds), exhaustive over every OTP byte that is used; config checksum invariant after patching; `cfg_set_reg`; `decode_frame` against an encoder written from the packing formula; `fdt_encode` / `fdt_build`; FDT rest-level event parsing (truncated events fall back to polling, never read past the end); base validation (`base_txoff_diff`); exposure control (`dac_adjust_after`) |
| `goodix-proto` | pack/protocol encode and decode round trips; every truncation of a valid message; zero length field; checksum flags on corrupted messages; random-buffer fuzzing; the reply parsers (reset, PSK read with hostile lengths, success, firmware version) on exact-size buffers |
| `sigfm-decision` | the decision rule of `fpi_print_sigfm_decide()`: single strong match, chain of three, worst known impostor, error scores, learned poses, when a pose is learned |

The driver's static helpers are tested by `#include`-ing `goodix53xd.c`
into the test, so the driver code under test is exactly the shipped code.

## Adding a test

Put it in `src/tests/goodix53xd/`, register it in that directory's
`meson.build`, then run `tools/make-patch.sh` (and `--check`) so the patch
carries it. CI (`.github/workflows/tests.yml`) runs the plain and the
sanitizer builds and checks that the patch matches `src/`.
