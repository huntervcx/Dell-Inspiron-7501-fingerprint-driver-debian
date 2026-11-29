/*
 * Tests of the pure helpers of the goodixtls53xd driver: OTP decoding and
 * chip configuration, config checksum, 12-bit frame unpacking, FDT
 * threshold encoding, base validation and exposure control.
 *
 * The helpers are static, so the driver source is included here: the driver
 * itself is not modified for the tests.
 */

#include "drivers/goodixtls/goodix53xd.c"

#include <glib.h>

/* --- helpers ------------------------------------------------------------ */

static guint16
cfg_word (const guint8 *cfg, int o)
{
  return cfg[o] | cfg[o + 1] << 8;
}

/* Value of register @reg in config section @section (same table layout as
 * cfg_set_reg), or -1. Written independently from the driver code. */
static int
cfg_get (const guint8 *cfg, int section, guint16 reg)
{
  int start = cfg[2 * section + 1], len = cfg[2 * section + 2];

  for (int o = start; o + 3 < start + len; o += 4)
    if (cfg_word (cfg, o) == reg)
      return cfg_word (cfg, o + 2);
  return -1;
}

static void
check_cfg_checksum (const guint8 *cfg)
{
  guint16 sum = 0xa5a5;

  /* the 128 words, checksum included, add up to 0xa5a5 + 0 */
  for (int i = 0; i < 128; i++)
    sum += cfg_word (cfg, 2 * i);
  g_assert_cmpuint (sum, ==, 0);
}

/* --- cfg_checksum / cfg_set_reg ----------------------------------------- */

static void
test_template_checksum (void)
{
  guint8 cfg[256];

  /* The stored template does not carry a valid checksum (the driver always
   * recomputes it after patching), but the checksum function must make any
   * config valid. */
  g_assert_cmpuint (sizeof goodix_53xd_config_template, ==, 256);
  memcpy (cfg, goodix_53xd_config_template, sizeof cfg);
  guint16 s = cfg_checksum (cfg);
  cfg[254] = s & 0xff;
  cfg[255] = s >> 8;
  check_cfg_checksum (cfg);
  /* the checksum covers the first 127 words only */
  cfg[254] ^= 0xff;
  g_assert_cmpuint (cfg_checksum (cfg), ==, s);
  cfg[0] ^= 1;
  g_assert_cmpuint (cfg_checksum (cfg), !=, s);
}

static void
test_cfg_set_reg (void)
{
  guint8 cfg[256];

  memcpy (cfg, goodix_53xd_config_template, sizeof cfg);
  const int before4 = cfg_get (cfg, 4, 0x5c), before2 = cfg_get (cfg, 2, 0x5c);

  g_assert_cmpint (before4, >=, 0);
  g_assert_cmpint (before2, >=, 0);
  cfg_set_reg (cfg, 4, 0x5c, 0x1234);
  g_assert_cmpint (cfg_get (cfg, 4, 0x5c), ==, 0x1234);
  g_assert_cmpint (cfg_get (cfg, 2, 0x5c), ==, before2);   /* other section untouched */

  /* Only that register changed (4 bytes at most differ from the template). */
  int diff = 0;
  for (int i = 0; i < 256; i++)
    diff += cfg[i] != goodix_53xd_config_template[i];
  g_assert_cmpint (diff, <=, 2);

  /* checksum invariant after patching and re-summing */
  guint16 s = cfg_checksum (cfg);
  cfg[254] = s & 0xff;
  cfg[255] = s >> 8;
  check_cfg_checksum (cfg);

  /* unknown register: nothing changes, nothing written out of the section */
  guint8 snap[256];
  memcpy (snap, cfg, sizeof snap);
  g_test_expect_message ("libfprint-goodixtls53xd", G_LOG_LEVEL_WARNING, "*not found*");
  cfg_set_reg (cfg, 4, 0xfffe, 0x1111);
  g_test_assert_expected_messages ();
  g_assert_cmpmem (cfg, 256, snap, 256);

  /* every section index of the table, with every register it holds */
  for (int sec = 0; sec < 8; sec++)
    {
      int start = cfg[2 * sec + 1], len = cfg[2 * sec + 2];

      if (start < 0x10 || start + len > 254)
        continue;               /* not a section of the table */
      for (int o = start; o + 3 < start + len; o += 4)
        {
          guint8 c2[256];
          guint16 reg = cfg_word (cfg, o);

          memcpy (c2, cfg, sizeof c2);
          cfg_set_reg (c2, sec, reg, 0xabcd);
          g_assert_cmpint (cfg_get (c2, sec, reg), ==, 0xabcd);
        }
    }
}

