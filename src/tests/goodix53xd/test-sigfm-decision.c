/*
 * Decision rule of the sigfm matcher (fpi_print_sigfm_decide): which score
 * patterns accept, reject, or make the driver learn a pose. No I/O.
 */

#include <glib.h>

#include "fpi-print.h"
#include "fpi-device.h"

static FpiMatchResult
decide (const gint *s, guint n, guint enrolled, gboolean *learn)
{
  return fpi_print_sigfm_decide (s, n, enrolled, learn);
}

static void
test_accept_reject (void)
{
  gboolean learn;

  /* nothing: reject */
  g_assert_cmpint (decide (NULL, 0, 0, &learn), ==, FPI_MATCH_FAIL);
  {
    const gint s[] = { 0, 0, 0, 0 };
    g_assert_cmpint (decide (s, 4, 4, &learn), ==, FPI_MATCH_FAIL);
    g_assert_false (learn);
  }
  /* one very good template (>= 970) is enough */
  {
    const gint s[] = { 0, 970, 0 };
    g_assert_cmpint (decide (s, 3, 3, &learn), ==, FPI_MATCH_SUCCESS);
  }
  {
    const gint s[] = { 0, 969, 0 };
    g_assert_cmpint (decide (s, 3, 3, &learn), ==, FPI_MATCH_FAIL);
  }
  /* a chain of three >= 900 is enough, two are not */
  {
    const gint s[] = { 900, 905, 0, 899, 880 };
    g_assert_cmpint (decide (s, 5, 5, &learn), ==, FPI_MATCH_FAIL);
  }
  {
    const gint s[] = { 900, 905, 0, 899, 910 };
    g_assert_cmpint (decide (s, 5, 5, &learn), ==, FPI_MATCH_SUCCESS);
  }
  /* worst impostor ever seen (913) alone, or twice, never passes */
  {
    const gint s[] = { 913, 913, 400 };
    g_assert_cmpint (decide (s, 3, 3, &learn), ==, FPI_MATCH_FAIL);
  }
}

static void
test_errors (void)
{
  gboolean learn = TRUE;
  const gint s[] = { 990, -1, 990 };

  /* an enrolled template that could not be scored is an error, even when
   * the others would accept */
  g_assert_cmpint (decide (s, 3, 3, &learn), ==, FPI_MATCH_ERROR);
  /* a failing LEARNED pose is ignored */
  const gint l[] = { 100, 200, -1 };
  g_assert_cmpint (decide (l, 3, 2, &learn), ==, FPI_MATCH_FAIL);
  g_assert_false (learn);
}

static void
test_learned_poses (void)
{
  gboolean learn;

  /* chain of 3 made of 1 enrolled + 2 learned poses: accepted */
  {
    const gint s[] = { 920, 910, 905 };
    g_assert_cmpint (decide (s, 3, 1, &learn), ==, FPI_MATCH_SUCCESS);
  }
  /* learned poses never anchor learning: only the enrolled scores count */
  {
    const gint s[] = { 100, 100, 990, 990 };
    g_assert_cmpint (decide (s, 4, 2, &learn), ==, FPI_MATCH_SUCCESS);
    g_assert_false (learn);
  }
}

static void
test_learning_rule (void)
{
  gboolean learn;

  /* strong match anchored on two enrolled templates, not a duplicate */
  {
    const gint s[] = { 975, 901, 0 };
    g_assert_cmpint (decide (s, 3, 3, &learn), ==, FPI_MATCH_SUCCESS);
    g_assert_true (learn);
  }
  /* near duplicate (>= 990) is not learned again */
  {
    const gint s[] = { 991, 950, 0 };
    decide (s, 3, 3, &learn);
    g_assert_false (learn);
  }
  /* a single template is not enough: a lone strong score could be a collision */
  {
    const gint s[] = { 975, 0, 0 };
    g_assert_cmpint (decide (s, 3, 3, &learn), ==, FPI_MATCH_SUCCESS);
    g_assert_false (learn);
  }
  /* best below 970: no learning */
  {
    const gint s[] = { 960, 950, 940 };
    g_assert_cmpint (decide (s, 3, 3, &learn), ==, FPI_MATCH_SUCCESS);
    g_assert_false (learn);
  }
  /* a learned pose that is already a duplicate blocks learning */
  {
    const gint s[] = { 975, 901, 995 };
    decide (s, 3, 2, &learn);
    g_assert_false (learn);
  }
  /* a rejected attempt never learns */
  {
    const gint s[] = { 500, 500 };
    g_assert_cmpint (decide (s, 2, 2, &learn), ==, FPI_MATCH_FAIL);
    g_assert_false (learn);
  }
}

int
main (int argc, char *argv[])
{
  g_test_init (&argc, &argv, NULL);
  g_test_add_func ("/sigfm/decision/accept-reject", test_accept_reject);
  g_test_add_func ("/sigfm/decision/errors", test_errors);
  g_test_add_func ("/sigfm/decision/learned", test_learned_poses);
  g_test_add_func ("/sigfm/decision/learning-rule", test_learning_rule);
  return g_test_run ();
}
