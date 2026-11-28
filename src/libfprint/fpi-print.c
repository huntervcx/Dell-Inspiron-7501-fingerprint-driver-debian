/*
 * FPrint Print handling - Private APIs
 * Copyright (C) 2007 Daniel Drake <dsd@gentoo.org>
 * Copyright (C) 2019 Benjamin Berg <bberg@redhat.com>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA
 */

#include "fpi-print.h"
#include "sigfm/sigfm.h"
#define FP_COMPONENT "print"
#include "fpi-log.h"

#include "fp-print-private.h"
#include "fpi-device.h"
#include "fpi-compat.h"

#include <stdlib.h>

/**
 * SECTION: fpi-print
 * @title: Internal FpPrint
 * @short_description: Internal fingerprint handling routines
 *
 * Interaction with prints and their storage. See also the public
 * #FpPrint routines.
 */

/**
 * fpi_print_add_print:
 * @print: A #FpPrint
 * @add: Print to append to @print
 *
 * Appends the single #FPI_PRINT_NBIS or #FPI_PRINT_SIGFM print from @add
 * to the collection of prints in @print. Both print objects need to be of
 * the same type for this to work.
 */
void
fpi_print_add_print (FpPrint *print, FpPrint *add)
{
  g_return_if_fail (print->type == FPI_PRINT_NBIS ||
                    print->type == FPI_PRINT_SIGFM);
  g_return_if_fail (add->type == FPI_PRINT_NBIS ||
                    add->type == FPI_PRINT_SIGFM);
  g_return_if_fail (add->type == print->type);
  g_return_if_fail (add->prints->len > 0);

  g_assert (add->prints->len == 1);
  void * to_add =
    print->type == FPI_PRINT_NBIS ?
    g_memdup2 (add->prints->pdata[0], sizeof (struct xyt_struct)) :
    (void *) sigfm_copy_info (add->prints->pdata[0]);
  g_ptr_array_add (print->prints, to_add);
}

/**
 * fpi_print_set_type:
 * @print: A #FpPrint
 * @type: The newly type of the print data
 *
 * This function can only be called exactly once. Drivers should
 * call it after creating a new print, or to initialize the template
 * print passed during enrollment.
 */
void
fpi_print_set_type (FpPrint     *print,
                    FpiPrintType type)
{
  g_return_if_fail (FP_IS_PRINT (print));
  /* We only allow setting this once! */
  g_return_if_fail (print->type == FPI_PRINT_UNDEFINED);

  print->type = type;
  if (print->type == FPI_PRINT_NBIS || print->type == FPI_PRINT_SIGFM)
    {
      g_assert_null (print->prints);
      print->prints = g_ptr_array_new_with_free_func (
        print->type == FPI_PRINT_NBIS ? g_free :
        (void (*)(void *))(sigfm_free_info));
    }
  g_object_notify (G_OBJECT (print), "fpi-type");
}

/**
 * fpi_print_set_device_stored:
 * @print: A #FpPrint
 * @device_stored: Whether the print is stored on the device or not
 *
 * Drivers must set this to %TRUE for any print that is really a handle
 * for data that is stored on the device itself.
 */
void
fpi_print_set_device_stored (FpPrint *print,
                             gboolean device_stored)
{
  g_return_if_fail (FP_IS_PRINT (print));

  print->device_stored = device_stored;
  g_object_notify (G_OBJECT (print), "device-stored");
}

/* XXX: This is the old version, but wouldn't it be smarter to instead
 * use the highest quality mintutiae? Possibly just using bz_prune from
 * upstream? */
static void
minutiae_to_xyt (struct fp_minutiae *minutiae,
                 int                 bwidth,
                 int                 bheight,
                 struct xyt_struct  *xyt)
{
  int i;
  struct fp_minutia *minutia;
  struct minutiae_struct c[MAX_FILE_MINUTIAE];

  /* struct xyt_struct uses arrays of MAX_BOZORTH_MINUTIAE (200) */
  int nmin = min (minutiae->num, MAX_BOZORTH_MINUTIAE);

  for (i = 0; i < nmin; i++)
    {
      minutia = minutiae->list[i];

      lfs2nist_minutia_XYT (&c[i].col[0], &c[i].col[1], &c[i].col[2],
                            minutia, bwidth, bheight);
      c[i].col[3] = sround (minutia->reliability * 100.0);

      if (c[i].col[2] > 180)
        c[i].col[2] -= 360;
    }