/* --- OTP decoding ------------------------------------------------------- */

static void
test_otp_minimal (void)
{
  FpiDeviceGoodixTls53XD self = { 0 };
  guint8 otp[64] = { 0 };

  /* empty OTP: no DAC, template config untouched */
  self.otp = otp;
  goodix53xd_chip_config (&self);
  for (int i = 0; i < 4; i++)
    {
      g_assert_cmpuint (self.dach[i], ==, 0);
      g_assert_cmpuint (self.dacl[i], ==, 0);
    }
  g_assert_false (self.hv_reg);
  /* delta default (v & 0x3e == 0 -> 0xd) is applied, tcodes are not */
  g_assert_cmpint (cfg_get (self.config, 2, 0x82), ==, 0x0d80);
  g_assert_cmpint (cfg_get (self.config, 4, 0x5c), ==,
                   cfg_get (goodix_53xd_config_template, 4, 0x5c));
  check_cfg_checksum (self.config);
  g_assert_cmpfloat (self.adj.slope, ==, 74.0f);
  g_assert_cmpint (self.adj.dac, ==, 0);
  g_assert_cmpint (self.adj.min, ==, 0);
  g_assert_cmpint (self.adj.max, ==, 800 / 74 + 1);
}

static void
test_otp_first_block (void)
{
  FpiDeviceGoodixTls53XD self = { 0 };
  guint8 otp[64] = { 0 };

  /* only the "generic" block (bytes 0x11, 0x16, 0x1f) */
  otp[0x11] = 0x41;
  otp[0x16] = 0x23;
  otp[0x1f] = 0x45;
  otp[0x1b] = 0x30;               /* image tcode = 0x60 */
  otp[0x20] = 0x11;               /* FDT tcode */
  self.otp = otp;
  goodix53xd_chip_config (&self);

  g_assert_cmpuint (self.dach[0], ==, 0x123);   /* 0x4123 & 0x1ff */
  g_assert_cmpuint (self.dacl[0], ==, 0x145);   /* (0x41 & 0x40) << 2 | 0x45 */
  g_assert_false (self.hv_reg);
  g_assert_cmpint (cfg_get (self.config, 4, 0x5c), ==, 0x60);
  g_assert_cmpint (cfg_get (self.config, 2, 0x5c), ==, 0x11);
  g_assert_cmpint (cfg_get (self.config, 2, 0x82), ==, 0x0d80);
  g_assert_cmpint (cfg_get (self.config, 2, 0x56), ==,
                   cfg_get (goodix_53xd_config_template, 2, 0x56));
  check_cfg_checksum (self.config);

  /* exposure control parameters */
  g_assert_cmpfloat_with_epsilon (self.adj.slope, 0x60 * 0.326f, 1e-4);
  g_assert_cmpint (self.adj.dac, ==, 0x123);
  g_assert_cmpint (self.adj.min, ==, 0x123 - (int) (300 / self.adj.slope) - 1);
  g_assert_cmpint (self.adj.max, ==, 0x123 + (int) (800 / self.adj.slope) + 1);
}

