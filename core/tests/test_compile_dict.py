#!/usr/bin/env python3
"""Compiler tests: untranslated/reserved/range representability,
duplicate-key rejection, determinism, note/meta exclusion."""

import json
import pathlib
import sys
import tempfile
import unittest

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent.parent / "tools"))
import compile_dict as cd  # noqa: E402


class CompileDictTest(unittest.TestCase):
    def compile_doc(self, doc, namespace="test"):
        with tempfile.TemporaryDirectory() as td:
            src = pathlib.Path(td) / "in.json"
            out = pathlib.Path(td) / "out.bin"
            src.write_text(json.dumps(doc, ensure_ascii=False),
                           encoding="utf-8")
            info = cd.compile_file(src, out, namespace)
            return info, out.read_bytes()

    def test_untranslated_reserved_range_kept(self):
        doc = {
            "sec": {
                "1": {"ja": "a", "en": "One", "source": "spec Table 1"},
                "2": {"ja": "b", "en": None},
                "3-9": {"ja": "c", "en": "Reserved", "status": "reserved"},
            }
        }
        info, blob = self.compile_doc(doc)
        self.assertEqual(info["entries"], 3)
        self.assertEqual(info["untranslated_entries"], 1)
        self.assertEqual(info["range_entries"], 1)
        self.assertEqual(info["status_counts"].get("reserved"), 1)
        self.assertEqual(info["entries_with_source"], 1)

    def test_duplicate_json_key_rejected(self):
        with tempfile.TemporaryDirectory() as td:
            src = pathlib.Path(td) / "dup.json"
            src.write_text('{"river": {"a": "1", "a": "2"}}',
                           encoding="utf-8")
            with self.assertRaises(cd.DuplicateKeyError):
                cd.compile_file(src, pathlib.Path(td) / "o.bin", "test")

    def test_note_and_meta_excluded_ja_not_stored(self):
        doc = {
            "meta": {"version": "9"},
            "sec": {"1": {"ja": "日本語名", "en": "Name",
                          "note": "host-side annotation"}},
        }
        info, blob = self.compile_doc(doc)
        self.assertEqual(info["entries"], 1)
        self.assertEqual(info["flatten_stats"]["note_fields_excluded"], 1)
        self.assertEqual(info["flatten_stats"]["meta_section_excluded"], 1)
        self.assertNotIn("日本語名".encode(), blob)
        self.assertNotIn(b"host-side annotation", blob)

    def test_japanese_in_en_flagged_not_dropped(self):
        doc = {"sec": {"1": {"ja": "x", "en": "混入"}}}
        info, _ = self.compile_doc(doc)
        self.assertEqual(info["entries"], 1)
        self.assertEqual(info["en_with_japanese_entries"], 1)

    def test_deterministic(self):
        doc = {"b": {"2": "two", "1": "one"}, "a": {"x": {"en": "X"}}}
        _, blob1 = self.compile_doc(doc)
        _, blob2 = self.compile_doc(doc)
        self.assertEqual(blob1, blob2)


if __name__ == "__main__":
    unittest.main()