  qsort ((void *) &c, (size_t) nmin, sizeof (struct minutiae_struct),
         sort_x_y);

  for (i = 0; i < nmin; i++)
    {
      xyt->xcol[i]     = c[i].col[0];
      xyt->ycol[i]     = c[i].col[1];
      xyt->thetacol[i] = c[i].col[2];
    }
  xyt->nrows = nmin;
}

/**
 * fpi_print_add_from_image:
 * @print: A #FpPrint
 * @image: A #FpImage
 * @error: Return location for error
 *
 * Extracts the minutiae from the given image and adds it to @print of
 * type #FPI_PRINT_NBIS or #FPI_PRINT_SIGFM.
 *
 * The @image will be kept so that API users can get retrieve it e.g.
 * for debugging purposes.
 *
 * Returns: %TRUE on success
 */
gboolean
fpi_print_add_from_image (FpPrint *print,
                          FpImage *image,
                          GError **error)
{
  GPtrArray *minutiae;
  struct fp_minutiae _minutiae;
  struct xyt_struct *xyt;

  if ((print->type != FPI_PRINT_NBIS && print->type != FPI_PRINT_SIGFM) ||
      !image)
    {
      g_set_error (error,
                   G_IO_ERROR,
                   G_IO_ERROR_INVALID_DATA,
                   "Cannot add print data from image!");
      return FALSE;
    }
  if (print->type == FPI_PRINT_NBIS)
    {
      minutiae = fp_image_get_minutiae (image);
      if (!minutiae || minutiae->len == 0)
        {
          g_set_error (error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                       "No minutiae found in image or not yet detected!");
          return FALSE;
        }

      _minutiae.num = minutiae->len;
      _minutiae.list = (struct fp_minutia **) minutiae->pdata;
      _minutiae.alloc = minutiae->len;

      xyt = g_new0 (struct xyt_struct, 1);
      minutiae_to_xyt (&_minutiae, image->width, image->height, xyt);
      g_ptr_array_add (print->prints, xyt);
    }
  else if (print->type == FPI_PRINT_SIGFM)
    {
      SigfmImgInfo * info = fp_image_get_sigfm_info (image);
      g_ptr_array_add (print->prints, info);
    }

  g_clear_object (&print->image);
  print->image = g_object_ref (image);
  g_object_notify (G_OBJECT (print), "image");

  return TRUE;
}

/**
 * fpi_print_bz3_match:
 * @template: A #FpPrint containing one or more prints
 * @print: A newly scanned #FpPrint to test
 * @score_threshold: The BZ3 match threshold
 * @error: Return location for error
 *
 * Match the newly scanned @print (containing exactly one print) against the
 * prints contained in @template which will have been stored during enrollment.
 *
 * Both @template and @print need to be of type #FPI_PRINT_NBIS for this to
 * work.
 *
 * Returns: Whether the prints match, @error will be set if #FPI_MATCH_ERROR is returned
 */
FpiMatchResult
fpi_print_bz3_match (FpPrint *template, FpPrint *print, gint score_threshold, GError **error)
{
  struct xyt_struct *pstruct;
  gint probe_len;
  gint i;

  /* XXX: Use a different error type? */
  if (template->type != FPI_PRINT_NBIS)
    {
      *error = fpi_device_error_new_msg (FP_DEVICE_ERROR_NOT_SUPPORTED,
                                         "It is only possible to match NBIS type print data");
      return FPI_MATCH_ERROR;
    }

  if (print->prints->len != 1)
    {
      *error = fpi_device_error_new_msg (FP_DEVICE_ERROR_GENERAL,
                                         "New print contains more than one print!");
      return FPI_MATCH_ERROR;
    }

  pstruct = g_ptr_array_index (print->prints, 0);
  probe_len = bozorth_probe_init (pstruct);

  for (i = 0; i < template->prints->len; i++)
    {
      struct xyt_struct *gstruct;
      gint score;
      gstruct = g_ptr_array_index (template->prints, i);
      score = bozorth_to_gallery (probe_len, pstruct, gstruct);
      fp_dbg ("score %d/%d", score, score_threshold);

      if (score >= score_threshold)
        return FPI_MATCH_SUCCESS;
    }

  return FPI_MATCH_FAIL;
}