static void
test_otp_full (void)
{
  FpiDeviceGoodixTls53XD self = { 0 };
  guint8 otp[64] = { 0 };

  /* generic block present, then overridden by the "v" block */
  otp[0x11] = 0x41; otp[0x16] = 0x23; otp[0x1f] = 0x45;
  otp[0x17] = 0xe5;               /* HV bit, 0x40, bit 0, (v & 0x3e) = 0x24 */
  otp[0x1a] = 0x77; otp[0x21] = 0x33;
  otp[0x28] = 0xfe;               /* all the t bits, fdt_offset = 3 */
  otp[0x29] = 0x05; otp[0x2c] = 0x06;
  otp[0x2a] = 0x07; otp[0x2d] = 0x08;
  otp[0x2b] = 0x09; otp[0x2e] = 0x0a;
  otp[0x1b] = 0x20;               /* tcode 0x40 */
  otp[0x20] = 0x15;
  self.otp = otp;
  goodix53xd_chip_config (&self);

  g_assert_true (self.hv_reg);
  g_assert_cmpuint (self.dacl[0], ==, 0x133);   /* (v & 0x40) << 2 | 0x33 */
  g_assert_cmpuint (self.dach[0], ==, 0x177);   /* (v & 1) << 8 | 0x77 */
  g_assert_cmpuint (self.dacl[1], ==, 0x005);   /* (0xfe05) & 0x1ff */
  g_assert_cmpuint (self.dach[1], ==, 0x106);   /* (t & 8) << 5 | b */
  g_assert_cmpuint (self.dacl[2], ==, 0x107);   /* (t & 2) << 7 | b */
  g_assert_cmpuint (self.dach[2], ==, 0x108);   /* (t & 0x10) << 4 | b */
  g_assert_cmpuint (self.dacl[3], ==, 0x109);   /* (t & 4) << 6 | b */
  g_assert_cmpuint (self.dach[3], ==, 0x10a);   /* (t & 0x20) << 3 | b */
  /* delta = (((0xe5 & 0x3e) >> 1) + 1) / 3 = (18 + 1) / 3 = 6 */
  g_assert_cmpint (cfg_get (self.config, 2, 0x82), ==, 6 << 8 | 0x80);
  g_assert_cmpint (cfg_get (self.config, 2, 0x56), ==, 3 + 0x1406);
  g_assert_cmpint (cfg_get (self.config, 4, 0x5c), ==, 0x40);
  g_assert_cmpint (cfg_get (self.config, 2, 0x5c), ==, 0x15);
  check_cfg_checksum (self.config);
  g_assert_cmpint (self.adj.dac, ==, 0x177);
  g_assert_cmpint (self.adj.max, <=, 0x1ff);

  /* DAC values never exceed 9 bits, whatever the OTP says */
  memset (otp, 0xff, sizeof otp);
  goodix53xd_chip_config (&self);
  for (int i = 0; i < 4; i++)
    {
      g_assert_cmpuint (self.dach[i], <=, 0x1ff);
      g_assert_cmpuint (self.dacl[i], <=, 0x1ff);
    }
  g_assert_cmpint (self.adj.min, >=, 0);
  g_assert_cmpint (self.adj.max, <=, 0x1ff);
  g_assert_cmpint (self.adj.min, <=, self.adj.max);
  check_cfg_checksum (self.config);
}

/* Every possible value of each OTP byte that feeds the decoding, one at a
 * time and in random combinations: checksum invariant, bounded DACs,
 * sane exposure parameters. */
static void
test_otp_exhaustive (void)
{
  FpiDeviceGoodixTls53XD self = { 0 };
  guint8 otp[64] = { 0 };
  GRand *r = g_rand_new_with_seed (42);
  const int bytes[] = { 0x11, 0x16, 0x17, 0x1a, 0x1b, 0x1f, 0x20, 0x21, 0x28,
                        0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e };

  self.otp = otp;
  for (guint k = 0; k < G_N_ELEMENTS (bytes); k++)
    for (int v = 0; v < 256; v++)
      {
        memset (otp, 0x5a, sizeof otp);
        otp[bytes[k]] = v;
        goodix53xd_chip_config (&self);
        check_cfg_checksum (self.config);
      }
  for (int it = 0; it < 5000; it++)
    {
      for (int i = 0; i < 64; i++)
        otp[i] = g_rand_int (r);
      goodix53xd_chip_config (&self);
      check_cfg_checksum (self.config);
      for (int i = 0; i < 4; i++)
        {
          g_assert_cmpuint (self.dach[i], <=, 0x1ff);
          g_assert_cmpuint (self.dacl[i], <=, 0x1ff);
        }
      g_assert_cmpint (self.adj.min, >=, 0);
      g_assert_cmpint (self.adj.max, <=, 0x1ff);
      g_assert_cmpint (self.adj.dac, >=, 0);
      g_assert_cmpfloat (self.adj.slope, >, 0.0f);
    }
  g_rand_free (r);
}

/* --- frame decoding ----------------------------------------------------- */

