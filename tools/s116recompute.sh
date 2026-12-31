#!/usr/bin/env bash
# §116 step 2's independent recompute (ROADMAP "§116 STEP 2 REGISTERED", "After the run"): dL and
# both parts from the printed per-seed table only, not from the runner's own summary lines, then
# the registered reading applied to them, then a comparison with the runner's THE PRIMARY lines.
#
#   tools/s116recompute.sh <s116benefit log> <seeds needed (54 for the full run)>
#
# Per row marked "both": dL is recomputed as L(cand) - L(n115) from the two printed L columns and
# must match the printed dL within 2e-4 (each L is rounded to 4 decimals); the printed dL must
# equal lesson + mode3 within 2e-4. Mean, SD (n - 1), SE = SD/sqrt(n), Lo/Hi = mean -/+ 2 SE.
set -u
log=${1:?usage: tools/s116recompute.sh <log> <need>}
need=${2:?seeds needed}
awk -v need="$need" '
  /THE TABLE PER SEED/ { intab = 1; next }
  intab && /seeds complete in both arms:/ { intab = 0; next }
  intab && $1 ~ /^[0-9]+$/ && NF == 7 {
    rows++
    if ($7 != "both") { notc++; next }
    n++
    ln = $2 + 0; lc = $3 + 0; d = $4 + 0; les = $5 + 0; m3 = $6 + 0
    r = lc - ln
    if ((r - d) > 2e-4 || (d - r) > 2e-4) { bad1++; printf "  row %s: L(cand) - L(n115) = %+.4f, printed dL %+.4f\n", $1, r, d }
    if ((les + m3 - d) > 2e-4 || (d - les - m3) > 2e-4) { bad2++; printf "  row %s: lesson + mode3 = %+.4f, printed dL %+.4f\n", $1, les + m3, d }
    sr += r; srr += r * r; sd += d; sdd += d * d; sl += les; sm += m3
  }
  /^ *dL = L\(cand\) - L\(n115\)/ { pm = $(NF - 5) + 0; pse = $(NF - 4); gsub(/[()]/, "", pse); pn = $NF + 0 }
  /^ *the lesson modes. part/ { pl = $5 + 0 }
  /^ *mode 3.s part/ { pm3 = $(NF - 4) + 0 }
  END {
    if (rows == 0) { print "  no table found"; exit 2 }
    printf "  rows %d; complete in both %d; not complete %d; seeds needed %d\n", rows, n, notc, need
    printf "  checks: L(cand) - L(n115) vs dL off in %d rows; lesson + mode3 vs dL off in %d rows\n", bad1, bad2
    if (n < 2) { print "  n < 2: VOID (no interval)"; exit 1 }
    m = sd / n; v = (sdd - n * m * m) / (n - 1); se = sqrt(v > 0 ? v : 0) / sqrt(n)
    mr = sr / n; vr = (srr - n * mr * mr) / (n - 1); ser = sqrt(vr > 0 ? vr : 0) / sqrt(n)
    lo = m - 2 * se; hi = m + 2 * se
    printf "  dL (printed column)       %+.4f (%.4f) [%+.4f, %+.4f]  n %d  SD %.4f\n", m, se, lo, hi, n, sqrt(v > 0 ? v : 0)
    printf "  dL (from the L columns)   %+.4f (%.4f) [%+.4f, %+.4f]\n", mr, ser, mr - 2 * ser, mr + 2 * ser
    printf "  the lesson modes part     %+.4f\n", sl / n
    printf "  mode 3 part               %+.4f\n", sm / n
    printf "  the runner printed        dL %+.4f (%s) n %d; lesson %+.4f; mode 3 %+.4f\n", pm, pse, pn, pl, pm3
    agree = (pn == n) && ((pm - m) < 1e-4 && (m - pm) < 1e-4) && ((pl - sl / n) < 1e-4 && (sl / n - pl) < 1e-4) && ((pm3 - sm / n) < 1e-4 && (sm / n - pm3) < 1e-4)
    printf "  the runner agrees with the recompute (mean, parts, n; 1e-4): %s\n", agree ? "yes" : "NO"
    if (n < need) reading = "VOID (too few seeds complete in both arms)"
    else if (se <= 0) reading = "VOID (SE 0)"
    else if (lo > 0 && sl / n > 0) reading = "RAISES"
    else if (hi < 0) reading = "LOWERS"
    else reading = "NOT SHOWN"
    printf "  the registered reading on the recompute: %s\n", reading
    exit (bad1 || bad2 || !agree) ? 1 : 0
  }
' "$log"
