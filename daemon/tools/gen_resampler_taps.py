#!/usr/bin/env python3
"""Design the FIR table used by daemon/src/assistant/resampler_16_24.hpp.

The resampler turns 16 kHz PCM16 into 24 kHz (ratio 3/2): zero-stuff by 3, run a
linear-phase low-pass designed on the 48 kHz grid, decimate by 2. The 144-tap
prototype splits into 3 polyphase branches of 48 taps; this script quantises every
branch to int32 Q15 with unity DC gain and rewrites the block between the
RESAMPLER_TAPS_BEGIN / RESAMPLER_TAPS_END markers of the header. Everything outside
the markers is hand-written and left untouched.

Pure stdlib and deterministic: re-running it on an unchanged header is a no-op.

Usage:
  gen_resampler_taps.py             rewrite the table in the header
  gen_resampler_taps.py --check     exit 1 if the header's table is stale
  gen_resampler_taps.py --stdout    print the table block, touch nothing
  gen_resampler_taps.py --out PATH  header to update (default: the one in this repo)
"""
import argparse
import cmath
import math
import os
import sys

TAPS = 144                       # prototype length on the 48 kHz grid
PHASES = 3                       # upsampling factor, one branch per phase
TAPS_PER_PHASE = TAPS // PHASES  # 48 taps per branch
FS = 48000.0                     # grid rate: 16 kHz * 3
CUTOFF_HZ = 7200.0               # -6 dB point, 0.30 of 24 kHz
KAISER_BETA = 8.0                # ~80 dB sidelobes
FRAC_BITS = 15
SCALE = 1 << FRAC_BITS           # 32768 == unity DC gain of one branch

PASSBAND_HZ = 7000.0             # ripple is reported up to here
IMAGE_BAND_HZ = 8000.0           # the lowest image of a 16 kHz input lands at 8 kHz
MIN_IMAGE_DB = -42.0             # required worst-case gain in the image band

MARK_BEGIN = "// RESAMPLER_TAPS_BEGIN"
MARK_END = "// RESAMPLER_TAPS_END"
DEFAULT_HEADER = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)),
                                               "..", "src", "assistant", "resampler_16_24.hpp"))


def bessel_i0(x):
    # I0(x) = sum_k ((x/2)^(2k) / (k!)^2); converges within ~30 terms for Kaiser betas.
    term = 1.0
    total = 1.0
    quarter = (x * 0.5) ** 2
    k = 1
    while True:
        term *= quarter / (k * k)
        total += term
        if term < total * 1e-17:
            return total
        k += 1


def design():
    """Return (float prototype, [(int32 row, float row) per phase])."""
    alpha = (TAPS - 1) / 2.0
    norm = 2.0 * CUTOFF_HZ / FS
    window_norm = bessel_i0(KAISER_BETA)
    proto = []
    for n in range(TAPS):
        m = n - alpha
        x = norm * m
        sinc = 1.0 if abs(x) < 1e-12 else math.sin(math.pi * x) / (math.pi * x)
        r = m / alpha
        kaiser = bessel_i0(KAISER_BETA * math.sqrt(max(0.0, 1.0 - r * r))) / window_norm
        proto.append(norm * sinc * kaiser)

    # Every polyphase branch gets its own unity DC gain (so a DC input produces no
    # ripple at the 8 kHz phase-cycle rate), then largest-remainder rounding keeps
    # each branch at exactly SCALE with every tap within 1 LSB of its ideal value.
    rows = []
    for p in range(PHASES):
        row = proto[p::PHASES]
        gain = math.fsum(row)
        row = [t / gain for t in row]
        scaled = [t * SCALE for t in row]
        taps = [math.floor(t) for t in scaled]
        leftover = SCALE - sum(taps)
        order = sorted(range(TAPS_PER_PHASE), key=lambda i: scaled[i] - taps[i], reverse=True)
        for i in order[:leftover]:
            taps[i] += 1
        rows.append((taps, row))
    return proto, rows


def response_db(rows, freqs):
    """DTFT magnitude of the quantised prototype at `freqs`, relative to its DC gain."""
    h = [0.0] * TAPS
    for p, (taps, _) in enumerate(rows):
        for j, t in enumerate(taps):
            h[p + PHASES * j] = t
    dc = math.fsum(h)
    out = []
    for f in freqs:
        rot = cmath.exp(-2j * math.pi * f / FS)
        z = 1 + 0j
        acc = 0j
        for t in h:
            acc += t * z
            z *= rot
        out.append(20.0 * math.log10(abs(acc) / dc + 1e-30))
    return out


def measure(rows):
    freqs = [float(f) for f in range(0, int(FS / 2) + 1)]  # 1 Hz grid over 0..24 kHz
    db = response_db(rows, freqs)

    def first_below(start_hz, level):
        for f, g in zip(freqs, db):
            if f >= start_hz and g <= level:
                return f
        return float("nan")

    passband = [(f, g) for f, g in zip(freqs, db) if f <= PASSBAND_HZ]
    flat = [(f, g) for f, g in passband if f <= 6000.0]
    image = [(f, g) for f, g in zip(freqs, db) if f >= IMAGE_BAND_HZ]
    return {
        "ripple_db": max(abs(g) for _, g in passband),
        "ripple_at_hz": max(passband, key=lambda fg: abs(fg[1]))[0],
        "flat_ripple_db": max(abs(g) for _, g in flat),
        "image_db": max(g for _, g in image),
        "image_at_hz": max(image, key=lambda fg: fg[1])[0],
        "at_8k_db": db[int(IMAGE_BAND_HZ)],
        "minus_6db_hz": first_below(CUTOFF_HZ / 2.0, -6.0),
        "edge_42db_hz": first_below(CUTOFF_HZ, -42.0),
        "edge_60db_hz": first_below(CUTOFF_HZ, -60.0),
        "edge_80db_hz": first_below(CUTOFF_HZ, -80.0),
    }