/* Encoder written from the packing formula: 4 samples of 12 bits in 6 bytes
 *   b0 = p0[11:8] | p1[3:0] << 4   b1 = p0[7:0]   b2 = p2[7:0]
 *   b3 = p1[11:4]                  b4 = p3[11:4]  b5 = p2[11:8] | p3[3:0] << 4 */
static void
encode_frame (const Goodix53xdPix *pix, guint8 *raw)
{
  for (int i = 0; i < GOODIX53XD_FRAME_SIZE; i += 4, raw += 6)
    {
      const guint p0 = pix[i], p1 = pix[i + 1], p2 = pix[i + 2], p3 = pix[i + 3];

      raw[0] = (p0 >> 8) | (p1 & 0xf) << 4;
      raw[1] = p0 & 0xff;
      raw[2] = p2 & 0xff;
      raw[3] = p1 >> 4;
      raw[4] = p3 >> 4;
      raw[5] = (p2 >> 8) | (p3 & 0xf) << 4;
    }
}

static void
test_decode_frame (void)
{
  const gsize raw_size = (GOODIX53XD_RAW_FRAME_SIZE);
  GRand *r = g_rand_new_with_seed (7);

  g_assert_cmpuint (raw_size, ==, GOODIX53XD_FRAME_SIZE / 4 * 6);
  for (int it = 0; it < 50; it++)
    {
      Goodix53xdPix *pix = g_new (Goodix53xdPix, GOODIX53XD_FRAME_SIZE);
      Goodix53xdPix *out = g_new0 (Goodix53xdPix, GOODIX53XD_FRAME_SIZE);
      guint8 *raw = g_malloc (raw_size);

      for (int i = 0; i < GOODIX53XD_FRAME_SIZE; i++)
        {
          switch (it)
            {
            case 0: pix[i] = 0; break;
            case 1: pix[i] = 0xfff; break;
            case 2: pix[i] = i & 0xfff; break;
            default: pix[i] = g_rand_int (r) & 0xfff;
            }
        }
      encode_frame (pix, raw);
      decode_frame (out, raw);
      g_assert_cmpmem (out, GOODIX53XD_FRAME_SIZE * sizeof *out, pix,
                       GOODIX53XD_FRAME_SIZE * sizeof *pix);
      g_free (pix);
      g_free (out);
      g_free (raw);
    }

  /* arbitrary raw bytes decode to 12-bit samples */
  guint8 *raw = g_malloc (raw_size);
  Goodix53xdPix *out = g_new (Goodix53xdPix, GOODIX53XD_FRAME_SIZE);
  for (gsize i = 0; i < raw_size; i++)
    raw[i] = g_rand_int (r);
  decode_frame (out, raw);
  for (int i = 0; i < GOODIX53XD_FRAME_SIZE; i++)
    g_assert_cmpuint (out[i], <=, 0xfff);
  g_free (raw);
  g_free (out);
  g_rand_free (r);
}

static void
test_frame_mean (void)
{
  Goodix53xdPix *f = g_new (Goodix53xdPix, GOODIX53XD_FRAME_SIZE);

  for (int i = 0; i < GOODIX53XD_FRAME_SIZE; i++)
    f[i] = 0xfff;
  g_assert_cmpint (frame_mean (f), ==, 0xfff);   /* no 32-bit overflow */
  for (int i = 0; i < GOODIX53XD_FRAME_SIZE; i++)
    f[i] = i % 2 ? 100 : 200;
  g_assert_cmpint (frame_mean (f), ==, 150);
  g_free (f);
}

/* --- FDT ---------------------------------------------------------------- */

static void
test_fdt_encode (void)
{
  g_assert_cmpuint (fdt_encode (0), ==, 0);
  g_assert_cmpuint (fdt_encode (-5), ==, 0);
  g_assert_cmpuint (fdt_encode (-100000), ==, 0);
  /* the "level 340" threshold is the documented 0xaaaa */
  g_assert_cmpuint (fdt_encode (340), ==, GOODIX53XD_FDT_ALWAYS);
  g_assert_cmpuint (fdt_encode (1), ==, 0);
  g_assert_cmpuint (fdt_encode (2), ==, 0x80 * 2 | 1);
  g_assert_cmpuint (fdt_encode (3), ==, 0x80 * 2 | 1);
  /* formula for every level of the sensor's useful range */
  for (int l = 0; l < 512; l++)
    g_assert_cmpuint (fdt_encode (l), ==, ((l & ~1) << 7) | (l >> 1));
  /* monotonic by steps of two */
  for (int l = 0; l < 510; l += 2)
    g_assert_cmpuint (fdt_encode (l + 2), >, fdt_encode (l));
}