/* -- Template learning ---------------------------------------------------
 *
 * With use, the finger drifts away from the enrolled area. Like commercial
 * sensors, the pose of a VERY confident match is remembered. Safeguards:
 *   - learning only happens when the ENROLLED templates alone are enough
 *     (best >= 970 AND at least 2 >= 900): a learned pose can never make
 *     another one be learned step by step;
 *   - at most LEARN_MAX poses, the oldest is dropped;
 *   - near-duplicates (>= 990 against what is already stored) are skipped;
 *   - the file is bound to the SHA-256 of the enrolled print: a new
 *     enrollment starts from scratch;
 *   - to reset: delete LEARN_DIR.
 */
#define LEARN_DIR "/var/lib/fprint/sigfm-learned"
#define LEARN_MAX 20
#define LEARN_BEST 970
#define LEARN_CHAIN 2
#define LEARN_DUPLICATE 990

static char *
learned_path (FpPrint *template)
{
  g_autoptr(GChecksum) sum = g_checksum_new (G_CHECKSUM_SHA256);

  for (guint i = 0; i < template->prints->len; i++)
    {
      int len = 0;
      unsigned char *raw = sigfm_serialize_binary (g_ptr_array_index (template->prints, i), &len);
      g_checksum_update (sum, raw, len);
      free (raw);
    }
  return g_strdup_printf (LEARN_DIR "/%s", g_checksum_get_string (sum));
}

/* Array of GBytes, oldest first. */
static GPtrArray *
learned_load (const char *path)
{
  GPtrArray *out = g_ptr_array_new_with_free_func ((GDestroyNotify) g_bytes_unref);
  g_autofree char *data = NULL;
  gsize len = 0;

  if (!g_file_get_contents (path, &data, &len, NULL))
    return out;

  g_autoptr(GVariant) v = g_variant_ref_sink (
    g_variant_new_from_data (G_VARIANT_TYPE ("aay"), g_memdup2 (data, len), len,
                             FALSE, g_free, NULL));
  for (gsize i = 0; i < g_variant_n_children (v) && i < LEARN_MAX; i++)
    {
      g_autoptr(GVariant) child = g_variant_get_child_value (v, i);
      g_ptr_array_add (out, g_variant_get_data_as_bytes (child));
    }
  return out;
}

static void
learned_add (const char *path, GPtrArray *learned, SigfmImgInfo *probe)
{
  g_autoptr(GError) error = NULL;
  GVariantBuilder b;
  int len = 0;
  unsigned char *raw = sigfm_serialize_binary (probe, &len);

  g_ptr_array_add (learned, g_bytes_new (raw, len));
  free (raw);
  while (learned->len > LEARN_MAX)
    g_ptr_array_remove_index (learned, 0);

  g_variant_builder_init (&b, G_VARIANT_TYPE ("aay"));
  for (guint i = 0; i < learned->len; i++)
    g_variant_builder_add_value (&b, g_variant_new_from_bytes (G_VARIANT_TYPE ("ay"),
                                 g_ptr_array_index (learned, i), FALSE));
  g_autoptr(GVariant) v = g_variant_ref_sink (g_variant_builder_end (&b));

  G_GNUC_BEGIN_IGNORE_DEPRECATIONS  /* needs GLib >= 2.66 */
  gboolean saved = g_mkdir_with_parents (LEARN_DIR, 0700) == 0 &&
                   g_file_set_contents_full (path, g_variant_get_data (v), g_variant_get_size (v),
                                 G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error);
  G_GNUC_END_IGNORE_DEPRECATIONS
  if (!saved)
    fp_warn ("pose not learned: %s", error ? error->message : "directory not accessible");
  else
    fp_dbg ("sigfm learn: pose learned (%u/%d)", learned->len, LEARN_MAX);
}

/**
 * fpi_print_sigfm_match:
 * @template: A #FpPrint containing one or more prints
 * @print: A newly scanned #FpPrint to test
 * @score_threshold: The BZ3 match threshold
 * @error: Return location for error
 *
 * Match the newly scanned @print (containing exactly one print) against the
 * prints contained in @template which will have been stored during enrollment.
 *
 * Both @template and @print need to be of type #FPI_PRINT_SIGFM for this to
 * work.
 *
 * Returns: Whether the prints match, @error will be set if #FPI_MATCH_ERROR is returned
 */
/**
 * fpi_print_sigfm_best_score:
 * @template: reference print (may contain several sub-prints)
 * @print: print to compare (a single sub-print)
 *
 * Best SIGFM score of @print against the sub-prints of @template, without
 * any decision. Used to reject near-duplicate enroll stages: a stage almost
 * identical to an existing one adds no coverage but increases exposure to
 * collisions.
 *
 * Returns: the best score (>= 0), or -1 on error.
 */
