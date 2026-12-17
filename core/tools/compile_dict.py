#!/usr/bin/env python3
"""Compile a JPEQ JSON dictionary to the compact JPD1 binary format.

Format v1 (all integers little-endian):

  Header, 64 bytes
    0   4s  magic "JPD1"
    4   u16 format version (=1)
    6   u16 header size (=64)
    8   u32 entry count
    12  u32 string-pool size in bytes
    16  u32 entries offset (=64)
    20  u32 pool offset (=64 + entry_count*28, 4-aligned)
    24  u32 total file size
    28  u32 CRC-32 (zlib) of the whole file with this field zeroed
    32  16s first 16 bytes of SHA-256 of the source JSON
    48  16s namespace, NUL-padded ASCII (e.g. "dcr", "jpeq")

  Entry record, 28 bytes, sorted by key bytes (binary-searchable;
  the whole record array is the index and is meant to be copied to
  PSRAM at boot, while the pool may stay memory-mapped in flash):
    u32 key_off, u32 en_off, u32 aux_off, u32 source_off
        (offsets into the string pool; strings are length-delimited,
         not NUL-terminated, so lookup is zero-copy string_view)
    u16 key_len, u16 en_len (0xFFFF = untranslated / en is null),
        u16 aux_len, u16 source_len
    u8  status code (see STATUS_CODES; original text kept in aux
        as status_text=... whenever it is not a plain known code)
    u8  flags (1=en contains Japanese, 2=range key, 4=en is null)
    u16 reserved (=0)

  String pool: every distinct key/en/aux/source string once,
  sorted by bytes for reproducibility.  Pool[0] is a zero byte so
  the empty string is (off=0, len=0).

Flattening rules:
  * A dict containing "en" is a leaf entry.  Its key is the slash
    path, e.g. "epicenter/906", "dcx_provider/111/2".
  * A plain string value is a leaf with that string as en
    (jpeq_dict style, e.g. "pref/<Japanese name>" -> "HOKKAIDO").
  * A list value is a leaf with en = ",".join(items), aux type=list.
  * aux carries every other scalar leaf field except ja/note/en/
    source/status, as "k=v" pairs joined by 0x1F (header, jpeq_tag,
    jpeq_level, standard_area_code, pref, code, ...).
  * "ja" is NOT stored on device: it stays in the source JSON for
    spec-change detection on the host, and keeping it off the
    device removes a Japanese-leak surface.  Provenance is kept
    via source + status + the source SHA-256 in the header.
  * "note" is NOT stored (free-form host-side annotation; counted
    in the manifest).  Nothing credential-like can ride along.
  * The top-level "meta" section is not stored (counted in the
    manifest); its identity is pinned by the source hash.
  * Untranslated (en=null), reserved and range entries ("1-5")
    are stored as first-class entries, never dropped.
  * Duplicate JSON keys anywhere abort the compile (the historical
    river-name duplicate-key defect must not pass silently).

The compiler re-reads the binary it wrote and verifies CRC, sort
order, bounds, and a full key->en round trip against the flattened
source before reporting success.  Output is deterministic: two
runs over the same input produce identical bytes.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import pathlib
import re
import struct
import sys
import zlib
from collections import Counter

MAGIC = b"JPD1"
VERSION = 1
HEADER_SIZE = 64
ENTRY = struct.Struct("<IIIIHHHHBBH")  # 28 bytes
assert ENTRY.size == 28
EN_NULL = 0xFFFF
FLAG_EN_JAPANESE = 1
FLAG_RANGE_KEY = 2
FLAG_EN_NULL = 4
JP_RE = re.compile(r"[぀-ヿㇰ-ㇿ㐀-䶿一-鿿ｦ-ﾟ]")
RANGE_RE = re.compile(r"^\d+-\d+$")

STATUS_CODES = {
    None: 0,
    "": 0,
    "normal": 0,
    "reserved": 1,
    "proposal_pending_decision": 3,
    "fixed_form_exception": 4,
    "resolved_by_reference": 5,
}


def status_code(status):
    if status in STATUS_CODES:
        return STATUS_CODES[status]
    if isinstance(status, str) and status.startswith("proposed"):
        return 2
    if isinstance(status, str) and status.startswith("existing"):
        return 6
    return 8  # other: original text preserved in aux status_text


class DuplicateKeyError(ValueError):
    pass


def load_json_no_duplicates(path: pathlib.Path):
    def hook(pairs):
        obj = {}
        for k, v in pairs:
            if k in obj:
                raise DuplicateKeyError(f"duplicate JSON key {k!r} in {path}")
            obj[k] = v
        return obj

    raw = path.read_bytes()
    return json.loads(raw.decode("utf-8"), object_pairs_hook=hook), raw


def flatten(doc):
    """Return (entries, stats).  Entry: dict key/en/aux/source/status."""
    entries = []
    stats = Counter()

    def add(key, en, aux_pairs, source, status):
        aux = "\x1f".join(f"{k}={v}" for k, v in aux_pairs)
        entries.append(
            {"key": key, "en": en, "aux": aux, "source": source or "",
             "status": status}
        )

    def walk(node, path):
        if isinstance(node, dict) and "en" in node:
            aux = []
            for k, v in node.items():
                if k in ("ja", "en", "source", "status"):
                    continue
                if k == "note":
                    stats["note_fields_excluded"] += 1
                    continue
                if v is None:
                    continue  # e.g. jpeq_level: null means "absent"
                if isinstance(v, (dict, list)):
                    stats["non_scalar_aux_fields_excluded"] += 1
                    continue
                aux.append((k, str(v).replace("\x1f", " ")))
            status = node.get("status")
            if status is not None and status_code(status) == 8:
                aux.append(("status_text", str(status).replace("\x1f", " ")))
            elif isinstance(status, str) and status not in STATUS_CODES:
                aux.append(("status_text", status.replace("\x1f", " ")))
            en = node.get("en")
            if en is not None and not isinstance(en, str):
                en = str(en)
            add(path, en, aux, node.get("source"), status)
            return
        if isinstance(node, dict):
            if not node:
                stats["empty_sections"] += 1
            for k, v in node.items():
                if path == "" and k == "meta":
                    stats["meta_section_excluded"] += 1
                    continue
                walk(v, f"{path}/{k}" if path else str(k))
            return
        if isinstance(node, list):
            add(path, ",".join(str(x) for x in node),
                [("type", "list")], "", None)
            return
        # Plain scalar leaf (jpeq_dict string values).
        add(path, None if node is None else str(node), [], "", None)

    walk(doc, "")
    seen = {}
    for e in entries:
        if e["key"] in seen:
            raise DuplicateKeyError(f"duplicate flattened key {e['key']!r}")
        seen[e["key"]] = e
    return entries, stats


def compile_entries(entries, namespace: str, source_raw: bytes) -> bytes:
    entries = sorted(entries, key=lambda e: e["key"].encode("utf-8"))
    pool_strings = {""}
    for e in entries:
        pool_strings.add(e["key"])
        if e["en"] is not None:
            pool_strings.add(e["en"])
        pool_strings.add(e["aux"])
        pool_strings.add(e["source"])
    pool = bytearray(b"\x00")
    offsets = {"": 0}
    for s in sorted(pool_strings - {""}, key=lambda s: s.encode("utf-8")):
        offsets[s] = len(pool)
        pool += s.encode("utf-8")

    def ref(s):
        b = s.encode("utf-8")
        if len(b) > 0xFFFE:
            raise ValueError(f"string too long for u16 length: {len(b)} bytes")
        return offsets[s], len(b)

    records = bytearray()
    for e in entries:
        key_off, key_len = ref(e["key"])
        if e["en"] is None:
            en_off, en_len = 0, EN_NULL
        else:
            en_off, en_len = ref(e["en"])
        aux_off, aux_len = ref(e["aux"])
        src_off, src_len = ref(e["source"])
        flags = 0
        if e["en"] is None:
            flags |= FLAG_EN_NULL
        elif JP_RE.search(e["en"]):
            flags |= FLAG_EN_JAPANESE
        if RANGE_RE.match(e["key"].rsplit("/", 1)[-1]):
            flags |= FLAG_RANGE_KEY
        records += ENTRY.pack(
            key_off, en_off, aux_off, src_off,
            key_len, en_len, aux_len, src_len,
            status_code(e["status"]), flags, 0,
        )

    entries_offset = HEADER_SIZE
    pool_offset = entries_offset + len(records)
    pool_offset = (pool_offset + 3) & ~3
    total = pool_offset + len(pool)
    ns = namespace.encode("ascii")[:16].ljust(16, b"\x00")
    header = struct.pack(
        "<4sHHIIIIII", MAGIC, VERSION, HEADER_SIZE,
        len(entries), len(pool), entries_offset, pool_offset, total, 0,
    ) + hashlib.sha256(source_raw).digest()[:16] + ns
    assert len(header) == HEADER_SIZE
    blob = bytearray(header)
    blob += records
    blob += b"\x00" * (pool_offset - len(blob))
    blob += pool
    crc = zlib.crc32(bytes(blob)) & 0xFFFFFFFF
    struct.pack_into("<I", blob, 28, crc)
    return bytes(blob)


def verify_blob(blob: bytes, entries) -> None:
    """Independent re-read: CRC, bounds, sort order, full round trip."""
    magic, ver, hsize, count, pool_size, eoff, poff, total, crc = struct.unpack_from(
        "<4sHHIIIIII", blob, 0)
    assert magic == MAGIC and ver == VERSION and hsize == HEADER_SIZE
    assert total == len(blob), (total, len(blob))
    zeroed = bytearray(blob)
    struct.pack_into("<I", zeroed, 28, 0)
    assert zlib.crc32(bytes(zeroed)) & 0xFFFFFFFF == crc, "CRC mismatch"
    pool = blob[poff:poff + pool_size]
    assert poff + pool_size == total

    def s(off, ln):
        assert off + ln <= pool_size, (off, ln, pool_size)
        return pool[off:off + ln].decode("utf-8")

    expect = {e["key"]: e["en"] for e in entries}
    prev = None
    seen = 0
    for i in range(count):
        (ko, eo, ao, so, kl, el, al, sl, _st, _fl, _r) = ENTRY.unpack_from(
            blob, eoff + i * ENTRY.size)
        key = s(ko, kl)
        en = None if el == EN_NULL else s(eo, el)
        s(ao, al)
        s(so, sl)
        kb = key.encode("utf-8")
        assert prev is None or prev < kb, f"entries not sorted at {key!r}"
        prev = kb
        assert key in expect, f"unexpected key {key!r}"
        assert expect[key] == en, f"round-trip mismatch {key!r}"
        seen += 1
    assert seen == len(expect) == count


def compile_file(src: pathlib.Path, out: pathlib.Path, namespace: str) -> dict:
    doc, raw = load_json_no_duplicates(src)
    entries, stats = flatten(doc)
    blob = compile_entries(entries, namespace, raw)
    verify_blob(blob, entries)
    # Determinism: a second compile must be byte-identical.
    assert compile_entries(entries, namespace, raw) == blob
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(blob)
    status_counts = Counter(
        "untranslated" if e["en"] is None
        else "reserved" if status_code(e["status"]) == 1
        else str(e["status"]) if e["status"] else "normal/unspecified"
        for e in entries)
    return {
        "namespace": namespace,
        "source": str(src),
        "source_bytes": len(raw),
        "source_sha256": hashlib.sha256(raw).hexdigest(),
        "output": str(out),
        "output_bytes": len(blob),
        "output_sha256": hashlib.sha256(blob).hexdigest(),
        "entries": len(entries),
        "index_bytes": len(entries) * ENTRY.size,
        "pool_bytes": struct.unpack_from("<I", blob, 12)[0],
        "header_bytes": HEADER_SIZE,
        "untranslated_entries": sum(1 for e in entries if e["en"] is None),
        "en_with_japanese_entries": sum(
            1 for e in entries if e["en"] and JP_RE.search(e["en"])),
        "range_entries": sum(
            1 for e in entries if RANGE_RE.match(e["key"].rsplit("/", 1)[-1])),
        "entries_with_source": sum(1 for e in entries if e["source"]),
        "status_counts": dict(sorted(status_counts.items())),
        "flatten_stats": dict(sorted(stats.items())),
        "verified": "crc+sort+bounds+full round-trip+determinism",
    }


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("jobs", nargs="+",
                    help="namespace:source.json:output.bin (repeatable)")
    ap.add_argument("--manifest", type=pathlib.Path,
                    help="write a JSON manifest of sizes/counts here")
    args = ap.parse_args(argv)
    results = []
    for job in args.jobs:
        namespace, src, out = job.split(":", 2)
        info = compile_file(pathlib.Path(src), pathlib.Path(out), namespace)
        results.append(info)
        print(f"{namespace}: {info['entries']} entries, "
              f"{info['source_bytes']} B JSON -> {info['output_bytes']} B binary "
              f"(index {info['index_bytes']} B + pool {info['pool_bytes']} B + "
              f"header/pad {info['output_bytes'] - info['index_bytes'] - info['pool_bytes']} B), "
              f"untranslated {info['untranslated_entries']}, "
              f"range {info['range_entries']}, verified")
    if args.manifest:
        args.manifest.parent.mkdir(parents=True, exist_ok=True)
        args.manifest.write_text(
            json.dumps(results, ensure_ascii=False, indent=2) + "\n",
            encoding="utf-8")
        print(f"manifest: {args.manifest}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