static void
test_fdt_build (void)
{
  FpiDeviceGoodixTls53XD self = { 0 };

  for (int i = 0; i < 4; i++)
    self.dacl[i] = 0x100 + i * 0x11;
  for (int c = 0; c < 8; c++)
    self.fdt_levels[c] = 340 + c;

  memset (self.fdt_payload, 0x55, sizeof self.fdt_payload);
  fdt_build (&self, TRUE, 0);
  g_assert_cmpuint (self.fdt_payload[0], ==, 0x8c);
  g_assert_cmpuint (self.fdt_payload[1], ==, 0x01);
  for (int i = 0; i < 4; i++)
    {
      g_assert_cmpuint (self.fdt_payload[2 + 2 * i], ==, self.dacl[i] & 0xff);
      g_assert_cmpuint (self.fdt_payload[3 + 2 * i], ==, self.dacl[i] >> 8);
    }
  for (int c = 0; c < 8; c++)
    g_assert_cmpuint (cfg_word (self.fdt_payload, 10 + 2 * c), ==, 0xaaaa);
  g_assert_cmpuint (self.fdt_payload[26], ==, 0);

  fdt_build (&self, FALSE, 1);
  for (int c = 0; c < 8; c++)
    g_assert_cmpuint (cfg_word (self.fdt_payload, 10 + 2 * c), ==,
                      fdt_encode (340 + c - GOODIX53XD_FDT_MARGIN));
  g_assert_cmpuint (self.fdt_payload[26], ==, 1);

  /* rest levels below the margin must not wrap around */
  for (int c = 0; c < 8; c++)
    self.fdt_levels[c] = c;
  fdt_build (&self, FALSE, 1);
  for (int c = 0; c < 8; c++)
    g_assert_cmpuint (cfg_word (self.fdt_payload, 10 + 2 * c), ==, 0);
  g_assert_cmpuint (sizeof self.fdt_payload, ==, 27);
}

/* --- FDT rest-level event parsing ------------------------------------------ */

static int g_ssm_state_seen = -1;

static void
fdt_ssm_handler (FpiSsm *ssm, FpDevice *dev)
{
  g_ssm_state_seen = fpi_ssm_get_cur_state (ssm);
}

static void
fdt_ssm_done (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  g_clear_error (&error);
}

static void
run_fdt_levels (FpiDeviceGoodixTls53XD *self, const guint8 *ev, gsize len,
                gboolean *advanced)
{
  FpDevice *dev = FP_DEVICE (self);
  FpiSsm *ssm = fpi_ssm_new (dev, fdt_ssm_handler, SCAN_NUM);
  guint8 *data = g_memdup2 (ev, len ? len : 1);   /* exact size for ASan */

  g_ssm_state_seen = -1;
  fpi_ssm_start (ssm, fdt_ssm_done);
  g_assert_cmpint (g_ssm_state_seen, ==, 0);
  self->fdt_ok = TRUE;
  on_fdt_levels (dev, data, len, ssm, NULL);
  /* next state -> advanced; fallback -> jump to SCAN_REG_ON, fdt_ok cleared */
  *advanced = g_ssm_state_seen == 1;
  fpi_ssm_mark_completed (ssm);   /* frees it */
  g_free (data);
}

