// Goodix Tls driver for libfprint

// Copyright (C) 2021 Alexander Meiler <alex.meiler@protonmail.com>
// Copyright (C) 2021 Matthieu CHARETTE <matthieu.charette@gmail.com>
// Copyright (C) 2021 Michael Teuscher <michael.teuscher@pm.me>

// This library is free software; you can redistribute it and/or
// modify it under the terms of the GNU Lesser General Public
// License as published by the Free Software Foundation; either
// version 2.1 of the License, or (at your option) any later version.

// This library is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
// Lesser General Public License for more details.

// You should have received a copy of the GNU Lesser General Public
// License along with this library; if not, write to the Free Software
// Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA

/*
 * Goodix 27c6:538d (GF5298, "Milan HV" family) found in the Dell Inspiron
 * 7501 and similar laptops.
 *
 * Acquisition follows the behaviour of the vendor Windows driver, observed
 * for interoperability:
 *  - chip configuration = generic template patched with values read from
 *    THIS sensor's OTP (image/FDT tcodes, delta);
 *  - background ("base") frame: low DAC from OTP, TX enabled (flag 0x01),
 *    register 0x022c = 0x030a; refreshed every time the finger is lifted
 *    and validated against a TX-off frame;
 *  - finger frames: high DAC from OTP with dynamic exposure adjustment,
 *    flags 0x41, register 0x0305; 2 frames per touch, the best one is kept;
 *  - finger-mode reference = base + 0x1BB7;
 *  - hardware finger detection (FDT) while waiting for a touch.
 *
 * Recognition is done by sigfm (libfprint/sigfm): band-pass + Gabor
 * preprocessing, masked NCC with elastic block verification, and
 * conservative template learning (see fpi-print.c).
 */

#include "fp-device.h"
#include "fp-image-device.h"
#include "fp-image.h"
#include "fpi-context.h"
#include "fpi-image-device.h"
#include "fpi-image.h"
#include "fpi-ssm.h"
#include "glibconfig.h"
#include "gusb/gusb-device.h"
#include <stdio.h>
#include <stdlib.h>
#define FP_COMPONENT "goodixtls53xd"

#include <glib.h>
#include <string.h>

#include "drivers_api.h"
#include "goodix.h"
#include "goodix_proto.h"
#include "goodix53xd.h"
#include <openssl/ssl.h>
#include "goodixtls.h"
#include "sigfm/sigfm.h"

#include <math.h>

#define GOODIX53XD_WIDTH 64
#define GOODIX53XD_HEIGHT 80
#define GOODIX53XD_SCAN_WIDTH 64
#define GOODIX53XD_FRAME_SIZE (GOODIX53XD_WIDTH * GOODIX53XD_HEIGHT)
// For every 4 pixels there are 6 bytes and there are 8 extra start bytes and 5
// extra end
#define GOODIX53XD_RAW_FRAME_SIZE                                               \
    (GOODIX53XD_HEIGHT * GOODIX53XD_SCAN_WIDTH) / 4 * 6

/* Register 0x022c: 0x030a = normal (base) frame, 0x0305 = finger frame in HV
 * mode (chips whose OTP has bit 7 of byte 0x17 set), 0x020a = idle. */
#define GOODIX53XD_REG_SENSOR 556
#define GOODIX53XD_REG_LIVE 0x030a
#define GOODIX53XD_REG_HV 0x0305
#define GOODIX53XD_REG_IDLE 0x020a

#define GOODIX53XD_OFFSET_HV 0x1BB7    /* finger reference = base + 0x1BB7 */
#define GOODIX53XD_CAP_FRAMES 2        /* frames captured per touch */
#define GOODIX53XD_FINGER_DELTA 800    /* base mean drop = finger present */
#define GOODIX53XD_BASE_TOL 300        /* fresh base accepted if close to empty */
#define GOODIX53XD_LIFT_MEAN 3600      /* saturated HV frame = finger lifted */
#define GOODIX53XD_POLL_MS 150
/* Base validation: mean absolute difference between the TX-on and the TX-off
 * frame (borders excluded) must stay below the OTP "image delta" (200).
 * Measured on an empty sensor: ~4. */
#define GOODIX53XD_BASE_TXOFF_MAX 200
/* Hardware finger detection (FDT): per-channel threshold = rest level - 8.
 * A finger drops the levels by 45-50; no ghost detection observed. Command
 * layout: opcode 0x8c, low DAC, 8 encoded thresholds. */
#define GOODIX53XD_FDT_MARGIN 8
#define GOODIX53XD_FDT_ALWAYS 0xaaaa   /* "level 340" threshold: fires at once */

/* Border crop before sigfm: the outer ring is identical on every capture and
 * gave "free" matches to any finger (false accepts). With the base + 0x1BB7
 * reference 6 px are enough. Measured offline: 8 px -> 11/15 and 6/10
 * genuine, 6 px -> 15/15 and 7/10, worst impostor 913 in both cases; at
 * 4-5 px impostors reach 930 with 2 chained templates. */
#define GOODIX53XD_CROP_MARGIN 6
#define GOODIX53XD_CROP_W (GOODIX53XD_WIDTH - 2 * GOODIX53XD_CROP_MARGIN)
#define GOODIX53XD_CROP_H (GOODIX53XD_HEIGHT - 2 * GOODIX53XD_CROP_MARGIN)
#define GOODIX53XD_CROP_SIZE (GOODIX53XD_CROP_W * GOODIX53XD_CROP_H)

/* Minimum capture quality (orientation field coherence x100). Natural poses
 * give 33-44; below 38 pairs essentially never match. This filter is only a
 * convenience (skip an attempt that is lost anyway): security comes from the
 * elastic verification, impostors score 0 even without any filter. */
#define GOODIX53XD_QUALITY_MIN 38

/* TLS pairing key. By default the all-zero key written by the goodix-fp-dump
 * flashing tool. A sensor that is still paired with Windows uses a random
 * key; once recovered (tools/recover-windows-psk.py, docs/WINDOWS.md) it is
 * read from this file: 64 hex digits on the first line (other lines are
 * ignored). GOODIX53XD_PSK_FILE overrides the path. */
#define GOODIX53XD_PSK_FILE "/etc/goodix538d/psk"
#define GOODIX53XD_PSK_LEN 32
/* Where the Windows-sealed copy of the key is saved when the sensor does not
 * use our key (fprintd's state directory, root only). */
#define GOODIX53XD_STATE_DIR "/var/lib/fprint/goodix538d"
/* Pairing data stored on the sensor by the Windows driver: the key sealed
 * with DPAPI, and the SHA-256 of the key (what ACTIVATE_CHECK_PSK reads). */
#define GOODIX53XD_PSK_SEALED_FLAGS 0xbb010002
static const guint8 dpapi_blob_prefix[] = {
    0x01, 0x00, 0x00, 0x00, 0xd0, 0x8c, 0x9d, 0xdf, 0x01, 0x15,
    0xd1, 0x11, 0x8c, 0x7a, 0x00, 0xc0, 0x4f, 0xc2, 0x97, 0xeb};



typedef unsigned short Goodix53xdPix;

enum cal_phase {
    CAL_PHASE_CHECK, /* check the sensor is empty, take the base */
    CAL_PHASE_DONE,  /* already done: never redo it, especially not with a
                      * finger on it (re-activation between enroll stages) */
};

enum scan_phase {
    SCAN_PHASE_POLL, /* frames: wait for lift, refresh the base */
    SCAN_PHASE_FDT,  /* hardware detection armed */
    SCAN_PHASE_CAP,
};

/* Finger DAC (exposure) adjustment. */
struct dac_adjust {
    float slope;   /* image counts per DAC unit = tcode x 0.326 */
    int dac;       /* current reference DAC (1st of the 4 words) */
    int min, max;
    int high, low; /* consecutive frames out of band */
    gboolean adjusting;
};