gint
fpi_print_sigfm_best_score (FpPrint * template, FpPrint * print)
{
  gint best = 0;

  if (template->type != FPI_PRINT_SIGFM || print->type != FPI_PRINT_SIGFM ||
      print->prints->len < 1)
    return -1;

  /* In parallel: this runs on the main loop, and sequentially with 13
   * templates it took ~1 s, long enough for a pending USB command to time
   * out and freeze enrollment. */
  SigfmImgInfo * against = g_ptr_array_index (print->prints, 0);
  g_autofree int *scores = g_new0 (int, template->prints->len);
  sigfm_match_many ((SigfmImgInfo **) template->prints->pdata,
                    template->prints->len, against, scores);
  for (guint i = 0; i != template->prints->len; ++i)
    {
      if (scores[i] < 0)
        return -1;
      best = MAX (best, scores[i]);
    }
  return best;
}

/**
 * fpi_print_sigfm_decide:
 * @scores: scores of the probe against the enrolled templates, then against
 *   the learned poses
 * @n: total number of scores
 * @enrolled: how many of them are enrolled templates (the first ones)
 * @learn: (out): whether the probe should be stored as a learned pose
 *
 * The decision rule of fpi_print_sigfm_match(), free of any I/O so that it
 * can be tested: see the comments there. Returns #FPI_MATCH_ERROR if an
 * enrolled template could not be scored (negative score).
 */
FpiMatchResult
fpi_print_sigfm_decide (const gint *scores, guint n, guint enrolled,
                        gboolean *learn)
{
  /* Two-criteria decision:
   *   - a genuine finger matches a CHAIN of overlapping templates: 3 or more
   *     templates >= 900, or one near-perfect match >= 970 when only one
   *     area overlaps;
   *   - a collision (other finger, spurious alignment) only hits one or two
   *     templates, below 970 in all measurements (worst impostor seen: 913).
   * score_threshold is no longer used for the decision.
   *
   * This assumes an enrollment with overlapping touches (the default
   * enrollment asks for 15 natural touches and re-asks near-duplicates). */
  const gint strict_single = 970;
  const gint chain_score = 900;
  const gint chain_count = 3;

  gint best = 0;          /* enrolled only: anchors learning */
  gint chained = 0;
  gint all_best = 0;      /* enrolled + learned: used for the decision */
  gint all_chained = 0;

  *learn = FALSE;
  for (guint i = 0; i < n; i++)
    {
      if (i < enrolled && scores[i] < 0)
        return FPI_MATCH_ERROR;
      fp_dbg ("sigfm %s %d", i < enrolled ? "score" : "learned score",
              scores[i]);
      all_best = MAX (all_best, scores[i]);
      all_chained += scores[i] >= chain_score;
      if (i < enrolled)
        {
          best = all_best;
          chained = all_chained;
        }
    }
  fp_dbg ("sigfm decision: best=%d chained=%d (rule: >=%d or %d x >=%d)",
          best, chained, strict_single, chain_count, chain_score);
  fp_dbg ("sigfm decision with %u learned: best=%d chained=%d",
          n > enrolled ? n - enrolled : 0, all_best, all_chained);

  if (best >= LEARN_BEST && chained >= LEARN_CHAIN && all_best < LEARN_DUPLICATE)
    *learn = TRUE;

  if (all_best >= strict_single || all_chained >= chain_count)
    return FPI_MATCH_SUCCESS;
  return FPI_MATCH_FAIL;
}

FpiMatchResult
fpi_print_sigfm_match (FpPrint * template, FpPrint * print,
                     gint score_threshold, GError ** error)
{
  if (template->type != FPI_PRINT_SIGFM)
    {
      *error = fpi_device_error_new_msg (
        FP_DEVICE_ERROR_NOT_SUPPORTED,
        "Cannot call sigfm match with non-sigfm print data, type was %d",
        template->type);
      return FPI_MATCH_ERROR;
    }
  SigfmImgInfo * against = g_ptr_array_index (print->prints, 0);
  const guint enrolled = template->prints->len;
  g_autofree char *path = learned_path (template);
  g_autoptr(GPtrArray) learned = learned_load (path);

  /* Enrolled templates then learned poses, matched in one pass. */
  g_autoptr(GPtrArray) infos = g_ptr_array_new ();
  for (guint i = 0; i < enrolled; i++)
    g_ptr_array_add (infos, g_ptr_array_index (template->prints, i));
  for (guint i = 0; i < learned->len; i++)
    {
      gsize len = 0;
      const unsigned char *raw = g_bytes_get_data (g_ptr_array_index (learned, i), &len);
      SigfmImgInfo *info = sigfm_deserialize_binary (raw, len);
      if (info)
        g_ptr_array_add (infos, info);
    }

  g_autofree int *scores = g_new0 (int, infos->len);
  sigfm_match_many ((SigfmImgInfo **) infos->pdata, infos->len, against, scores);
  for (guint i = enrolled; i < infos->len; i++)
    sigfm_free_info (g_ptr_array_index (infos, i));

  gboolean learn = FALSE;
  FpiMatchResult result = fpi_print_sigfm_decide (scores, infos->len, enrolled,
                                                  &learn);
  if (result == FPI_MATCH_ERROR)
    {
      *error = fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_INVALID,
                                         "error in sigfm_match_score");
      return FPI_MATCH_ERROR;
    }
  if (learn)
    learned_add (path, learned, against);
  return result;
}

