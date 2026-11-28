#!/usr/bin/env bash
# Real-world fingerprint usage report, read from the fprintd journal.
#   tools/fp-report.sh                # since yesterday
#   tools/fp-report.sh "3 days ago"
#
# The numbers need libfprint debug messages in the journal. Enable them once:
#   sudo systemctl edit fprintd
#     [Service]
#     Environment=G_MESSAGES_DEBUG=all
#   sudo systemctl restart fprintd
#
# An "attempt" is one touch. A "session" is the series of attempts until the
# first success (or giving up): what you experience on the lock screen.
set -uo pipefail
SINCE="${1:-yesterday}"

sudo journalctl -u fprintd --since "$SINCE" --no-pager -o short-unix 2>/dev/null |
awk -v since="$SINCE" '
function end_session() {
  if (in_session) {
    sessions++
    if (success) { if (tries == 1) first++; else if (tries == 2) second++; else more++ }
    else gave_up++
  }
  in_session = 0; tries = 0; success = 0
}
/claimed device/            { end_session(); in_session = 1 }
/start verification/        { if (!in_session) in_session = 1 }
/finger detected/           { t_finger = $1 }
/sigfm decision with/       { match($0, /best=[0-9]+/); best = substr($0, RSTART + 5, RLENGTH - 5)
                              match($0, /with [0-9]+ learned/); learned = substr($0, RSTART + 5, RLENGTH - 13) + 0 }
/pose learned/              { new_poses++ }
/verify_cb: result verify-match/ {
                              att++; ok++; tries++; success = 1
                              if (t_finger) { d = $1 - t_finger; sum += d; n_d++; if (d > dmax) dmax = d }
                              t_finger = 0 }
/verify_cb: result verify-no-match/ {
                              att++; tries++
                              if (best >= 940 && best < 970) close_calls++
                              if (best == 0) no_overlap++
                              t_finger = 0 }
/verify_cb: result verify-retry|verify-finger-not-centered/ { retries++ }
/scan interrupted/          { errors++ }
/resume done/               { resumes++ }
END {
  end_session()
  if (!att) { print "No verification in this period (is G_MESSAGES_DEBUG=all set for fprintd?)"; exit }
  printf "Period: since %s\n\n", since
  printf "Attempts (touches)     : %d, %d accepted (%.0f %%)\n", att, ok, 100 * ok / att
  printf "Sessions (unlocks)     : %d\n", sessions
  printf "  on 1st try           : %d (%.0f %%)\n", first, sessions ? 100 * first / sessions : 0
  printf "  on 2nd try           : %d\n", second
  printf "  on 3rd try or later  : %d\n", more
  printf "  no success           : %d (password or gave up)\n", gave_up
  printf "Close rejections       : %d (best score 940-969)\n", close_calls
  printf "No-overlap rejections  : %d (finger outside the enrolled area)\n", no_overlap
  printf "Quality retries        : %d\n", retries
  if (n_d) printf "Touch -> decision      : %.2f s average, %.2f s worst\n", sum / n_d, dmax
  printf "Learned poses          : %d in total, %d new in this period\n", learned + 0, new_poses
  printf "Suspend/resume handled : %d\n", resumes
  printf "Interrupted scans      : %d (restarted automatically)\n", errors
}'