struct _FpiDeviceGoodixTls53XD {
  FpiDeviceGoodixTls parent;

  guint8* otp;
  guint8 config[256];
  guint16 dacl[4];   /* OTP low DAC: base */
  guint16 dach[4];   /* OTP high DAC: finger */
  gboolean hv_reg;   /* OTP[0x17] bit 7: use register 0x0305 for fingers */
  struct dac_adjust adj;

  gboolean active;
  gboolean scanning;
  gboolean resuming;  /* re-activation after system suspend */
  guint8 psk[GOODIX53XD_PSK_LEN];      /* TLS key in use */
  guint8 psk_hash[GOODIX53XD_PSK_LEN]; /* its SHA-256, as stored on the sensor */
  guint8 dev_psk_hash[GOODIX53XD_PSK_LEN];
  gboolean psk_from_file;
  gboolean psk_mismatch;  /* the sensor holds another key */
  gboolean first_capture; /* 1st image of a TLS session uses flags 0x01 */

  int cal_phase;
  int cal_tries;
  gboolean cal_wait;
  gboolean calibrated;
  int blank_mean;
  Goodix53xdPix* base;    /* current base (normal mode) */
  Goodix53xdPix* cand;    /* candidate base, waiting for validation */
  gboolean need_txoff;    /* next frame: TX off, to validate the candidate */
  int cand_mean;
  gboolean base_refresh;  /* refresh the base on the next empty frame */
  int poll_after_lift;    /* empty frames seen since the lift */
  gboolean fdt_ok;        /* hardware detection usable */
  guint16 fdt_levels[8];
  guint8 fdt_payload[27];

  int scan_phase;
  int cap_n;
  int best_quality;
  guint8* best_img;       /* selected preprocessed image (CROP_W x CROP_H) */
  float* best_residual;
  guint8* tmp_img;
  Goodix53xdPix* best_raw; /* selected raw frame, for offline replay */
  float* residual;
  gboolean scan_done;
  gboolean wait_lift;
  gboolean just_detected;
  gboolean rearm_pending;
  Goodix53xdPix* frame;
};

G_DECLARE_FINAL_TYPE(FpiDeviceGoodixTls53XD, fpi_device_goodixtls53xd, FPI,
                     DEVICE_GOODIXTLS53XD, FpiDeviceGoodixTls);

G_DEFINE_TYPE(FpiDeviceGoodixTls53XD, fpi_device_goodixtls53xd,
              FPI_TYPE_DEVICE_GOODIXTLS);

// ---- ACTIVE SECTION START ----

enum activate_states {
    ACTIVATE_READ_AND_NOP,
    ACTIVATE_ENABLE_CHIP,
    ACTIVATE_NOP,
    ACTIVATE_CHECK_FW_VER,
    ACTIVATE_CHECK_PSK,
    ACTIVATE_READ_SEALED_PSK, /* only when the sensor holds another key */
    ACTIVATE_RESET,
    ACTIVATE_OTP,
    ACTIVATE_SET_MCU_IDLE,
    ACTIVATE_SET_MCU_CONFIG,
    ACTIVATE_NUM_STATES,
};

static void check_none(FpDevice *dev, gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fpi_ssm_next_state(user_data);
}

static void check_firmware_version(FpDevice *dev, gchar *firmware,
                                   gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fp_dbg("Device firmware: \"%s\"", firmware);

  if (strcmp(firmware, GOODIX_53XD_FIRMWARE_VERSION)) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Invalid device firmware: \"%s\"", firmware);
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fpi_ssm_next_state(user_data);
}

static void check_reset(FpDevice *dev, gboolean success, guint16 number,
                        gpointer user_data, GError *error) {
  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  if (!success) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to reset device");
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fp_dbg("Device reset number: %d", number);

  if (number != GOODIX_53XD_RESET_NUMBER) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Invalid device reset number: %d", number);
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fpi_ssm_next_state(user_data);
}

static void check_preset_psk_read(FpDevice *dev, gboolean success,
                                  guint32 flags, guint8 *psk, guint16 length,
                                  gpointer user_data, GError *error) {
  g_autofree gchar *psk_str = data_to_str(psk, length);

  if (error) {
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  if (!success) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Failed to read PSK from device");
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  fp_dbg("Device PSK: 0x%s", psk_str);
  fp_dbg("Device PSK flags: 0x%08x", flags);

  if (flags != GOODIX_53XD_PSK_FLAGS) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Invalid device PSK flags: 0x%08x", flags);
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  if (length != GOODIX53XD_PSK_LEN) {
    g_set_error(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                "Invalid device PSK: 0x%s", psk_str);
    fpi_ssm_mark_failed(user_data, error);
    return;
  }

  FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
  memcpy(self->dev_psk_hash, psk, GOODIX53XD_PSK_LEN);
  self->psk_mismatch = memcmp(psk, self->psk_hash, GOODIX53XD_PSK_LEN) != 0;
  if (self->psk_mismatch || g_getenv("GOODIX53XD_READ_SEALED_PSK"))
    fpi_ssm_next_state(user_data);  /* ACTIVATE_READ_SEALED_PSK */
  else
    fpi_ssm_jump_to_state(user_data, ACTIVATE_RESET);
}

static gboolean save_state_file(const char* name, const guint8* data, gsize len)
{
  g_autofree char* path = g_build_filename(GOODIX53XD_STATE_DIR, name, NULL);
  g_autoptr(GError) error = NULL;
  gboolean ok;

  if (g_mkdir_with_parents(GOODIX53XD_STATE_DIR, 0700) != 0) {
    fp_warn("cannot create %s", GOODIX53XD_STATE_DIR);
    return FALSE;
  }
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS  /* needs GLib >= 2.66 */
  ok = g_file_set_contents_full(path, (const gchar*) data, len,
                                G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error);
  G_GNUC_END_IGNORE_DEPRECATIONS
  if (!ok)
    fp_warn("cannot write %s: %s", path, error->message);
  return ok;
}

static void on_sealed_psk(FpDevice* dev, gboolean success, guint32 flags,
                          guint8* data, guint16 length, gpointer ssm,
                          GError* error)
{
  FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
  gboolean saved = FALSE;

  if (error)
    fp_warn("reading the sealed pairing key failed: %s", error->message);
  else if (!success || flags != GOODIX53XD_PSK_SEALED_FLAGS)
    fp_dbg("no sealed pairing key on the sensor (status %d, flags 0x%08x)",
           success, flags);
  else if (length < sizeof dpapi_blob_prefix + 20 ||
           memcmp(data, dpapi_blob_prefix, sizeof dpapi_blob_prefix))
    fp_dbg("sealed pairing data is not a Windows DPAPI blob (%u bytes)", length);
  else {
    fp_info("the sensor holds a Windows-sealed pairing key (%u bytes)", length);
    saved = save_state_file("windows-sealed-psk.bin", data, length) &&
            save_state_file("windows-psk-hash.bin", self->dev_psk_hash,
                            GOODIX53XD_PSK_LEN);
  }
  g_clear_error(&error);

  if (!self->psk_mismatch) {
    fpi_ssm_next_state(ssm);
    return;
  }
  if (saved)
    fp_warn("The sensor is paired with Windows. To use it from both Windows and "
            "Linux, recover the Windows key with tools/recover-windows-psk.py "
            "(see docs/WINDOWS.md); the sealed key was saved to "
            GOODIX53XD_STATE_DIR "/windows-sealed-psk.bin. Or flash the sensor "
            "for Linux only (docs/FIRMWARE.md).");
  else
    fp_warn("The sensor is paired with another key than %s. Flash it "
            "(docs/FIRMWARE.md) or provide its key in %s.",
            self->psk_from_file ? "the one in the key file" : "the default one",
            GOODIX53XD_PSK_FILE);
  fpi_ssm_mark_failed(ssm, g_error_new(G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                       "sensor paired with another key%s",
                                       saved ? " (Windows)" : ""));
}

static void read_sealed_psk(FpDevice* dev, gpointer ssm)
{
  /* Same request as the Windows driver: {data type, 0}, no length. */
  guint32 payload[2] = {GUINT32_TO_LE(GOODIX53XD_PSK_SEALED_FLAGS), 0};
  GoodixCallbackInfo* cb_info = malloc(sizeof(GoodixCallbackInfo));

  cb_info->callback = G_CALLBACK(on_sealed_psk);
  cb_info->user_data = ssm;
  goodix_send_protocol(dev, GOODIX_CMD_PRESET_PSK_READ, (guint8*) payload,
                       sizeof payload, NULL, TRUE, GOODIX_TIMEOUT, TRUE,
                       goodix_receive_preset_psk_read, cb_info);
}

/* Load the TLS key: the key file if present, else the all-zero key. */
static gboolean load_psk(FpiDeviceGoodixTls53XD* self, GError** error)
{
  const char* path = g_getenv("GOODIX53XD_PSK_FILE");
  g_autofree char* text = NULL;
  g_autoptr(GError) err = NULL;
  gsize digest_len = GOODIX53XD_PSK_LEN;

  if (!path || !*path)
    path = GOODIX53XD_PSK_FILE;
  memset(self->psk, 0, sizeof self->psk);
  self->psk_from_file = FALSE;

  if (!g_file_get_contents(path, &text, NULL, &err)) {
    if (!g_error_matches(err, G_FILE_ERROR, G_FILE_ERROR_NOENT)) {
      g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                  "cannot read the key file %s: %s", path, err->message);
      return FALSE;
    }
  }
  else {
    g_auto(GStrv) lines = g_strsplit(g_strstrip(text), "\n", 3);
    const char* k = lines[0] ? g_strstrip(lines[0]) : "";
    gboolean ok = strlen(k) == 2 * GOODIX53XD_PSK_LEN;

    for (int i = 0; ok && i < GOODIX53XD_PSK_LEN; i++) {
      const int hi = g_ascii_xdigit_value(k[2 * i]);
      const int lo = g_ascii_xdigit_value(k[2 * i + 1]);
      ok = hi >= 0 && lo >= 0;
      self->psk[i] = hi << 4 | lo;
    }
    if (!ok) {
      memset(self->psk, 0, sizeof self->psk);
      g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                  "key file %s: the first line must be %d hex digits", path,
                  2 * GOODIX53XD_PSK_LEN);
      return FALSE;
    }
    self->psk_from_file = TRUE;
  }

  g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
  g_checksum_update(sum, self->psk, sizeof self->psk);
  g_checksum_get_digest(sum, self->psk_hash, &digest_len);
  if (self->psk_from_file)
    fp_info("using the pairing key from %s", path);
  goodix_tls_set_psk(self->psk, sizeof self->psk);
  return TRUE;
}