static void
test_fdt_levels (void)
{
  FpiDeviceGoodixTls53XD *self = g_object_new (fpi_device_goodixtls53xd_get_type (), NULL);
  guint8 ev[20] = { 0x01, 0x00, 0xff, 0x00 };
  gboolean adv;

  for (int c = 0; c < 8; c++)
    {
      ev[4 + 2 * c] = (340 + c) & 0xff;
      ev[5 + 2 * c] = (340 + c) >> 8;
    }
  g_test_expect_message ("libfprint-goodixtls53xd", G_LOG_LEVEL_DEBUG, "*FDT rest levels*");
  run_fdt_levels (self, ev, sizeof ev, &adv);
  g_test_assert_expected_messages ();
  g_assert_true (adv);
  for (int c = 0; c < 8; c++)
    g_assert_cmpuint (self->fdt_levels[c], ==, 340 + c);
  g_assert_true (self->fdt_ok);

  /* every truncation (and a wrong marker) falls back to polling and never
   * reads past the end of the event */
  for (gsize n = 0; n < sizeof ev; n++)
    {
      g_test_expect_message ("libfprint-goodixtls53xd", G_LOG_LEVEL_WARNING, "*unexpected event*");
      run_fdt_levels (self, ev, n, &adv);
      g_test_assert_expected_messages ();
      g_assert_false (adv);
      g_assert_false (self->fdt_ok);
    }
  ev[2] = 0x00;
  g_test_expect_message ("libfprint-goodixtls53xd", G_LOG_LEVEL_WARNING, "*unexpected event*");
  run_fdt_levels (self, ev, sizeof ev, &adv);
  g_test_assert_expected_messages ();
  g_assert_false (adv);

  /* a longer event is fine */
  guint8 big[64] = { 0 };
  big[2] = 0xff;
  g_test_expect_message ("libfprint-goodixtls53xd", G_LOG_LEVEL_DEBUG, "*FDT rest levels*");
  run_fdt_levels (self, big, sizeof big, &adv);
  g_test_assert_expected_messages ();
  g_assert_true (adv);
  /* The driver has no finalize(): its buffers are never freed when the
   * device object goes away (known, harmless in practice: devices live as
   * long as the daemon). Free them here so that LeakSanitizer stays useful. */
  g_clear_pointer (&self->base, g_free);
  g_clear_pointer (&self->cand, g_free);
  g_clear_pointer (&self->frame, g_free);
  g_clear_pointer (&self->residual, g_free);
  g_clear_pointer (&self->best_residual, g_free);
  g_clear_pointer (&self->best_img, g_free);
  g_clear_pointer (&self->tmp_img, g_free);
  g_clear_pointer (&self->best_raw, g_free);
  g_object_unref (self);
}

/* --- base validation ----------------------------------------------------- */

static void
test_base_txoff_diff (void)
{
  Goodix53xdPix *a = g_new0 (Goodix53xdPix, GOODIX53XD_FRAME_SIZE);
  Goodix53xdPix *b = g_new0 (Goodix53xdPix, GOODIX53XD_FRAME_SIZE);

  for (int i = 0; i < GOODIX53XD_FRAME_SIZE; i++)
    a[i] = b[i] = 1000;
  g_assert_cmpint (base_txoff_diff (a, b), ==, 0);

  for (int i = 0; i < GOODIX53XD_FRAME_SIZE; i++)
    b[i] = 1005;
  g_assert_cmpint (base_txoff_diff (a, b), ==, 5);
  g_assert_cmpint (base_txoff_diff (b, a), ==, 5);    /* symmetric */

  /* extreme values: no overflow, bounded by 0xfff */
  for (int i = 0; i < GOODIX53XD_FRAME_SIZE; i++)
    {
      a[i] = 0;
      b[i] = 0xfff;
    }
  g_assert_cmpint (base_txoff_diff (a, b), ==, 0xfff);

  /* the 2 px border is ignored */
  for (int i = 0; i < GOODIX53XD_FRAME_SIZE; i++)
    a[i] = b[i] = 700;
  for (int x = 0; x < GOODIX53XD_WIDTH; x++)
    {
      b[x] = 4000;
      b[GOODIX53XD_WIDTH + x] = 4000;
      b[(GOODIX53XD_HEIGHT - 1) * GOODIX53XD_WIDTH + x] = 4000;
      b[(GOODIX53XD_HEIGHT - 2) * GOODIX53XD_WIDTH + x] = 4000;
    }
  for (int y = 0; y < GOODIX53XD_HEIGHT; y++)
    {
      b[y * GOODIX53XD_WIDTH] = 4000;
      b[y * GOODIX53XD_WIDTH + 1] = 4000;
      b[y * GOODIX53XD_WIDTH + GOODIX53XD_WIDTH - 1] = 4000;
      b[y * GOODIX53XD_WIDTH + GOODIX53XD_WIDTH - 2] = 4000;
    }
  g_assert_cmpint (base_txoff_diff (a, b), ==, 0);
  g_free (a);
  g_free (b);
}

