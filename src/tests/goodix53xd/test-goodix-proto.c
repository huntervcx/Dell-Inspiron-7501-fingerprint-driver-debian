/*
 * Tests of the goodixtls wire format and of the reply parsers: encode/decode
 * round trips, truncated and hostile input. Buffers are allocated with their
 * exact size so that AddressSanitizer catches any read past the end.
 */

#include <glib.h>
#include <string.h>

#include "drivers_api.h"
#include "drivers/goodixtls/goodix.h"
#include "drivers/goodixtls/goodix_proto.h"

/* --- helpers ------------------------------------------------------------ */

static guint8 *
exact (const guint8 *src, gsize len)
{
  guint8 *p = g_malloc (len ? len : 1);

  if (len)
    memcpy (p, src, len);
  return p;
}

/* --- pack / protocol framing ------------------------------------------- */

static void
test_pack_roundtrip (void)
{
  const guint8 payload[] = { 1, 2, 3, 4, 5 };
  guint8 *enc = NULL, *dec = NULL, flags = 0;
  guint32 enc_len = 0;
  guint16 dec_len = 0;
  gboolean ck = FALSE;

  goodix_encode_pack (GOODIX_FLAGS_MSG_PROTOCOL, (guint8 *) payload,
                      sizeof payload, FALSE, &enc, &enc_len);
  g_assert_cmpuint (enc_len, ==, 4 + sizeof payload);
  g_assert_true (goodix_decode_pack (enc, enc_len, &flags, &dec, &dec_len, &ck));
  g_assert_cmpuint (flags, ==, GOODIX_FLAGS_MSG_PROTOCOL);
  g_assert_cmpuint (dec_len, ==, sizeof payload);
  g_assert_cmpmem (dec, dec_len, payload, sizeof payload);
  g_assert_true (ck);
  g_free (dec);
  g_free (enc);

  /* padded to a multiple of the endpoint size, trailing bytes ignored */
  goodix_encode_pack (GOODIX_FLAGS_TLS, (guint8 *) payload, sizeof payload, TRUE,
                      &enc, &enc_len);
  g_assert_cmpuint (enc_len % GOODIX_EP_OUT_MAX_BUF_SIZE, ==, 0);
  g_assert_true (goodix_decode_pack (enc, enc_len, &flags, &dec, &dec_len, &ck));
  g_assert_cmpuint (dec_len, ==, sizeof payload);
  g_free (dec);
  g_free (enc);
}

static void
test_protocol_roundtrip (void)
{
  const guint8 payload[] = { 0xde, 0xad, 0xbe, 0xef };
  guint8 *enc = NULL, *dec = NULL, cmd = 0;
  guint32 enc_len = 0;
  guint16 dec_len = 0;
  gboolean ck = FALSE, nck = FALSE;

  goodix_encode_protocol (GOODIX_CMD_READ_OTP, (guint8 *) payload, sizeof payload,
                          TRUE, FALSE, &enc, &enc_len);
  g_assert_true (goodix_decode_protocol (enc, enc_len, &cmd, &dec, &dec_len, &ck, &nck));
  g_assert_cmpuint (cmd, ==, GOODIX_CMD_READ_OTP);
  g_assert_cmpmem (dec, dec_len, payload, sizeof payload);
  g_assert_true (ck);
  g_assert_false (nck);
  g_free (dec);
  g_free (enc);

  goodix_encode_protocol (GOODIX_CMD_NOP, NULL, 0, FALSE, FALSE, &enc, &enc_len);
  g_assert_true (goodix_decode_protocol (enc, enc_len, &cmd, &dec, &dec_len, &ck, &nck));
  g_assert_cmpuint (dec_len, ==, 0);
  g_assert_true (nck);
  g_free (dec);
  g_free (enc);
}