static void check_idle(FpDevice* dev, gpointer user_data, GError* err)
{

    if (err) {
        fpi_ssm_mark_failed(user_data, err);
        return;
    }
    fpi_ssm_next_state(user_data);
}
static void check_config_upload(FpDevice* dev, gboolean success,
                                gpointer user_data, GError* error)
{
    if (error) {
        fpi_ssm_mark_failed(user_data, error);
    }
    else if (!success) {
        fpi_ssm_mark_failed(user_data,
                            g_error_new(FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                                        "failed to upload mcu config"));
    }
    else {
        fpi_ssm_next_state(user_data);
    }
}

static guint16 cfg_checksum(const guint8* cfg)
{
    guint16 s = 0xa5a5;
    for (int i = 0; i < 127; i++)
        s += cfg[2 * i] | cfg[2 * i + 1] << 8;
    return (guint16) -s;
}

/* Replace a register value in one section of the chip config; entries are
 * {register, value} pairs of 2 x 16 bits. */
static void cfg_set_reg(guint8* cfg, int section, guint16 reg, guint16 value)
{
    const int start = cfg[2 * section + 1], len = cfg[2 * section + 2];
    for (int o = start; o + 3 < start + len; o += 4) {
        if ((cfg[o] | cfg[o + 1] << 8) == reg) {
            cfg[o + 2] = value & 0xff;
            cfg[o + 3] = value >> 8;
            return;
        }
    }
    fp_warn("register 0x%04x not found in config section %d", reg, section);
}

/* Derive the per-sensor settings from the OTP: DAC values, HV register
 * flag, image/FDT tcodes, FDT delta and offset, then patch the config
 * template and fix its checksum. */
static void goodix53xd_chip_config(FpiDeviceGoodixTls53XD* self)
{
    const guint8* b = self->otp;
    const guint8 v = b[0x17], t = b[0x28];
    const int tcode = b[0x1b] * 2, fdt_tcode = b[0x20];
    const int delta_down = (v & 0x3e) ? (((v & 0x3e) >> 1) + 1) / 3 : 0xd;
    const int fdt_offset = t >> 6;

    memset(self->dach, 0, sizeof self->dach);
    memset(self->dacl, 0, sizeof self->dacl);
    if (b[0x11] && b[0x16] && b[0x1f]) {
        self->dach[0] = ((b[0x11] << 8) | b[0x16]) & 0x1ff;
        self->dacl[0] = ((b[0x11] & 0x40) << 2) | b[0x1f];
    }
    if (v && b[0x1a] && b[0x21]) {
        self->dacl[0] = ((v & 0x40) << 2) | b[0x21];
        self->dach[0] = ((v & 1) << 8) | b[0x1a];
    }
    if (t) {
        if (b[0x29] && b[0x2c]) {
            self->dacl[1] = ((t << 8) | b[0x29]) & 0x1ff;
            self->dach[1] = ((t & 8) << 5) | b[0x2c];
        }
        if (b[0x2a] && b[0x2d]) {
            self->dacl[2] = ((t & 2) << 7) | b[0x2a];
            self->dach[2] = ((t & 0x10) << 4) | b[0x2d];
        }
        if (b[0x2b] && b[0x2e]) {
            self->dacl[3] = ((t & 4) << 6) | b[0x2b];
            self->dach[3] = ((t & 0x20) << 3) | b[0x2e];
        }
    }
    self->hv_reg = (v & 0x80) != 0;

    memcpy(self->config, goodix_53xd_config_template, sizeof self->config);
    if (tcode)
        cfg_set_reg(self->config, 4, 0x5c, tcode);
    if (fdt_tcode)
        cfg_set_reg(self->config, 2, 0x5c, fdt_tcode);
    if (delta_down)
        cfg_set_reg(self->config, 2, 0x82, delta_down << 8 | 0x80);
    if (fdt_offset)
        cfg_set_reg(self->config, 2, 0x56, fdt_offset + 0x1406);
    const guint16 sum = cfg_checksum(self->config);
    self->config[254] = sum & 0xff;
    self->config[255] = sum >> 8;

    /* Exposure adjustment parameters for this chip type. */
    struct dac_adjust* a = &self->adj;
    a->slope = tcode ? tcode * 0.326f : 74.0f;
    a->dac = self->dach[0];
    a->min = MAX(0, a->dac - (int) (300 / a->slope) - 1);
    a->max = MIN(0x1ff, (int) (800 / a->slope) + 1 + a->dac);
    a->high = a->low = 0;
    a->adjusting = FALSE;

    fp_dbg("OTP: tcode=0x%x fdt_tcode=0x%x delta=%d fdt_offset=%d hv_reg=%d "
           "DACL=%u,%u,%u,%u DACH=%u,%u,%u,%u", tcode, fdt_tcode, delta_down,
           fdt_offset, self->hv_reg, self->dacl[0], self->dacl[1],
           self->dacl[2], self->dacl[3], self->dach[0], self->dach[1],
           self->dach[2], self->dach[3]);
}

