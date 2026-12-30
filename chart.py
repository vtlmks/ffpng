#!/usr/bin/env python3
# Copyright (c) 2026 Peter Fors
# SPDX-License-Identifier: MIT

from colorsys import hls_to_rgb
from decimal import Decimal
from itertools import takewhile
from math import ceil
from pathlib import Path
from typing import NamedTuple

import matplotlib

matplotlib.use("Agg")

import matplotlib.pyplot as plt
from matplotlib.textpath import TextPath
from matplotlib.ticker import MaxNLocator, PercentFormatter

DARK = ("#0d1117", "#c9d1d9", "#9198a1", "#21262d", "#3d444d", ("#42ad9e", "#669fc5", "#778397"))
LIGHT = ("#ffffff", "#1f2328", "#4b5764", "#d8dee4", "#798592", ("#08776c", "#246399", "#536478"))
ROOT = Path(__file__).resolve().parent


class Throughput(NamedTuple):
	ffpng: Decimal
	image_png: Decimal
	gain: Decimal


def read_table(path):
	lines = iter(path.read_text().splitlines())
	for line in lines:
		if line.startswith("| Category | Images |"):
			break
	else:
		raise ValueError("missing category throughput table")

	header = [cell.strip() for cell in line.strip("|").split("|")[2:]]
	cpus = []
	for column in range(0, len(header), 3):
		project, reference, ratio = header[column:column + 3]
		if not project.endswith(" ffpng") or (reference, ratio) != ("image-png", "Ratio"):
			raise ValueError(f"unexpected CPU columns: {project}, {reference}, {ratio}")
		cpus.append(project.removesuffix(" ffpng"))

	next(lines)  # Markdown table separator
	results = {}
	for line in takewhile(lambda line: line.startswith("|"), lines):
		cells = [cell.strip().strip("*") for cell in line.strip("|").split("|")]
		if len(cells) != 2 + 3 * len(cpus):
			raise ValueError(f"missing throughput values for {cells[0]}")
		results[cells[0]] = [
			Throughput(Decimal(project), Decimal(reference), (Decimal(ratio) - 1) * 100)
			for project, reference, ratio in zip(cells[2::3], cells[3::3], cells[4::3], strict=True)
		]
	return cpus, results


def draw(cpus, results, output, theme):
	background, ink, muted, grid, border, series = theme
	primary = cpus.index("9950X3D")
	categories = ["Overall"] + sorted((c for c in results if c != "Overall"), key=lambda c: results[c][primary].gain)
	colors = list(series)
	for i in range(len(series), len(cpus)):
		colors.append(hls_to_rgb((0.08 + (i - 2) * 0.618034) % 1, 0.66, 0.38))

	plt.rcParams["font.family"] = "DejaVu Sans"
	width = 10.5
	longest = max(TextPath((0, 0), cpu, size=10).get_extents().width for cpu in cpus)
	columns = min(len(cpus), max(1, int((width * 72 - 32) / (longest + 48))))
	header = 0.94 + 0.24 * ceil(len(cpus) / columns)
	group_pitch = len(cpus) + 0.72
	starts = [i * group_pitch + (0.85 if i else 0) for i in range(len(categories))]
	top, bottom = -0.6, starts[-1] + len(cpus) - 0.4
	height = header + (bottom - top) * 0.185 + 0.84
	fig, ax = plt.subplots(figsize=(width, height), facecolor=background)
	fig.subplots_adjust(left=0.177, right=0.654, top=1 - header / height, bottom=0.84 / height)
	ax.set_facecolor(background)
	columns_right = (0.728, 0.842, 0.975)
	for x, title in zip(columns_right, ("Gain", "ffpng MP/s", "image-png MP/s")):
		fig.text(x, 1 - (header - 0.09) / height, title, ha="right", fontsize=9, weight="bold", color=ink)

	for i, cpu in enumerate(cpus):
		values = [results[category][i] for category in categories]
		positions = [start + i for start in starts]
		ax.barh(positions, [float(v.gain) for v in values], height=0.76, color=colors[i], label=cpu)
		for y, value in zip(positions, values):
			for x, label in zip(columns_right, (f"{value.gain:+.1f}%", f"{value.ffpng:.1f}", f"{value.image_png:.1f}")):
				ax.annotate(label, (x, y), xycoords=(fig.transFigure, ax.transData), ha="right", va="center", fontsize=9, color=ink)

	ax.set_ylim(bottom, top)
	ax.set_yticks([start + (len(cpus) - 1) / 2 for start in starts], ["Overall geomean"] + categories[1:])
	ax.get_yticklabels()[0].set_weight("bold")
	ax.tick_params(axis="y", length=0, pad=9, labelsize=10, colors=ink)
	ax.tick_params(axis="x", length=0, pad=5, labelsize=9, colors=muted)
	ax.xaxis.set_major_locator(MaxNLocator(nbins=6, steps=[1, 2, 2.5, 5, 10]))
	ax.xaxis.set_major_formatter(PercentFormatter(xmax=100, decimals=0))
	ax.margins(x=0.03)
	ax.set_axisbelow(True)
	ax.grid(axis="x", color=grid, linewidth=0.8)
	ax.axvline(0, color=muted, linewidth=0.85, linestyle=(0, (3, 3)), clip_on=False)
	divider_y = (len(cpus) - 1 + starts[1]) / 2
	plot = ax.get_position()
	ax.axhline(divider_y, xmax=(columns_right[-1] - plot.x0) / plot.width, color=border, linewidth=0.75, clip_on=False)
	ax.spines[:].set_visible(False)
	ax.set_xlabel("Throughput advantage over image-png (%)", fontsize=10, color=ink, labelpad=8)

	fig.text(0.026, 1 - 0.14 / height, "ffpng vs image-png", va="top", fontsize=20, weight="bold", color=ink)
	fig.text(0.026, 1 - 0.55 / height, "2,848 PNG images  ·  CPU boost enabled  ·  x86-64-v3", va="top", fontsize=10, color=muted)
	fig.legend(loc="upper left", bbox_to_anchor=(0.026, 1 - 0.8 / height), ncols=columns, borderaxespad=0, borderpad=0, frameon=False, labelcolor=ink, fontsize=10, handlelength=1.4)
	fig.text(0.026, 0.12 / height, "Geometric mean of per-image median throughput  ·  GCC 16.2.0  ·  Rust 1.98.0-nightly", fontsize=9, color=muted)
	output.parent.mkdir(parents=True, exist_ok=True)
	fig.savefig(output, dpi=160, facecolor=background)
	plt.close(fig)


if __name__ == "__main__":
	cpus, results = read_table(ROOT / "BENCHMARKS.md")
	draw(cpus, results, ROOT / "charts" / "throughput-advantage.png", DARK)
	draw(cpus, results, ROOT / "charts" / "throughput-advantage-light.png", LIGHT)