/**
 * fpi_print_generate_user_id:
 * @print: #FpPrint to generate the ID for
 *
 * Generates a string identifier for the represented print. This identifier
 * encodes some metadata about the print. It also includes a random string
 * and may be assumed to be unique.
 *
 * This is useful if devices are able to store a string identifier, but more
 * storing more metadata may be desirable. In effect, this means the driver
 * can provide somewhat more meaningful data to fp_device_list_prints().
 *
 * The generated ID may be truncated after 23 characters. However, more space
 * is required to include the username, and it is recommended to store at
 * at least 31 bytes.
 *
 * The generated format may change in the future. It is versioned though and
 * decoding should remain functional.
 *
 * Returns: A unique string of 23 + strlen(username) characters
 */
gchar *
fpi_print_generate_user_id (FpPrint *print)
{
  const gchar *username = NULL;
  gchar *user_id = NULL;
  const GDate *date;
  gint y = 0, m = 0, d = 0;
  gint32 rand_id = 0;

  g_assert (print);
  date = fp_print_get_enroll_date (print);
  if (date && g_date_valid (date))
    {
      y = g_date_get_year (date);
      m = g_date_get_month (date);
      d = g_date_get_day (date);
    }

  username = fp_print_get_username (print);
  if (!username)
    username = "nobody";

  if (g_strcmp0 (g_getenv ("FP_DEVICE_EMULATION"), "1") == 0)
    rand_id = 0;
  else
    rand_id = g_random_int ();

  user_id = g_strdup_printf ("FP1-%04d%02d%02d-%X-%08X-%s",
                             y, m, d,
                             fp_print_get_finger (print),
                             rand_id,
                             username);

  return user_id;

}

/**
 * fpi_print_fill_from_user_id:
 * @print: #FpPrint to fill metadata into
 * @user_id: An ID that was likely encoded using fpi_print_generate_user_id()
 *
 * This is the reverse operation of fpi_print_generate_user_id(), allowing
 * the driver to encode some print metadata in a string.
 *
 * Returns: Whether a valid ID was found
 */
gboolean
fpi_print_fill_from_user_id (FpPrint *print, const char *user_id)
{
  g_return_val_if_fail (user_id, FALSE);

  /* The format has 24 bytes at the start and some dashes in the right places */
  if (g_str_has_prefix (user_id, "FP1-") && strlen (user_id) >= 24 &&
      user_id[12] == '-' && user_id[14] == '-' && user_id[23] == '-')
    {
      g_autofree gchar *copy = g_strdup (user_id);
      g_autoptr(GDate) date = NULL;
      gint32 date_ymd;
      gint32 finger;
      gchar *username;
      /* Try to parse information from the string. */

      copy[12] = '\0';
      date_ymd = g_ascii_strtod (copy + 4, NULL);
      if (date_ymd > 0)
        date = g_date_new_dmy (date_ymd % 100,
                               (date_ymd / 100) % 100,
                               date_ymd / 10000);
      else
        date = g_date_new ();

      fp_print_set_enroll_date (print, date);

      copy[14] = '\0';
      finger = g_ascii_strtoll (copy + 13, NULL, 16);
      fp_print_set_finger (print, finger);

      /* We ignore the next chunk, it is just random data.
       * Then comes the username; nobody is the default if the metadata
       * is unknown */
      username = copy + 24;
      if (strlen (username) > 0 && g_strcmp0 (username, "nobody") != 0)
        fp_print_set_username (print, username);

      return TRUE;
    }

  return FALSE;
}