static void read_otp_callback(FpDevice* dev, guint8* data, guint16 len,
                              gpointer ssm, GError* err)
{
    if (err) {
        fpi_ssm_mark_failed(ssm, err);
        return;
    }
    if (len < 64) {
        fpi_ssm_mark_failed(ssm, g_error_new(FP_DEVICE_ERROR,
                                             FP_DEVICE_ERROR_DATA_INVALID,
                                             "OTP is invalid (len: %d)", 64));
        return;
    }
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    g_free(self->otp);
    self->otp = g_malloc(64);
    memcpy(self->otp, data, 64);
    goodix53xd_chip_config(self);
    fpi_ssm_next_state(ssm);
}

static void activate_run_state(FpiSsm* ssm, FpDevice* dev)
{

    switch (fpi_ssm_get_cur_state(ssm)) {
    case ACTIVATE_READ_AND_NOP:
        // Nop seems to clear the previous command buffer. But we are
        // unable to do so.
        goodix_start_read_loop(dev);
        goodix_send_nop(dev, check_none, ssm);
        break;

    case ACTIVATE_ENABLE_CHIP:
      goodix_send_enable_chip(dev, TRUE, check_none, ssm);
      break;

    case ACTIVATE_NOP:
      goodix_send_nop(dev, check_none, ssm);
      break;

    case ACTIVATE_CHECK_FW_VER:
      goodix_send_firmware_version(dev, check_firmware_version, ssm);
      break;

    case ACTIVATE_CHECK_PSK:
      goodix_send_preset_psk_read(dev, GOODIX_53XD_PSK_FLAGS, 32,
                                  check_preset_psk_read, ssm);
      break;

    case ACTIVATE_READ_SEALED_PSK:
      read_sealed_psk(dev, ssm);
      break;

    case ACTIVATE_RESET:
      goodix_send_reset(dev, TRUE, 20, check_reset, ssm);
      break;

    case ACTIVATE_OTP:
      goodix_send_read_otp(dev, read_otp_callback, ssm);
      break;

    case ACTIVATE_SET_MCU_IDLE:
        goodix_send_mcu_switch_to_idle_mode(dev, 20, check_idle, ssm);
        break;

    case ACTIVATE_SET_MCU_CONFIG:
        goodix_send_upload_config_mcu(dev,
                                      FPI_DEVICE_GOODIXTLS53XD(dev)->config,
                                      sizeof(FPI_DEVICE_GOODIXTLS53XD(dev)->config), NULL,
                                      check_config_upload, ssm);
        break;
    }
}

static void start_calibration(FpDevice* dev);

static void tls_activation_complete(FpDevice* dev, gpointer user_data,
                                    GError* error)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    if (error) {
        fp_err("failed to complete tls activation: %s", error->message);
        if (self->resuming) {
            self->resuming = FALSE;
            fpi_device_resume_complete(dev, error);
        }
        else
            fpi_image_device_activate_complete(FP_IMAGE_DEVICE(dev), error);
        return;
    }

    /* Take the base now (no finger yet); activation completes in
     * cal_complete. */
    start_calibration(dev);
}

static void activate_complete(FpiSsm* ssm, FpDevice* dev, GError* error)
{
    G_DEBUG_HERE();
    if (!error)
        goodix_tls(dev, tls_activation_complete, NULL);
    else {
        fp_err("failed during activation: %s (code: %d)", error->message,
               error->code);
        FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
        if (self->resuming) {
            self->resuming = FALSE;
            fpi_device_resume_complete(dev, error);
        }
        else
            fpi_image_device_activate_complete(FP_IMAGE_DEVICE(dev), error);
    }
}

// ---- ACTIVE SECTION END ----

// -----------------------------------------------------------------------------

// ---- IMAGE HELPERS ----

static void check_none_cmd(FpDevice* dev, guint8* data, guint16 len,
                           gpointer ssm, GError* err)
{
    if (err) {
        fpi_ssm_mark_failed(ssm, err);
        return;
    }
    fpi_ssm_next_state(ssm);
}

static void decode_frame(Goodix53xdPix frame[GOODIX53XD_FRAME_SIZE],
                         const guint8* raw_frame)
{
    Goodix53xdPix* pix = frame;
    for (int i = 0; i < GOODIX53XD_RAW_FRAME_SIZE; i += 6) {
        const guint8* chunk = raw_frame + i;
        *pix++ = ((chunk[0] & 0xf) << 8) + chunk[1];
        *pix++ = (chunk[3] << 4) + (chunk[0] >> 4);
        *pix++ = ((chunk[5] & 0xf) << 8) + chunk[2];
        *pix++ = (chunk[4] << 4) + (chunk[5] >> 4);
    }
}

static int frame_mean(const Goodix53xdPix frame[GOODIX53XD_FRAME_SIZE])
{
    gint64 sum = 0;
    for (int i = 0; i != GOODIX53XD_FRAME_SIZE; ++i)
        sum += frame[i];
    return sum / GOODIX53XD_FRAME_SIZE;
}

/* Preprocessing (band-pass, local normalisation, oriented Gabor, crop,
 * quantisation) lives in sigfm_preprocess_residual. Note: a 9x9 box
 * high-pass must not be used on this sensor, it cancels exactly the ridge
 * period (~9-10 px). */


/* Debug: 16-bit PGM dump. */
static void debug_dump_int_frame(const char* path, const int* frame)
{
    FILE* f = fopen(path, "wb");

    if (!f)
        return;
    fprintf(f, "P5\n%d %d\n4095\n", GOODIX53XD_WIDTH, GOODIX53XD_HEIGHT);
    for (int i = 0; i != GOODIX53XD_FRAME_SIZE; ++i) {
        int v = frame[i];
        if (v < 0)
            v = 0;
        if (v > 4095)
            v = 4095;
        fputc(v >> 8, f);
        fputc(v & 0xff, f);
    }
    fclose(f);
}

static void debug_dump_8u_frame(const char* path, const guint8* frame, int w,
                                int h)
{
    FILE* f = fopen(path, "wb");

    if (!f)
        return;
    fprintf(f, "P5\n%d %d\n255\n", w, h);
    fwrite(frame, 1, (size_t) w * h, f);
    fclose(f);
}

/* Base frame: OTP low DAC, TX enabled. */
static void read_image_base(FpDevice* dev, GoodixImageCallback cb, gpointer ssm)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    const guint16* d = self->dacl;
    guint8 payload[] = {0x01, 0x03,
                        d[0] & 0xff, d[0] >> 8, d[1] & 0xff, d[1] >> 8,
                        d[2] & 0xff, d[2] >> 8, d[3] & 0xff, d[3] >> 8};

    self->first_capture = FALSE;
    goodix_tls_read_image(dev, payload, sizeof(payload), cb, ssm);
}

/* Same with TX disabled: used to validate a candidate base. */
static void read_image_base_txoff(FpDevice* dev, GoodixImageCallback cb, gpointer ssm)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    const guint16* d = self->dacl;
    guint8 payload[] = {0x81, 0x03,
                        d[0] & 0xff, d[0] >> 8, d[1] & 0xff, d[1] >> 8,
                        d[2] & 0xff, d[2] >> 8, d[3] & 0xff, d[3] >> 8};

    goodix_tls_read_image(dev, payload, sizeof(payload), cb, ssm);
}

static int base_txoff_diff(const Goodix53xdPix* on, const Goodix53xdPix* off)
{
    gint64 sum = 0;
    int n = 0;
    for (int y = 2; y < GOODIX53XD_HEIGHT - 2; y++)
        for (int x = 2; x < GOODIX53XD_WIDTH - 2; x++, n++)
            sum += abs((int) on[y * GOODIX53XD_WIDTH + x] - (int) off[y * GOODIX53XD_WIDTH + x]);
    return sum / n;
}

/* Finger frame: OTP high DAC shifted to the current adjusted DAC, flags 0x41
 * (TX enabled + bit 0x40), mode 3. */