/* --- exposure control ----------------------------------------------------- */

static void
fill (Goodix53xdPix *f, int v)
{
  for (int i = 0; i < GOODIX53XD_FRAME_SIZE; i++)
    f[i] = v;
}

static void
test_dac_adjust (void)
{
  FpiDeviceGoodixTls53XD self = { 0 };
  Goodix53xdPix *base = g_new (Goodix53xdPix, GOODIX53XD_FRAME_SIZE);
  Goodix53xdPix *img = g_new (Goodix53xdPix, GOODIX53XD_FRAME_SIZE);

  self.base = base;
  fill (base, 3000);
  self.adj.slope = 74.0f;
  self.adj.dac = 100;
  self.adj.min = 50;
  self.adj.max = 150;

  /* in band (1100-2700 press mean): nothing moves */
  fill (img, 1800);
  for (int i = 0; i < 5; i++)
    dac_adjust_after (&self, img);
  g_assert_cmpint (self.adj.dac, ==, 100);
  g_assert_false (self.adj.adjusting);

  /* too bright: only reacts after 3 consecutive frames */
  fill (img, 3300);
  dac_adjust_after (&self, img);
  dac_adjust_after (&self, img);
  g_assert_cmpint (self.adj.dac, ==, 100);
  dac_adjust_after (&self, img);
  g_assert_true (self.adj.adjusting);
  g_assert_cmpint (self.adj.dac, ==, 100 + MAX (1, (int) (MIN (300, 3300 - 2700) / 74.0f)));

  /* back in band: stops adjusting */
  fill (img, 1800);
  dac_adjust_after (&self, img);
  g_assert_false (self.adj.adjusting);

  /* too dark */
  self.adj.dac = 100;
  fill (img, 500);
  for (int i = 0; i < 3; i++)
    dac_adjust_after (&self, img);
  g_assert_cmpint (self.adj.dac, <, 100);
  g_assert_cmpint (self.adj.dac, >=, self.adj.min);

  /* clamped to the bounds, however long the saturation lasts */
  fill (img, 3700);
  for (int i = 0; i < 100; i++)
    dac_adjust_after (&self, img);
  g_assert_cmpint (self.adj.dac, ==, self.adj.max);
  fill (img, 0);
  for (int i = 0; i < 100; i++)
    dac_adjust_after (&self, img);
  g_assert_cmpint (self.adj.dac, ==, self.adj.min);

  /* random frames against random bases: never out of bounds, never crash */
  GRand *r = g_rand_new_with_seed (3);
  for (int it = 0; it < 200; it++)
    {
      for (int i = 0; i < GOODIX53XD_FRAME_SIZE; i++)
        {
          base[i] = g_rand_int (r) & 0xfff;
          img[i] = g_rand_int (r) & 0xfff;
        }
      dac_adjust_after (&self, img);
      g_assert_cmpint (self.adj.dac, >=, self.adj.min);
      g_assert_cmpint (self.adj.dac, <=, self.adj.max);
    }
  g_rand_free (r);
  g_free (base);
  g_free (img);
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/goodix53xd/cfg/template-checksum", test_template_checksum);
  g_test_add_func ("/goodix53xd/cfg/set-reg", test_cfg_set_reg);
  g_test_add_func ("/goodix53xd/otp/empty", test_otp_minimal);
  g_test_add_func ("/goodix53xd/otp/first-block", test_otp_first_block);
  g_test_add_func ("/goodix53xd/otp/full", test_otp_full);
  g_test_add_func ("/goodix53xd/otp/exhaustive", test_otp_exhaustive);
  g_test_add_func ("/goodix53xd/frame/decode", test_decode_frame);
  g_test_add_func ("/goodix53xd/frame/mean", test_frame_mean);
  g_test_add_func ("/goodix53xd/fdt/encode", test_fdt_encode);
  g_test_add_func ("/goodix53xd/fdt/build", test_fdt_build);
  g_test_add_func ("/goodix53xd/fdt/levels-event", test_fdt_levels);
  g_test_add_func ("/goodix53xd/base/txoff-diff", test_base_txoff_diff);
  g_test_add_func ("/goodix53xd/exposure/dac-adjust", test_dac_adjust);

  return g_test_run ();
}
