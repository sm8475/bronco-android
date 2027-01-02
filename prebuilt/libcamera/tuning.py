#!/usr/bin/env python3
"""tuning.py STOCK_DIR OUT_DIR

Make the tuning files of libcamera's software ISP for the four cameras. STOCK_DIR has the
camera tuning of the stock vendor image (com.qti.tuned.*.bin). The results have values
from those closed files: make them yourself, and do not publish them.

Taken over are the colour of white under each light source, the colour matrices, the lens
shading and the tone curve. Everything else is in the YAML files next to this program.
"""
import struct
import sys
from pathlib import Path

# Colour temperatures of the reference points on the curve of glowing bodies.
# The points between them (4 to 6) are fluorescent lamps, off that curve.
LIGHTS = {0: 15000, 1: 7500, 2: 6500, 3: 5000, 7: 2850, 8: 2300, 9: 1850}
GRID, COLUMNS, ROWS = 17, 17, 13


class Tuning:
    """Entries of 60 bytes (id, name, parent, offset, size, id) and their data."""

    def __init__(self, path):
        with open(path, "rb") as source:
            self.blob = source.read()
        if not self.blob.startswith(b"QTI Chromatix Header"):
            sys.exit("not a camera tuning file")
        size, = struct.unpack_from("<I", self.blob, 0xb0)
        self.data, = struct.unpack_from("<I", self.blob, 0xb8)
        self.entries = []
        for at in range(0xcc, 0xcc + size // 60 * 60, 60):
            _, name, _, offset, length, _ = struct.unpack_from("<I40siIII", self.blob, at)
            self.entries.append((name.split(b"\0")[0].decode("latin1"), offset, length))

    def floats(self, index):
        _, offset, length = self.entries[index]
        return struct.unpack_from(f"<{length // 4}f", self.blob, self.data + offset)

    def tree(self, index):
        """Leaves of the trigger tree at INDEX: [(ranges on the way, values)]"""
        leaves = []

        def walk(at, path):
            name, _, length = self.entries[at]
            if name != "trigger":
                raise ValueError(f"unexpected {name} at {at}")
            if not length:
                if self.entries[at + 1][0] != "region":
                    raise ValueError(f"no values at {at}")
                leaves.append((path, self.floats(at + 1)))
                return at + 2
            values = self.floats(at)
            at += 1
            for low, high in zip(values[::6], values[1::6]):
                at = walk(at, path + [(low, high)])
            return at + 1

        walk(index + 1, [])
        return leaves

    def trees(self, name):
        for index, entry in enumerate(self.entries):
            if entry[0] == name:
                yield self.tree(index)


def white(tuning):
    index = [e[0] for e in tuning.entries].index("refPtV1")
    values = tuning.floats(index)[6:]
    points = {kelvin: values[2 * i:2 * i + 2] for i, kelvin in LIGHTS.items()}
    if not all(0.05 < v < 3 for p in points.values() for v in p):
        sys.exit("unexpected white points")
    return dict(sorted(points.items()))


def by_temperature(leaves):
    """The set for no flash and normal light with the most colour temperatures"""
    groups = {}
    for path, values in leaves:
        if (0, 0) in path:
            groups.setdefault(tuple(path[:-1]), []).append((path[-1], values))
    return max(groups.values(), key=len, default=[])


def matrices(tuning):
    best = max((by_temperature(t) for t in tuning.trees("mod_cc13_trigger_data")),
               key=len)
    result = {}
    for (low, high), values in best:
        rows = [values[i:i + 3] for i in (0, 3, 6)]
        if any(abs(sum(row) - 1) > 0.03 for row in rows):
            sys.exit("a colour matrix would tint white")
        result[int(low)] = result[int(high)] = rows
    return dict(sorted(result.items()))


def shading(tuning, blue_edge):
    def useful(leaves):
        return [(p, v) for p, v in leaves if v[0] > 1.2]

    best = max((by_temperature(u) for t in tuning.trees("mod_lsc41_trigger_data")
                if (u := useful(t))), key=len)
    if len(best) == 3:
        # The first set is for filament bulbs, whose infrared needs more red at
        # the edges. Warm lamps are LEDs now, which need about half of that.
        (_, first), (_, second) = best[0], best[1]
        warm = tuple((a + b) / 2 for a, b in zip(first, second))
        best = [(best[0][0], warm)] + best[1:]
    count = COLUMNS * ROWS
    result = {}
    for (low, high), values in best:
        red, green1, green2, blue = (values[i * count:(i + 1) * count] for i in range(4))
        green = [(a + b) / 2 for a, b in zip(green1, green2)]
        table = {}
        for name, channel in (("r", red), ("g", green), ("b", blue)):
            if not all(0.9 < v < 8 for v in channel):
                sys.exit("unexpected lens shading")
            extra = blue_edge if name == "b" else 0
            # libcamera wants steps of 1/64, up to 255
            table[name] = [min(round(v * (1 + extra * off_centre(x, y)) * 64), 255)
                           for y, row in enumerate(resample(channel))
                           for x, v in enumerate(row)]
        for kelvin in {max(int(low), 1500), int(high)}:
            result[kelvin] = table
    return dict(sorted(result.items()))


def tone(tuning):
    """The first curve that depends on the light, for normal brightness"""
    for leaves in tuning.trees("mod_gamma15_trigger_data"):
        if len(leaves) < 3:
            continue
        curve = leaves[1][1][:257]
        top = curve[-1]
        # The other curves in the file are much flatter or steeper.
        if top > 900 and 0.4 < curve[46] / top < 0.56 and curve[5] / top < 0.12:
            if any(a > b for a, b in zip(curve, curve[1:])):
                sys.exit("the tone curve falls")
            return [value / top for value in curve]
    sys.exit("no tone curve")


def off_centre(x, y):
    """Squared distance from the middle of a 4:3 picture, 1 in the corners"""
    across, down = 2 * x / (COLUMNS - 1) - 1, 2 * y / (GRID - 1) - 1
    return (16 * across ** 2 + 9 * down ** 2) / 25


def resample(channel):
    """COLUMNS x ROWS values to GRID x GRID, over the same area"""
    rows = [channel[y * COLUMNS:(y + 1) * COLUMNS] for y in range(ROWS)]
    for y in range(GRID):
        at = y * (ROWS - 1) / (GRID - 1)
        top = min(int(at), ROWS - 2)
        part = at - top
        yield [a * (1 - part) + b * part for a, b in zip(rows[top], rows[top + 1])]


def convert(base, stock, blue_edge):
    """BASE with the values of the file STOCK. BLUE_EDGE is how much more blue the
    corners need than the stock tables give."""
    tuning = Tuning(stock)
    numbers = lambda values: "[ " + ", ".join(f"{v:.4f}" for v in values) + " ]"

    awb = ["  - Awb:", "      algorithm: bayes", "      colourGains:"]
    for kelvin, (red, blue) in white(tuning).items():
        awb += [f"        - ct: {kelvin}", f"          gains: {numbers((1 / red, 1 / blue))}"]
    # One mean colour per picture says little, so the preference for common light
    # has to be weak. Lamps may be a little off the curve.
    awb += ["      priors:", "        - lux: 0", "          ct: [ 1850, 2500, 7500, 15000 ]",
            "          probability: [ 0.97, 1.0, 1.0, 0.97 ]",
            "      transversePos: 0.04", "      transverseNeg: 0.04", "      AwbMode:"]
    for name, low, high in (("Auto", 1850, 15000), ("Incandescent", 2300, 3000),
                            ("Fluorescent", 3500, 5000), ("Daylight", 5000, 6500),
                            ("Cloudy", 6500, 8000)):
        awb += [f"        {name}:", f"          lo: {low}", f"          hi: {high}"]
    lsc = ["  - Lsc:", "      type: table", "      sets:"]
    for kelvin, table in shading(tuning, blue_edge).items():
        lsc.append(f"        - ct: {kelvin}")
        lsc += [f"          {name}: {values}" for name, values in table.items()]
    ccm = ["  - Ccm:", "      ccms:"]
    for kelvin, rows in matrices(tuning).items():
        ccm += [f"        - ct: {kelvin}", f"          ccm: {numbers(v for r in rows for v in r)}"]

    # The other two need the colour temperature of the same frame, so Awb is first.
    if base.count("  - Awb:\n") != 1:
        sys.exit("the YAML file has no plain Awb entry")
    if base.count("  - Adjust:\n") != 1:
        sys.exit("the YAML file has no plain Adjust entry")
    # The curve is applied to each colour by itself, which makes dark ones stronger.
    base = base.replace("  - Adjust:\n",
                        f"  - Adjust:\n      toneCurve: {numbers(tone(tuning))}\n"
                        "      saturation: 0.87\n")
    return base.replace("  - Awb:\n", "\n".join(awb + lsc + ccm) + "\n")


def insert(base, after, text):
    if base.count(after) != 1:
        sys.exit(f"the YAML file needs one line {after.strip()!r}")
    return base.replace(after, after + text)


def sensitivity(base, size, factor):
    """How the mode with all pixels differs from the one that joins four, as measured"""
    return insert(base, "  - Agc:\n", f"""      # Measured against the mode that joins four pixels
      sensitivities:
        - size: [ {size} ]
          factor: {factor}
""")


def main():
    stock, out = map(Path, sys.argv[1:])
    here = Path(__file__).parent
    plain = (here / "uncalibrated-10bit.yaml").read_text()
    focus = (here / "uncalibrated-10bit-af.yaml").read_text()
    files = {name: stock / f"com.qti.tuned.mot_bronco_{name}.bin" for name in ("ov50a", "hi1336", "ov32b40")}

    main_camera = convert(focus, files["ov50a"], 0)
    main_camera = sensitivity(main_camera, "8192, 6144", 0.853)
    main_camera = insert(main_camera, "      blackLevel: 4096\n", """      corrections:
        # With some light, all come out lower than in the 4096x3072 mode, red the
        # most. That fades towards full darkness: this fits what is dark, not black.
        - size: [ 8192, 6144 ]
          offset: [ -61, -24, -38 ]
""")
    main_camera = insert(main_camera, "  - Af:\n", """      # Range of lens positions that look alike at 8192x6144
      depth: 80
      # Phase detection, measured on this module: samples of shift for 1000 lens
      # units, and how far the position without a shift is from the sharpest one
      phase: { slope: 0.77, offset: 115 }
""")
    (out / "ov50a.yaml").write_text(main_camera)
    # White paper on the ultrawide lens came out 10 % short of blue in the corners.
    (out / "hi1336.yaml").write_text(convert(focus, files["hi1336"], 0.11))
    front = convert(plain, files["ov32b40"], 0)
    (out / "ov32b40.yaml").write_text(sensitivity(front, "6528, 4896", 0.377))
    (out / "gc02m1.yaml").write_text(plain)


if __name__ == "__main__":
    main()