static void read_image_hv(FpDevice* dev, GoodixImageCallback cb, gpointer ssm)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    guint16 d[4];
    for (int i = 0; i < 4; i++)
        d[i] = (self->dach[i] + self->adj.dac - self->dach[0]) & 0x1ff;
    guint8 payload[] = {self->first_capture ? 0x01 : 0x41, 0x03,
                        d[0] & 0xff, d[0] >> 8, d[1] & 0xff, d[1] >> 8,
                        d[2] & 0xff, d[2] >> 8, d[3] & 0xff, d[3] >> 8};

    self->first_capture = FALSE;
    goodix_tls_read_image(dev, payload, sizeof(payload), cb, ssm);
}

/* Exposure control: compute the "press mean" of a finger frame and move the
 * DAC to keep it in 1100-2700; only react after 3 frames outside 800-3000. */
static void dac_adjust_after(FpiDeviceGoodixTls53XD* self,
                             const Goodix53xdPix* img)
{
    const Goodix53xdPix* bs = self->base;
    const int n = GOODIX53XD_FRAME_SIZE, w = GOODIX53XD_WIDTH,
              h = GOODIX53XD_HEIGHT;
    gint64 s_small = 0, s_big = 0;
    int n_small = 0, n_big = 0, over = 0;
    for (int i = 0; i < n; i++) {
        const int diff = bs[i] - img[i];
        if (diff < 0xed9) { s_small += diff; n_small++; }
        else { s_big += diff; n_big++; }
        over += img[i] > bs[i];
    }
    int thr = 0;
    if (n_big > 0)
        thr = 0xed8 - (int) ((s_big / n_big - (n_small ? s_small / n_small : 0)) / 4);
    gint64 sum = 0;
    int cnt = 0, nz = 0;
    for (int y = 1; y < h - 1; y++) {
        for (int x = 1; x < w - 1; x++) {
            const int i = y * w + x, v = img[i];
            nz += v != 0;
            if ((thr != 0 && thr <= bs[i] - v && (over * 10 <= n || v - bs[i] < 1)) ||
                v < 0xed9) {
                sum += v;
                cnt++;
            }
        }
    }
    const float area = (float) (w - 2) * (h - 2);
    const float r_nz = nz / area, r_inc = cnt / area;
    const int pm = cnt ? sum / cnt : 0;
    struct dac_adjust* a = &self->adj;
    int step = 0;

    if ((r_nz <= 0.95f || r_inc <= 0.4f) && r_nz > 0.95f)
        goto out;
    if (pm > 3000) {
        a->high++;
        a->low = 0;
        if (a->high >= 3) {
            a->adjusting = TRUE;
            step = MAX(1, (int) (MIN(300, pm - 2700) / a->slope));
        }
    }
    else if (pm < 800) {
        a->low++;
        a->high = 0;
        if (a->low >= 3) {
            a->adjusting = TRUE;
            step = -MAX(1, (int) (MIN(300, 1100 - pm) / a->slope));
        }
    }
    else if (a->adjusting && (pm > 2700 || pm < 1100)) {
        step = pm > 2700 ? MAX(1, (int) (MIN(300, pm - 2700) / a->slope))
                         : -MAX(1, (int) (MIN(300, 1100 - pm) / a->slope));
    }
    else {
        a->adjusting = FALSE;
        a->high = a->low = 0;
    }
    if (step)
        a->dac = CLAMP(a->dac + step, a->min, a->max);
out:
    fp_dbg("press_mean=%d dac=0x%x (bounds 0x%x-0x%x)", pm, a->dac, a->min,
           a->max);
}

/* The two initial FDT switches (zero thresholds) are required: without them
 * the sensor never enters image mode and the first read blocks forever. */
static const guint8 fdt_mode_zero_53xd_off[] = {
    0x0d, 0x01, 0x28, 0x01, 0x22, 0x01, 0x28, 0x01,
    0x24, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00
};

static const guint8 fdt_mode_zero_53xd_on[] = {
    0x0d, 0x01, 0x28, 0x01, 0x22, 0x01, 0x28, 0x01,
    0x24, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x01
};

// ---- CALIBRATION (base) SECTION START ----

enum cal_states {
    CAL_FDT_MODE_OFF,
    CAL_FDT_MODE_ON,
    CAL_REG_ON,
    CAL_IMG,
    CAL_REG_OFF,

    CAL_NUM,
};

static void on_cal_img(FpDevice* dev, guint8* data, guint16 length,
                       gpointer ssm, GError* error)
{
    if (error) {
        fpi_ssm_mark_failed(ssm, error);
        return;
    }
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    decode_frame(self->frame, data);
    const int mean = frame_mean(self->frame);

    /* Empty sensor in normal mode: mean ~2040. Anything far from that means
     * a finger is on the sensor: wait for it to leave. */
    if (mean >= 1200 && mean <= 2800) {
        memcpy(self->base, self->frame, GOODIX53XD_FRAME_SIZE * sizeof(Goodix53xdPix));
        self->blank_mean = mean;
        self->calibrated = TRUE;
        fp_dbg("calibration done: base mean=%d", mean);
    }
    else {
        self->cal_tries++;
        fp_warn("sensor not empty during calibration (mean=%d), waiting (%d/12)",
                mean, self->cal_tries);
        if (self->cal_tries > 12) {
            fpi_ssm_mark_failed(ssm, g_error_new(FP_DEVICE_ERROR, FP_DEVICE_ERROR_BUSY,
                                                 "sensor covered during calibration"));
            return;
        }
        self->cal_wait = TRUE;
    }
    fpi_ssm_next_state(ssm);
}

static void cal_reg_off_done(FpDevice* dev, gpointer ssm, GError* error)
{
    if (error) {
        fpi_ssm_mark_failed(ssm, error);
        return;
    }
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    if (self->calibrated) {
        fpi_ssm_mark_completed(ssm);
        return;
    }
    self->cal_wait = FALSE;
    fpi_ssm_jump_to_state_delayed(ssm, CAL_REG_ON, 400);
}

static void cal_run_state(FpiSsm* ssm, FpDevice* dev)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);

    switch (fpi_ssm_get_cur_state(ssm)) {
    case CAL_FDT_MODE_OFF:
        goodix_send_mcu_switch_to_fdt_mode(
            dev, (guint8*) fdt_mode_zero_53xd_off,
            sizeof(fdt_mode_zero_53xd_off), FALSE, NULL, check_none_cmd, ssm);
        break;

    case CAL_FDT_MODE_ON:
        goodix_send_mcu_switch_to_fdt_mode(
            dev, (guint8*) fdt_mode_zero_53xd_on,
            sizeof(fdt_mode_zero_53xd_on), TRUE, NULL, check_none_cmd, ssm);
        break;

    case CAL_REG_ON:
        if (self->cal_phase == CAL_PHASE_DONE) {
            /* Re-activation between enroll stages: the base is still valid
             * (it is refreshed every time the finger is lifted). */
            fp_dbg("calibration skipped (already done)");
            fpi_ssm_mark_completed(ssm);
            return;
        }
        goodix_send_write_sensor_register(dev, GOODIX53XD_REG_SENSOR,
                                          GOODIX53XD_REG_LIVE, check_none, ssm);
        break;

    case CAL_IMG:
        read_image_base(dev, on_cal_img, ssm);
        break;

    case CAL_REG_OFF:
        goodix_send_write_sensor_register(dev, GOODIX53XD_REG_SENSOR,
                                          GOODIX53XD_REG_IDLE, cal_reg_off_done, ssm);
        break;
    }
}

static void scan_start(FpiDeviceGoodixTls53XD* self);

static void cal_complete(FpiSsm* ssm, FpDevice* dev, GError* error)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    if (error)
        fp_err("calibration failed: %s", error->message);
    if (self->resuming) {
        /* Resume: the pending verify/identify continues where it was. */
        self->resuming = FALSE;
        fp_dbg("resume %s", error ? "failed" : "done");
        fpi_device_resume_complete(dev, error);
        if (!error && self->active)
            scan_start(self);
        return;
    }
    fpi_image_device_activate_complete(FP_IMAGE_DEVICE(dev), error);
}