/* Every strict prefix of a valid message is "incomplete", never a parse. */
static void
test_truncated (void)
{
  const guint8 payload[] = { 9, 8, 7, 6, 5, 4, 3 };
  guint8 *enc = NULL;
  guint32 enc_len = 0;

  goodix_encode_pack (GOODIX_FLAGS_TLS_DATA, (guint8 *) payload, sizeof payload,
                      FALSE, &enc, &enc_len);
  for (guint32 n = 0; n < enc_len; n++)
    {
      guint8 *cut = exact (enc, n), flags, *dec = NULL;
      guint16 dl;
      gboolean ck;

      g_assert_false (goodix_decode_pack (cut, n, &flags, &dec, &dl, &ck));
      g_assert_null (dec);
      g_free (cut);
    }
  g_free (enc);

  goodix_encode_protocol (GOODIX_CMD_FIRMWARE_VERSION, (guint8 *) payload,
                          sizeof payload, TRUE, FALSE, &enc, &enc_len);
  for (guint32 n = 0; n < enc_len; n++)
    {
      guint8 *cut = exact (enc, n), cmd, *dec = NULL;
      guint16 dl;
      gboolean ck, nck;

      g_assert_false (goodix_decode_protocol (cut, n, &cmd, &dec, &dl, &ck, &nck));
      g_assert_null (dec);
      g_free (cut);
    }
  g_free (enc);
}

/* A protocol length field of 0 cannot even hold the checksum byte. It used
 * to wrap to a 65535-byte payload. */
static void
test_protocol_zero_length (void)
{
  const guint8 raw[] = { 0x20, 0x00, 0x00, 0x88 };
  guint8 *buf = exact (raw, sizeof raw), cmd, *dec = NULL;
  guint16 dl = 0;
  gboolean ck, nck;

  g_assert_false (goodix_decode_protocol (buf, sizeof raw, &cmd, &dec, &dl, &ck, &nck));
  g_assert_null (dec);
  g_free (buf);

  /* same with a huge buffer behind it */
  buf = g_malloc0 (70000);
  buf[0] = 0x20;
  g_assert_false (goodix_decode_protocol (buf, 70000, &cmd, &dec, &dl, &ck, &nck));
  g_assert_null (dec);
  g_free (buf);
}

/* Corrupted messages are still decoded, but flagged. */
static void
test_checksums (void)
{
  const guint8 payload[] = { 1, 2, 3, 0xf0, 0xf1, 0xf2 };
  guint8 *enc = NULL, *dec = NULL, flags, cmd;
  guint32 len = 0;
  guint16 dl;
  gboolean ck, nck;

  /* a payload whose byte sum is > 0xaa exercises the byte comparison */
  goodix_encode_protocol (GOODIX_CMD_ACK, (guint8 *) payload, sizeof payload,
                          TRUE, FALSE, &enc, &len);
  g_assert_true (goodix_decode_protocol (enc, len, &cmd, &dec, &dl, &ck, &nck));
  g_assert_true (ck);
  g_free (dec);
  for (guint32 i = 0; i < len; i++)
    {
      enc[i] ^= 0x10;
      g_assert_true (goodix_decode_protocol (enc, len, &cmd, &dec, &dl, &ck, &nck) ||
                     i < 3 /* corrupted length field: may be incomplete */);
      if (i >= 3 || dl == sizeof payload)
        g_assert_false (ck);
      g_free (dec);
      dec = NULL;
      enc[i] ^= 0x10;
    }
  g_free (enc);

  goodix_encode_pack (GOODIX_FLAGS_TLS_DATA, (guint8 *) payload, sizeof payload,
                      FALSE, &enc, &len);
  enc[3] ^= 0x01;     /* header checksum */
  g_assert_true (goodix_decode_pack (enc, len, &flags, &dec, &dl, &ck));
  g_assert_false (ck);
  g_free (dec);
  g_free (enc);
}

/* Random buffers of random size: whatever is accepted must lie inside the
 * buffer (ASan checks the read). */
static void
test_fuzz_decode (void)
{
  GRand *r = g_rand_new_with_seed (1234);

  for (int it = 0; it < 20000; it++)
    {
      gsize n = g_rand_int_range (r, 0, 80);
      guint8 *buf = g_malloc (n ? n : 1);
      guint8 flags, cmd, *dec = NULL, *dec2 = NULL;
      guint16 dl = 0, dl2 = 0;
      gboolean ck, nck;

      for (gsize i = 0; i < n; i++)
        buf[i] = g_rand_int (r);
      /* favour small length fields so that some messages are valid */
      if (n >= 3 && g_rand_boolean (r))
        {
          buf[1] = g_rand_int_range (r, 0, 5);
          buf[2] = 0;
        }
      if (goodix_decode_pack (buf, n, &flags, &dec, &dl, &ck))
        g_assert_cmpuint ((gsize) dl + 4, <=, n);
      if (goodix_decode_protocol (buf, n, &cmd, &dec2, &dl2, &ck, &nck))
        g_assert_cmpuint ((gsize) dl2 + 4, <=, n);
      g_free (dec);
      g_free (dec2);
      g_free (buf);
    }
  g_rand_free (r);
}

