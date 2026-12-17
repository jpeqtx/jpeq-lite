#!/usr/bin/env python3
"""Differential fuzz: random structured specs rendered by the Python
reference (dcr_render.py) vs the C++ core; exact string equality.

Usage: differential_fuzz.py [seed] [count]
Generates a throwaway C++ program in a temp dir, compiles it against
the core, and runs it.  Not part of `make test` (needs the Python
reference tree); run it after any template change.
"""

from __future__ import annotations

import pathlib
import random
import subprocess
import sys
import tempfile

CORE = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(CORE / "tools"))
sys.path.insert(0, str(CORE.parent.parent / "logic-completeness-2026-12-13"))
import gen_regression_cases as gen  # noqa: E402
from dcr_render import DcrRenderer  # noqa: E402

TIME = "2026/12/13 05:35"


def rnd_spec(rng: random.Random) -> dict:
    kind = rng.choice([
        "mt43_eew", "mt43_hypocenter", "mt43_intensity", "mt43_nankai",
        "mt43_tsunami", "mt43_nw_pacific_tsunami", "mt43_volcano",
        "mt43_ashfall", "mt43_weather", "mt43_flood", "mt43_typhoon",
        "mt43_marine", "mt44_j_alert", "mt44_l_alert", "mt44_test",
        "mt44", "mt44_overseas", "mt43_future",
    ])
    s = {"kind": kind, "time": TIME}
    if kind.startswith("mt43"):
        s.update(rc=rng.choice([1, 2, 3, 7]), dc=rng.randint(1, 15),
                 it=rng.choice([0, 0, 1, 2]))
        if rng.random() < 0.1:
            s["vn"] = rng.choice([1, 2])
    else:
        s.update(a1=rng.choice([0, 1, 1, 2, 3]),
                 country=rng.choice([111, 111, 71, 999]),
                 provider=rng.choice([2, 3, 4, 5, 7]))
    fields = {
        "epicenter": [906, 11, 9999, 0], "magnitude": [6.5, 3.0, 9.9],
        "depth_km": [40, 10, 700], "intensity_upper": [1, 7, 13, 99],
        "intensity": [1, 4, 7, 99], "info": [1, 4, 5, 6, 15, 99],
        "page": [1, 2], "pages": [2], "warning": [4, 12, 22, 52, 98, 3],
        "region": [101, 2, 430000, 5100, 890909000100, 999],
        "height": [1, 3, 9, 99], "notice": [121, 201, 0, 999],
        "potential": [0, 2, 5, 99], "volcano": [503, 101, 9999],
        "type": [1, 2, 9], "phenomenon": [1, 2, 9], "hours": [1, 6, 99],
        "prefecture": [1, 43, 47, 99], "subcategory": [1, 2, 11, 99],
        "state": [1, 2, 9], "old_level": [3, 4], "level": [3, 5],
        "level_code": [1, 2, 4, 15, 99], "number": [1, 12],
        "reference_time": [1, 2, 3, 9], "scale": [0, 1, 2, 9],
        "pressure_hpa": [950, 1000], "wind_ms": [45, 0],
        "hazard": [8, 13, 68, 113, 999], "severity": [0, 2, 3, 9],
        "instruction": [1, 8, 126, 128, 136, 512, 513, 999],
        "latitude_hemisphere": [0, 1], "longitude_hemisphere": [0, 1],
        "library_version": [1], "onset_code": [0, 500, 12000],
        "b4_bits": [0, 7],
    }
    for key, values in fields.items():
        if rng.random() < 0.75:
            s[key] = rng.choice(values)
    for key, values in {
        "latitude": ["25.0", "50.0"], "longitude": ["130.0", "142.0"],
        "name": ["EXAMPLE", "台風"], "movement": ["NNE 20km/h", "停滞"],
        "arrival": ["06:05", "30:62", "31:63"], "since": ["05:30"],
        "previous": ["X | M:6.5"], "headline_ja": ["南海トラフ地震臨時情報（調査中）"],
        "instruction_library": ["a", "b", "country", "japan"],
    }.items():
        if rng.random() < 0.6:
            s[key] = rng.choice(values)
    if rng.random() < 0.8:
        s["regions"] = [rng.choice([1, 57, 58, 71, 0, 999])
                        for _ in range(rng.randint(0, 3))]
    if rng.random() < 0.8:
        s["municipalities"] = [rng.choice([4321400, 110000, 43214, 0, 9999999])
                               for _ in range(rng.randint(0, 3))]
    if rng.random() < 0.8:
        s["prefectures"] = [rng.choice([1, 13, 43, 0, 99])
                            for _ in range(rng.randint(0, 3))]
    if rng.random() < 0.15:
        s["ex11"] = True
    # The Python reference prints the literal "None" for a missing
    # weather/flood level; the C++ core deliberately renders the
    # visible "(level missing)" form instead (documented deviation,
    # see design/architecture-v0.1.md bug-hunt note).  Keep level
    # present here so the fuzz compares everything else exactly.
    s.setdefault("level", 5)
    if kind == "mt43_future":
        s["some_code"] = 123
    # Drop fields the C++ Spec does not carry as-is.
    s.pop("some_code", None)
    return s


