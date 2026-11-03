#!/usr/bin/env python3
# Copyright (c) 2026 Peter Fors
# SPDX-License-Identifier: MIT
#
# Full per-category scoreboard for a bench CSV: overall geomean
# ratio (candidate / reference) and every category sorted worst-to-best. Filenames
# may contain commas, so the six trailing fields are split off the right.
#
# Usage: analyze.py <csv> [reference] [candidate]
import csv, math, sys
from collections import defaultdict

path = sys.argv[1] if len(sys.argv) > 1 else "/tmp/both.csv"
reference = sys.argv[2] if len(sys.argv) > 2 else "image-png"
candidate = sys.argv[3] if len(sys.argv) > 3 else "ffpng"
rows = defaultdict(dict)
cat_ratios = defaultdict(list)
with open(path) as f:
	r = csv.reader(f)
	next(r)
	for row in r:
		p = ','.join(row[:-6])
		dec = row[-6]
		mp = float(row[-1])
		rows[p][dec] = mp

candidate_g = []
reference_g = []
for p, d in rows.items():
	if candidate in d and reference in d:
		candidate_g.append(d[candidate])
		reference_g.append(d[reference])
		cat_ratios[p.split('/')[-2]].append((d[candidate], d[reference]))

def geo(xs):
	return math.exp(sum(math.log(x) for x in xs) / len(xs))

print("OVERALL %s=%.1f %s=%.1f ratio=%.4f  N=%d" % (candidate, geo(candidate_g), reference, geo(reference_g), geo(candidate_g) / geo(reference_g), len(candidate_g)))
print()
print("%-22s %12s %12s %6s %5s" % ("category", candidate, reference, "ratio", "N"))
tot = []
for c in cat_ratios:
	o = [x[0] for x in cat_ratios[c]]
	i = [x[1] for x in cat_ratios[c]]
	go, gi = geo(o), geo(i)
	tot.append((c, go, gi, go / gi, len(o)))
for c, go, gi, rt, n in sorted(tot, key=lambda x: x[3]):
	print("%-22s %12.1f %12.1f %6.3f %5d" % (c, go, gi, rt, n))