def format_block(rows, m):
    lines = [MARK_BEGIN,
             f"// {TAPS}-tap linear-phase Kaiser low-pass on the 48 kHz grid: fc = {CUTOFF_HZ:.0f} Hz, "
             f"beta = {KAISER_BETA:.1f},",
             f"// int32 Q{FRAC_BITS}, phase-major [{PHASES}][{TAPS_PER_PHASE}]: row p holds taps p, p+3, ..., "
             f"p+{TAPS - PHASES};",
             f"// every row sums to {SCALE}. Measured on the quantised table: passband 0-{PASSBAND_HZ:.0f} Hz "
             f"ripple {m['ripple_db']:.4f} dB,",
             f"// image band >= {IMAGE_BAND_HZ:.0f} Hz {m['image_db']:.1f} dB."
             " Generated by daemon/tools/gen_resampler_taps.py -- do not edit.",
             f"inline constexpr int32_t kResampler16kTo24kTaps[{PHASES}][{TAPS_PER_PHASE}] = {{"]
    for p, (taps, _) in enumerate(rows):
        lines.append(f"    {{ // phase {p}")
        for j in range(0, TAPS_PER_PHASE, 8):
            chunk = ", ".join(f"{t:6d}" for t in taps[j:j + 8])
            lines.append(f"        {chunk},")
        lines.append("    }," if p + 1 < PHASES else "    },")
    lines.append("};")
    lines.append(MARK_END)
    return "\n".join(lines) + "\n"


def update_header(path, block, check):
    with open(path, "r", encoding="utf-8", newline="") as f:
        text = f.read()
    if MARK_BEGIN not in text or MARK_END not in text:
        sys.exit(f"error: markers {MARK_BEGIN} / {MARK_END} not found in {path}; "
                 "the header carries hand-written code, restore it from git")
    begin = text.index(MARK_BEGIN)
    end = text.index(MARK_END, begin) + len(MARK_END)
    eol = "\r\n" if "\r\n" in text else "\n"
    updated = text[:begin] + block.rstrip("\n").replace("\n", eol) + text[end:]
    if updated == text:
        print(f"{path}: taps up to date")
        return 0
    if check:
        print(f"{path}: taps are stale, run {os.path.basename(sys.argv[0])}")
        return 1
    with open(path, "w", encoding="utf-8", newline="") as f:
        f.write(updated)
    print(f"{path}: taps written")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="verify the header matches, do not write")
    parser.add_argument("--stdout", action="store_true", help="print the table block instead of writing")
    parser.add_argument("--out", default=DEFAULT_HEADER, help="header to update")
    args = parser.parse_args()

    _, rows = design()
    m = measure(rows)
    print(f"design: N={TAPS} taps @ {FS:.0f} Hz grid, {PHASES} phases x {TAPS_PER_PHASE} taps, "
          f"Kaiser beta={KAISER_BETA}, fc={CUTOFF_HZ:.0f} Hz, int32 Q{FRAC_BITS}")
    for p, (taps, row) in enumerate(rows):
        err = max(abs(t - v * SCALE) for t, v in zip(taps, row))
        print(f"phase {p}: dc gain {sum(taps)} (x/32768), taps {min(taps)}..{max(taps)}, "
              f"max quantisation error {err:.3f} LSB")
    print(f"passband 0-{PASSBAND_HZ:.0f} Hz ripple: {m['ripple_db']:.4f} dB (at {m['ripple_at_hz']:.0f} Hz); "
          f"0-6000 Hz: {m['flat_ripple_db']:.4f} dB")
    print(f"-6 dB point: {m['minus_6db_hz']:.0f} Hz")
    print(f"image band >= {IMAGE_BAND_HZ:.0f} Hz: worst {m['image_db']:.1f} dB at {m['image_at_hz']:.0f} Hz "
          f"(at 8000 Hz: {m['at_8k_db']:.1f} dB)")
    print(f"stop-band edges: -42 dB from {m['edge_42db_hz']:.0f} Hz, -60 dB from {m['edge_60db_hz']:.0f} Hz, "
          f"-80 dB from {m['edge_80db_hz']:.0f} Hz")
    if m["image_db"] > MIN_IMAGE_DB:
        print(f"FAIL: image band attenuation {m['image_db']:.1f} dB exceeds {MIN_IMAGE_DB:.0f} dB; "
              "adjust KAISER_BETA / CUTOFF_HZ")
        return 2

    block = format_block(rows, m)
    if args.stdout:
        sys.stdout.write(block)
        return 0
    return update_header(args.out, block, args.check)


if __name__ == "__main__":
    sys.exit(main())