static void start_calibration(FpDevice* dev)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);

    self->cal_phase = self->calibrated ? CAL_PHASE_DONE : CAL_PHASE_CHECK;
    self->cal_tries = 0;
    self->cal_wait = FALSE;
    self->first_capture = TRUE;
    fpi_ssm_start(fpi_ssm_new(dev, cal_run_state, CAL_NUM), cal_complete);
}

// ---- CALIBRATION SECTION END ----

// ---- SCAN SECTION START ----

enum scan_states {
    SCAN_REG_ON,
    SCAN_IMG,
    SCAN_REG_OFF,
    SCAN_FDT_LEVELS0, /* arm "always fire": the event reports rest levels */
    SCAN_FDT_LEVELS1,
    SCAN_FDT_ARM0,    /* arm real thresholds and wait for a finger */
    SCAN_FDT_ARM1,

    SCAN_NUM,
};

static guint16 fdt_encode(int level)
{
    const guint16 v = MAX(0, level);
    return ((v & 0xfffe) * 0x80) | (v >> 1);
}

/* [0x8c][1][4 low DAC words][8 x 16-bit thresholds][last byte: 0 then 1] */
static void fdt_build(FpiDeviceGoodixTls53XD* self, gboolean always, guint8 last)
{
    guint8* p = self->fdt_payload;
    p[0] = 0x8c;
    p[1] = 0x01;
    for (int i = 0; i < 4; i++) {
        p[2 + 2 * i] = self->dacl[i] & 0xff;
        p[3 + 2 * i] = self->dacl[i] >> 8;
    }
    for (int c = 0; c < 8; c++) {
        const guint16 t = always ? GOODIX53XD_FDT_ALWAYS
                                 : fdt_encode(self->fdt_levels[c] - GOODIX53XD_FDT_MARGIN);
        p[10 + 2 * c] = t & 0xff;
        p[11 + 2 * c] = t >> 8;
    }
    p[26] = last;
}

static void on_fdt_levels(FpDevice* dev, guint8* data, guint16 len, gpointer ssm,
                          GError* error)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    if (error) {
        fpi_ssm_mark_failed(ssm, error);
        return;
    }
    /* event: [bitmap][0x00ff][8 x 16-bit LE levels] */
    if (len < 20 || data[2] != 0xff) {
        fp_warn("FDT: unexpected event (%u bytes), falling back to image polling", len);
        self->fdt_ok = FALSE;
        self->scan_phase = SCAN_PHASE_POLL;
        fpi_ssm_jump_to_state(ssm, SCAN_REG_ON);
        return;
    }
    for (int c = 0; c < 8; c++)
        self->fdt_levels[c] = data[4 + 2 * c] | data[5 + 2 * c] << 8;
    fp_dbg("FDT rest levels: %u %u %u %u %u %u %u %u", self->fdt_levels[0],
           self->fdt_levels[1], self->fdt_levels[2], self->fdt_levels[3],
           self->fdt_levels[4], self->fdt_levels[5], self->fdt_levels[6],
           self->fdt_levels[7]);
    fpi_ssm_next_state(ssm);
}

static void on_fdt_event(FpDevice* dev, guint8* data, guint16 len, gpointer ssm,
                         GError* error)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    if (error) {
        fpi_ssm_mark_failed(ssm, error);
        return;
    }
    if (!self->active) {
        fpi_ssm_mark_completed(ssm);
        return;
    }
    fp_dbg("finger detected (FDT, %u bytes, channels 0x%02x)", len, len ? data[0] : 0);
    fpi_image_device_report_finger_status(FP_IMAGE_DEVICE(dev), TRUE);
    self->scan_phase = SCAN_PHASE_CAP;
    self->cap_n = 0;
    self->best_quality = -1;
    /* the finger just touched: let the contact settle */
    fpi_ssm_jump_to_state_delayed(ssm, SCAN_REG_ON, 80);
}

/* Preprocess a finger frame against the base + 0x1BB7 reference and keep the
 * best of CAP_FRAMES. */
static void process_cap_frame(FpiDeviceGoodixTls53XD* self)
{
    for (int i = 0; i != GOODIX53XD_FRAME_SIZE; ++i)
        self->residual[i] = (float) self->frame[i] -
                            ((float) self->base[i] + GOODIX53XD_OFFSET_HV);
    const int q = sigfm_preprocess_residual(self->residual, GOODIX53XD_WIDTH,
                                            GOODIX53XD_HEIGHT,
                                            GOODIX53XD_CROP_MARGIN, self->tmp_img);
    fp_dbg("finger frame %d/%d: quality %d, mean %d", self->cap_n + 1,
           GOODIX53XD_CAP_FRAMES, q, frame_mean(self->frame));
    if (q > self->best_quality) {
        self->best_quality = q;
        memcpy(self->best_img, self->tmp_img, GOODIX53XD_CROP_SIZE);
        memcpy(self->best_residual, self->residual,
               GOODIX53XD_FRAME_SIZE * sizeof(float));
        memcpy(self->best_raw, self->frame,
               GOODIX53XD_FRAME_SIZE * sizeof(Goodix53xdPix));
    }
    dac_adjust_after(self, self->frame);
}

static void deliver_image(FpiDeviceGoodixTls53XD* self)
{
    FpImageDevice* img_dev = FP_IMAGE_DEVICE(self);

    /* Optional debug dumps (raw finger frame, base, preprocessed image) for
     * offline analysis. Off unless GOODIX53XD_DUMP_DIR is set in fprintd's
     * environment: these files are images of the user's fingerprint and the
     * directory should be root-only (fprintd runs with PrivateTmp, so use
     * e.g. /var/lib/fprint/debug). */
    const char* dump_dir = g_getenv("GOODIX53XD_DUMP_DIR");
    if (dump_dir && *dump_dir && g_mkdir_with_parents(dump_dir, 0700) == 0) {
        int dump[GOODIX53XD_FRAME_SIZE];
        g_autofree char* p_raw = g_build_filename(dump_dir, "goodix53xd-raw.pgm", NULL);
        g_autofree char* p_base = g_build_filename(dump_dir, "goodix53xd-base.pgm", NULL);
        g_autofree char* p_final = g_build_filename(dump_dir, "goodix53xd-final.pgm", NULL);
        for (int i = 0; i != GOODIX53XD_FRAME_SIZE; ++i)
            dump[i] = self->best_raw[i];
        debug_dump_int_frame(p_raw, dump);
        for (int i = 0; i != GOODIX53XD_FRAME_SIZE; ++i)
            dump[i] = self->base[i];
        debug_dump_int_frame(p_base, dump);
        debug_dump_8u_frame(p_final, self->best_img, GOODIX53XD_CROP_W,
                            GOODIX53XD_CROP_H);
    }
    fp_dbg("capture quality=%d (min %d)", self->best_quality,
           GOODIX53XD_QUALITY_MIN);

    self->scan_done = TRUE;
    self->wait_lift = TRUE;

    if (self->best_quality < GOODIX53XD_QUALITY_MIN) {
        fpi_image_device_retry_scan(img_dev, FP_DEVICE_RETRY_CENTER_FINGER);
        fpi_image_device_report_finger_status(img_dev, FALSE);
        return;
    }
    FpImage* img = fp_image_new(GOODIX53XD_CROP_W, GOODIX53XD_CROP_H);
    memcpy(img->data, self->best_img, GOODIX53XD_CROP_SIZE);
    fpi_image_device_image_captured(img_dev, img);
    fpi_image_device_report_finger_status(img_dev, FALSE);
}