/* --- reply parsers ------------------------------------------------------ */

typedef struct
{
  int calls;
  gboolean success;
  guint16 number;
  guint32 flags;
  guint16 length;
  guint8 psk[64];
  gboolean has_error;
  gchar fw[64];
} Cap;

static void
cb_reset (FpDevice *d, gboolean ok, guint16 n, gpointer u, GError *e)
{
  Cap *c = u;

  c->calls++;
  c->success = ok;
  c->number = n;
  c->has_error = e != NULL;
  g_clear_error (&e);
}

static void
cb_psk (FpDevice *d, gboolean ok, guint32 flags, guint8 *psk, guint16 len,
        gpointer u, GError *e)
{
  Cap *c = u;

  c->calls++;
  c->success = ok;
  c->flags = flags;
  c->length = len;
  c->has_error = e != NULL;
  if (ok && len <= sizeof c->psk)
    memcpy (c->psk, psk, len);
  g_clear_error (&e);
}

static void
cb_success (FpDevice *d, gboolean ok, gpointer u, GError *e)
{
  Cap *c = u;

  c->calls++;
  c->success = ok;
  c->has_error = e != NULL;
  g_clear_error (&e);
}

static void
cb_fw (FpDevice *d, gchar *fw, gpointer u, GError *e)
{
  Cap *c = u;

  c->calls++;
  c->has_error = e != NULL;
  if (fw)
    g_strlcpy (c->fw, fw, sizeof c->fw);
  g_clear_error (&e);
}

static GoodixCallbackInfo *
info (GCallback cb, Cap *c)
{
  GoodixCallbackInfo *i = g_new0 (GoodixCallbackInfo, 1);

  i->callback = cb;
  i->user_data = c;
  return i;
}

static void
test_receive_reset (void)
{
  Cap c = { 0 };
  const guint8 good[] = { 0x01, 0x00, 0x08 };    /* number 0x0800 = 2048 */
  guint8 *buf = exact (good, sizeof good);

  goodix_receive_reset (NULL, buf, sizeof good, info (G_CALLBACK (cb_reset), &c), NULL);
  g_assert_cmpint (c.calls, ==, 1);
  g_assert_true (c.success);
  g_assert_cmpuint (c.number, ==, 2048);
  g_free (buf);

  for (guint16 n = 0; n < 8; n++)
    {
      if (n == 3)
        continue;
      memset (&c, 0, sizeof c);
      buf = g_malloc0 (n ? n : 1);
      goodix_receive_reset (NULL, buf, n, info (G_CALLBACK (cb_reset), &c), NULL);
      g_assert_cmpint (c.calls, ==, 1);
      g_assert_false (c.success);
      g_assert_true (c.has_error);
      g_free (buf);
    }
}

static guint8 *
psk_reply (guint8 status, guint32 flags, guint32 plen, const guint8 *psk,
           gsize psk_bytes, gsize *out_len)
{
  gsize n = 1 + 8 + psk_bytes;
  guint8 *b = g_malloc (n);

  b[0] = status;
  flags = GUINT32_TO_LE (flags);
  plen = GUINT32_TO_LE (plen);
  memcpy (b + 1, &flags, 4);
  memcpy (b + 5, &plen, 4);
  if (psk_bytes)
    memcpy (b + 9, psk, psk_bytes);
  *out_len = n;
  return b;
}