def emit_cpp(cases) -> str:
    lines = [
        '#include <cstdio>',
        '#include <fstream>',
        '#include <vector>',
        '#include "jpeq_lite/dictionary.hpp"',
        '#include "jpeq_lite/render.hpp"',
        'using namespace jpeq_lite;',
        'int main(int argc, char** argv) {',
        '  std::ifstream in(argv[1], std::ios::binary);',
        '  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)),'
        ' std::istreambuf_iterator<char>());',
        '  Dictionary d; std::string err;',
        '  if (!d.load(bytes.data(), bytes.size(), true, &err)) return 2;',
        '  Renderer r(&d); int fail = 0;',
    ]
    for i, (spec, expected) in enumerate(cases):
        lines.append('  { Spec s;')
        for key, value in spec.items():
            if key in gen.INT_FIELDS:
                lines.append(f'    s.{key} = int64_t({int(value)});')
            elif key == "magnitude":
                lines.append(f'    s.magnitude = {float(value)!r};')
            elif key in gen.STR_FIELDS:
                lines.append(f'    s.{key} = {gen.cpp_str(str(value))};')
            elif key in gen.LIST_FIELDS:
                items = ", ".join(f"int64_t({int(v)})" for v in value)
                lines.append(f'    s.{key} = {{{items}}}; s.has_{key} = true;')
            elif key in gen.BOOL_FIELDS:
                lines.append(f'    s.{key} = {"true" if value else "false"};')
            else:
                raise SystemExit(f"unmapped field {key}")
        exp = ", ".join(gen.cpp_str(e) for e in expected)
        lines.append(f'    std::vector<std::string> exp{{{exp}}};')
        lines.append('    auto got = r.render(s);')
        lines.append(f'    if (got != exp) {{ ++fail; '
                     f'std::printf("case {i} kind=%s\\n", s.kind->c_str());')
        lines.append('      for (auto& l : exp) std::printf("  exp %s\\n", l.c_str());')
        lines.append('      for (auto& l : got) std::printf("  got %s\\n", l.c_str()); }')
        lines.append('  }')
    lines.append(f'  std::printf("{len(cases)} cases, %d failed\\n", fail);')
    lines.append('  return fail ? 1 : 0; }')
    return "\n".join(lines) + "\n"


def main() -> int:
    seed = int(sys.argv[1]) if len(sys.argv) > 1 else 20261213
    count = int(sys.argv[2]) if len(sys.argv) > 2 else 600
    rng = random.Random(seed)
    renderer = DcrRenderer(str(
        CORE.parent.parent / "logic-completeness-2026-12-13" / "dcr_dict.json"))
    cases = []
    for _ in range(count):
        spec = rnd_spec(rng)
        cases.append((spec, renderer.render(spec)))
    with tempfile.TemporaryDirectory() as td:
        src = pathlib.Path(td) / "fuzz.cpp"
        exe = pathlib.Path(td) / "fuzz"
        src.write_text(emit_cpp(cases), encoding="utf-8")
        subprocess.run(
            ["g++", "-std=c++17", "-O2", "-Wall", "-Wextra",
             f"-I{CORE / 'include'}", str(CORE / "src/dictionary.cpp"),
             str(CORE / "src/render.cpp"), str(src), "-o", str(exe)],
            check=True)
        result = subprocess.run(
            [str(exe), str(CORE / "data/dcr_dict.bin")])
        return result.returncode


if __name__ == "__main__":
    sys.exit(main())