static void on_scan_img(FpDevice* dev, guint8* data, guint16 length,
                        gpointer ssm, GError* error)
{
    if (error) {
        fpi_ssm_mark_failed(ssm, error);
        return;
    }
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    decode_frame(self->frame, data);
    const int mean = frame_mean(self->frame);

    if (self->scan_phase == SCAN_PHASE_POLL && self->need_txoff) {
        const int d = base_txoff_diff(self->cand, self->frame);
        self->need_txoff = FALSE;
        if (d < GOODIX53XD_BASE_TXOFF_MAX) {
            memcpy(self->base, self->cand, GOODIX53XD_FRAME_SIZE * sizeof(Goodix53xdPix));
            fp_dbg("base refreshed: mean %d -> %d (TX-off diff %d)",
                   self->blank_mean, self->cand_mean, d);
            self->blank_mean = self->cand_mean;
            self->base_refresh = FALSE;
        }
        else
            fp_dbg("candidate base rejected: TX-off diff %d (max %d)", d,
                   GOODIX53XD_BASE_TXOFF_MAX);
        if (self->fdt_ok && !self->wait_lift &&
            (!self->base_refresh || ++self->poll_after_lift >= 4)) {
            self->base_refresh = FALSE;
            self->scan_phase = SCAN_PHASE_FDT;
        }
        fpi_ssm_next_state(ssm);
        return;
    }

    if (self->scan_phase == SCAN_PHASE_POLL) {
        if (self->wait_lift) {
            /* Require a lift before the next touch. */
            if (mean >= self->blank_mean - GOODIX53XD_FINGER_DELTA / 2) {
                fp_dbg("finger lifted, re-arming detection");
                self->wait_lift = FALSE;
                self->base_refresh = TRUE;
                self->poll_after_lift = 0;
                /* This frame is already empty and close to the base: use it
                 * as the candidate base (saves ~200 ms). */
                if (abs(mean - self->blank_mean) < GOODIX53XD_BASE_TOL) {
                    memcpy(self->cand, self->frame,
                           GOODIX53XD_FRAME_SIZE * sizeof(Goodix53xdPix));
                    self->cand_mean = mean;
                    self->need_txoff = TRUE;
                }
            }
        }
        else if (mean < self->blank_mean - GOODIX53XD_FINGER_DELTA) {
            fp_dbg("finger detected: mean=%d (base=%d)", mean, self->blank_mean);
            fpi_image_device_report_finger_status(FP_IMAGE_DEVICE(dev), TRUE);
            self->scan_phase = SCAN_PHASE_CAP;
            self->cap_n = 0;
            self->best_quality = -1;
            self->just_detected = TRUE;
        }
        else if (self->base_refresh && !self->need_txoff &&
                 abs(mean - self->blank_mean) < GOODIX53XD_BASE_TOL) {
            /* After each lift: candidate base, validated by the TX-off
             * frame that follows. */
            memcpy(self->cand, self->frame, GOODIX53XD_FRAME_SIZE * sizeof(Goodix53xdPix));
            self->cand_mean = mean;
            self->need_txoff = TRUE;
        }
        /* Base up to date (or 4 empty frames without a valid one): hand
         * over to hardware detection. */
        if (self->fdt_ok && !self->wait_lift && !self->need_txoff &&
            self->scan_phase == SCAN_PHASE_POLL &&
            (!self->base_refresh || ++self->poll_after_lift >= 4)) {
            self->base_refresh = FALSE;
            self->scan_phase = SCAN_PHASE_FDT;
        }
    }
    else if (mean > GOODIX53XD_LIFT_MEAN) {
        fp_dbg("finger lifted during capture (mean=%d), back to polling", mean);
        self->scan_phase = SCAN_PHASE_POLL;
    }
    else {
        process_cap_frame(self);
        self->cap_n++;
        if (self->cap_n >= GOODIX53XD_CAP_FRAMES)
            deliver_image(self);
    }
    fpi_ssm_next_state(ssm);
}

static void scan_reg_off_done(FpDevice* dev, gpointer ssm, GError* error)
{
    if (error) {
        fpi_ssm_mark_failed(ssm, error);
        return;
    }
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);

    if (self->scan_done || !self->active) {
        fpi_ssm_mark_completed(ssm);
        return;
    }
    if (self->just_detected) {
        /* Finger just detected, often still settling. */
        self->just_detected = FALSE;
        fpi_ssm_jump_to_state_delayed(ssm, SCAN_REG_ON, 150);
    }
    else if (self->scan_phase == SCAN_PHASE_FDT)
        fpi_ssm_jump_to_state(ssm, SCAN_FDT_LEVELS0);
    else if (self->scan_phase == SCAN_PHASE_POLL)
        fpi_ssm_jump_to_state_delayed(ssm, SCAN_REG_ON, GOODIX53XD_POLL_MS);
    else
        fpi_ssm_jump_to_state(ssm, SCAN_REG_ON);
}

static void scan_run_state(FpiSsm* ssm, FpDevice* dev)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);

    if (!self->active) {
        /* Deactivated during a delayed polling jump: finish without
         * touching the device (already closed). */
        fpi_ssm_mark_completed(ssm);
        return;
    }

    switch (fpi_ssm_get_cur_state(ssm)) {
    case SCAN_REG_ON:
        if (self->scan_phase == SCAN_PHASE_FDT) {
            fpi_ssm_jump_to_state(ssm, SCAN_FDT_LEVELS0);
            return;
        }
        goodix_send_write_sensor_register(
            dev, GOODIX53XD_REG_SENSOR,
            self->scan_phase == SCAN_PHASE_CAP && self->hv_reg ? GOODIX53XD_REG_HV
                                                               : GOODIX53XD_REG_LIVE,
            check_none, ssm);
        break;

    case SCAN_IMG:
        if (self->scan_phase == SCAN_PHASE_CAP)
            read_image_hv(dev, on_scan_img, ssm);
        else if (self->need_txoff)
            read_image_base_txoff(dev, on_scan_img, ssm);
        else
            read_image_base(dev, on_scan_img, ssm);
        break;

    case SCAN_REG_OFF:
        goodix_send_write_sensor_register(dev, GOODIX53XD_REG_SENSOR,
                                          GOODIX53XD_REG_IDLE,
                                          scan_reg_off_done, ssm);
        break;

    case SCAN_FDT_LEVELS0:
        fdt_build(self, TRUE, 0);
        goodix_send_mcu_switch_to_fdt_down(dev, self->fdt_payload, sizeof self->fdt_payload,
                                           FALSE, NULL, check_none_cmd, ssm);
        break;

    case SCAN_FDT_LEVELS1:
        fdt_build(self, TRUE, 1);
        goodix_send_mcu_switch_to_fdt_down(dev, self->fdt_payload, sizeof self->fdt_payload,
                                           TRUE, NULL, on_fdt_levels, ssm);
        break;

    case SCAN_FDT_ARM0:
        fdt_build(self, FALSE, 0);
        goodix_send_mcu_switch_to_fdt_down(dev, self->fdt_payload, sizeof self->fdt_payload,
                                           FALSE, NULL, check_none_cmd, ssm);
        break;

    case SCAN_FDT_ARM1:
        fdt_build(self, FALSE, 1);
        fp_dbg("FDT armed, waiting for finger");
        goodix_send_mcu_switch_to_fdt_down(dev, self->fdt_payload, sizeof self->fdt_payload,
                                           TRUE, NULL, on_fdt_event, ssm);
        break;
    }
}


static gboolean scan_restart_cb(gpointer data)
{
    FpiDeviceGoodixTls53XD* self = data;
    if (self->active && !self->scanning)
        scan_start(self);
    return G_SOURCE_REMOVE;
}

static void scan_complete(FpiSsm* ssm, FpDevice* dev, GError* error)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);

    self->scanning = FALSE;
    if (error) {
        /* Never leave the sensor deaf: a timed-out command (e.g. main loop
         * busy matching) must not freeze enrollment or unlock. Restart. */
        fp_warn("scan interrupted: %s, restarting", error->message);
        g_error_free(error);
        if (self->active && !self->scan_done) {
            self->rearm_pending = FALSE;
            g_timeout_add(100, scan_restart_cb, self);
        }
        return;
    }
    fp_dbg("finished scan");
    /* fprintd asked for a finger again (next stage or retry) while this scan
     * was finishing: re-arm now, or nothing listens to the sensor anymore. */
    if (self->rearm_pending && self->active) {
        self->rearm_pending = FALSE;
        scan_start(self);
    }
}