static void
test_receive_psk (void)
{
  Cap c = { 0 };
  guint8 key[32];
  gsize n;
  guint8 *b;

  for (int i = 0; i < 32; i++)
    key[i] = i + 1;

  /* well-formed reply */
  b = psk_reply (0, 0xbb020003, 32, key, 32, &n);
  goodix_receive_preset_psk_read (NULL, b, n, info (G_CALLBACK (cb_psk), &c), NULL);
  g_assert_true (c.success);
  g_assert_cmpuint (c.flags, ==, 0xbb020003);
  g_assert_cmpuint (c.length, ==, 32);
  g_assert_cmpmem (c.psk, 32, key, 32);
  g_free (b);

  /* declared PSK length larger than what was received, including values
   * that wrap a 32-bit "length + header" sum */
  const guint32 evil[] = { 33, 0x100, 0xffff, 0x10000, 0xfffffff0, 0xfffffff7,
                           0xfffffff8, 0xfffffff9, 0xfffffffa, 0xfffffffb,
                           0xfffffffc, 0xffffffff, 0x80000000 };
  for (guint k = 0; k < G_N_ELEMENTS (evil); k++)
    {
      memset (&c, 0, sizeof c);
      b = psk_reply (0, 1, evil[k], key, 32, &n);
      goodix_receive_preset_psk_read (NULL, b, n, info (G_CALLBACK (cb_psk), &c), NULL);
      g_assert_cmpint (c.calls, ==, 1);
      g_assert_false (c.success);
      g_assert_true (c.has_error);
      g_free (b);
    }

  /* every truncation of a good reply: error, never an overread */
  for (gsize cut = 0; cut < 1 + 8 + 32; cut++)
    {
      memset (&c, 0, sizeof c);
      b = psk_reply (0, 1, 32, key, 32, &n);
      guint8 *t = exact (b, cut);
      g_free (b);
      goodix_receive_preset_psk_read (NULL, t, cut, info (G_CALLBACK (cb_psk), &c), NULL);
      g_assert_cmpint (c.calls, ==, 1);
      g_assert_false (c.success);
      g_free (t);
    }

  /* non-zero status is a plain failure (no error object) */
  memset (&c, 0, sizeof c);
  b = psk_reply (1, 0, 0, NULL, 0, &n);
  goodix_receive_preset_psk_read (NULL, b, n, info (G_CALLBACK (cb_psk), &c), NULL);
  g_assert_false (c.success);
  g_assert_false (c.has_error);
  g_free (b);

  /* zero-length PSK */
  memset (&c, 0, sizeof c);
  b = psk_reply (0, 7, 0, NULL, 0, &n);
  /* pad to the minimum accepted size */
  guint8 *p = g_malloc0 (13);
  memcpy (p, b, n);
  goodix_receive_preset_psk_read (NULL, p, 13, info (G_CALLBACK (cb_psk), &c), NULL);
  g_assert_cmpint (c.calls, ==, 1);
  g_free (p);
  g_free (b);
}

static void
test_receive_success_and_fw (void)
{
  Cap c = { 0 };
  const guint8 ok[] = { 1, 0 };
  guint8 *b = exact (ok, 2);

  goodix_receive_success (NULL, b, 2, info (G_CALLBACK (cb_success), &c), NULL);
  g_assert_true (c.success);
  g_free (b);
  for (guint16 n = 0; n < 6; n++)
    {
      if (n == 2)
        continue;
      memset (&c, 0, sizeof c);
      b = g_malloc0 (n ? n : 1);
      goodix_receive_success (NULL, b, n, info (G_CALLBACK (cb_success), &c), NULL);
      g_assert_false (c.success);
      g_assert_true (c.has_error);
      g_free (b);
    }

  /* firmware string without terminator, empty, and long */
  memset (&c, 0, sizeof c);
  b = exact ((const guint8 *) "GF5298", 6);
  goodix_receive_firmware_version (NULL, b, 6, info (G_CALLBACK (cb_fw), &c), NULL);
  g_assert_cmpstr (c.fw, ==, "GF5298");
  g_free (b);
  memset (&c, 0, sizeof c);
  b = g_malloc (1);
  goodix_receive_firmware_version (NULL, b, 0, info (G_CALLBACK (cb_fw), &c), NULL);
  g_assert_cmpstr (c.fw, ==, "");
  g_free (b);
  memset (&c, 0, sizeof c);
  b = g_malloc0 (65535);
  memset (b, 'x', 65535);
  goodix_receive_firmware_version (NULL, b, 65535, info (G_CALLBACK (cb_fw), &c), NULL);
  g_assert_cmpint (c.calls, ==, 1);
  g_free (b);
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);

  g_test_add_func ("/goodix/proto/pack-roundtrip", test_pack_roundtrip);
  g_test_add_func ("/goodix/proto/protocol-roundtrip", test_protocol_roundtrip);
  g_test_add_func ("/goodix/proto/truncated", test_truncated);
  g_test_add_func ("/goodix/proto/zero-length", test_protocol_zero_length);
  g_test_add_func ("/goodix/proto/checksums", test_checksums);
  g_test_add_func ("/goodix/proto/fuzz-decode", test_fuzz_decode);
  g_test_add_func ("/goodix/receive/reset", test_receive_reset);
  g_test_add_func ("/goodix/receive/preset-psk-read", test_receive_psk);
  g_test_add_func ("/goodix/receive/success-firmware", test_receive_success_and_fw);

  return g_test_run ();
}