static void scan_start(FpiDeviceGoodixTls53XD* self)
{
    if (self->scanning) {
        self->rearm_pending = TRUE;
        return;
    }
    self->rearm_pending = FALSE;
    self->scanning = TRUE;
    self->scan_done = FALSE;
    self->just_detected = FALSE;
    self->need_txoff = FALSE;
    self->scan_phase = self->fdt_ok && !self->wait_lift ? SCAN_PHASE_FDT : SCAN_PHASE_POLL;
    fpi_ssm_start(fpi_ssm_new(FP_DEVICE(self), scan_run_state, SCAN_NUM),
                  scan_complete);
}

// ---- SCAN SECTION END ----

// ---- DEV SECTION START ----

static void dev_init(FpImageDevice *img_dev) {
  FpDevice *dev = FP_DEVICE(img_dev);
  GError *error = NULL;

  if (goodix_dev_init(dev, &error)) {
    fpi_image_device_open_complete(img_dev, error);
    return;
  }

  fpi_image_device_open_complete(img_dev, NULL);
}

static void dev_deinit(FpImageDevice *img_dev) {
  FpDevice *dev = FP_DEVICE(img_dev);
  GError *error = NULL;

  if (goodix_dev_deinit(dev, &error)) {
    fpi_image_device_close_complete(img_dev, error);
    return;
  }

  fpi_image_device_close_complete(img_dev, NULL);
}

static void dev_activate(FpImageDevice *img_dev) {
    FpDevice* dev = FP_DEVICE(img_dev);

    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(img_dev);
    self->active = TRUE;
    self->scanning = FALSE;
    self->scan_done = FALSE;
    /* wait_lift deliberately survives re-activation: after an enroll stage
     * the device is re-activated while the finger is still down, and a lift
     * is still required before the next touch. */
    self->just_detected = FALSE;
    self->rearm_pending = FALSE;
    GError* error = NULL;
    if (!load_psk(self, &error)) {
        self->active = FALSE;
        fpi_image_device_activate_complete(img_dev, error);
        return;
    }
    fpi_ssm_start(fpi_ssm_new(dev, activate_run_state, ACTIVATE_NUM_STATES),
                  activate_complete);
}

static void dev_change_state(FpImageDevice* img_dev, FpiImageDeviceState state)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(img_dev);
    G_DEBUG_HERE();

    if (state == FPI_IMAGE_DEVICE_STATE_AWAIT_FINGER_ON) {
        scan_start(self);
    }
}

static void dev_deactivate(FpImageDevice *img_dev) {
    FpDevice* dev = FP_DEVICE(img_dev);
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(img_dev);

    self->active = FALSE;
    goodix_reset_state(dev);
    GError* error = NULL;
    goodix_shutdown_tls(dev, &error);
    fpi_image_device_deactivate_complete(img_dev, error);
}

/* System suspend during a verify (locked screen, lid closed): without these
 * two hooks fprintd cancels the verify ("Cannot run while suspended") and
 * lock screens drop the fingerprint option on resume. Stop the sensor
 * cleanly, then redo the whole activation on resume (reset, TLS, config,
 * fresh base); the pending verify continues. */
static void dev_suspend(FpDevice* dev)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);
    GError* error = NULL;

    fp_dbg("suspend: stopping sensor");
    goodix_reset_state(dev);  /* drop the pending FDT wait */
    self->scanning = FALSE;
    self->rearm_pending = FALSE;
    goodix_shutdown_tls(dev, &error);
    if (error) {
        fp_warn("TLS shutdown before suspend: %s", error->message);
        g_clear_error(&error);
    }
    fpi_device_suspend_complete(dev, NULL);
}

static void dev_resume(FpDevice* dev)
{
    FpiDeviceGoodixTls53XD* self = FPI_DEVICE_GOODIXTLS53XD(dev);

    fp_dbg("resume: re-activating sensor");
    self->resuming = TRUE;
    self->calibrated = FALSE;  /* fresh base: temperature may have changed */
    self->wait_lift = FALSE;
    self->scan_done = FALSE;
    GError* error = NULL;
    if (!load_psk(self, &error)) {
        self->resuming = FALSE;
        fpi_device_resume_complete(dev, error);
        return;
    }
    fpi_ssm_start(fpi_ssm_new(dev, activate_run_state, ACTIVATE_NUM_STATES),
                  activate_complete);
}

// ---- DEV SECTION END ----

static void fpi_device_goodixtls53xd_init(FpiDeviceGoodixTls53XD* self)
{
    self->base = g_malloc0(GOODIX53XD_FRAME_SIZE * sizeof(Goodix53xdPix));
    self->cand = g_malloc0(GOODIX53XD_FRAME_SIZE * sizeof(Goodix53xdPix));
    self->frame = g_malloc(GOODIX53XD_FRAME_SIZE * sizeof(Goodix53xdPix));
    self->residual = g_malloc(GOODIX53XD_FRAME_SIZE * sizeof(float));
    self->best_residual = g_malloc(GOODIX53XD_FRAME_SIZE * sizeof(float));
    self->best_img = g_malloc(GOODIX53XD_CROP_SIZE);
    self->tmp_img = g_malloc(GOODIX53XD_CROP_SIZE);
    self->best_raw = g_malloc(GOODIX53XD_FRAME_SIZE * sizeof(Goodix53xdPix));
    self->fdt_ok = TRUE;
}

static void fpi_device_goodixtls53xd_class_init(
    FpiDeviceGoodixTls53XDClass *class) {
  FpiDeviceGoodixTlsClass *gx_class = FPI_DEVICE_GOODIXTLS_CLASS(class);
  FpDeviceClass *dev_class = FP_DEVICE_CLASS(class);
  FpImageDeviceClass *img_dev_class = FP_IMAGE_DEVICE_CLASS(class);

  gx_class->interface = GOODIX_53XD_INTERFACE;
  gx_class->ep_in = GOODIX_53XD_EP_IN;
  gx_class->ep_out = GOODIX_53XD_EP_OUT;

  dev_class->id = "goodixtls53xd";
  dev_class->full_name = "Goodix TLS Fingerprint Sensor 53XD";
  dev_class->type = FP_DEVICE_TYPE_USB;
  dev_class->id_table = id_table;

  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  /* 15 touches for coverage; template learning then adds safe poses. */
  dev_class->nr_enroll_stages = 15;
  /* No thermal throttling: while waiting the sensor sits in hardware finger
   * detection (FDT) with no image traffic, so it does not heat up. With the
   * default model libfprint cancels any wait longer than 3 minutes ("Device
   * disabled to prevent overheating") and lock screens that keep the sensor
   * listening (timeout=-1) lose the fingerprint option. */
  dev_class->temp_hot_seconds = -1;

  img_dev_class->algorithm = FPI_DEVICE_ALGO_SIGFM;
  /* Score = elastic index x1000. The actual accept rule (>= 970, or 3
   * templates >= 900) lives in fpi_print_sigfm_match(). */
  img_dev_class->score_threshold = 700;
  img_dev_class->img_width = GOODIX53XD_CROP_W;
  img_dev_class->img_height = GOODIX53XD_CROP_H;

  img_dev_class->img_open = dev_init;
  img_dev_class->img_close = dev_deinit;
  img_dev_class->activate = dev_activate;
  img_dev_class->change_state = dev_change_state;
  img_dev_class->deactivate = dev_deactivate;
  dev_class->suspend = dev_suspend;
  dev_class->resume = dev_resume;

  fpi_device_class_auto_initialize_features(dev_class);
}
