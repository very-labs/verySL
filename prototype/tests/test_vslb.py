"""Tests for the VSLB v0.7 reference encoder/decoder + HASH section.

Run: python3 -m unittest discover -s prototype/tests -v
"""

from __future__ import annotations

import os
import sys
import unittest
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

import vsl  # noqa: E402
import vslb  # noqa: E402
import vsldiff  # noqa: E402

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXAMPLES = os.path.join(os.path.dirname(HERE), "examples")


def parse(src: str):
    return vsl.parse_text(src, "<test>")


class VslbTests(unittest.TestCase):
    def test_header_and_model_hash(self):
        doc, d = parse("A = 1\n")
        self.assertFalse(d.errors(), d.items)
        b = vslb.encode(doc)
        self.assertTrue(b.startswith(b"VSLB"))
        self.assertTrue(vslb.is_vslb(b))
        mhash, eh, ch = vslb.decode_hashes(b)
        self.assertEqual(mhash, vsldiff.hash_document(doc))
        self.assertEqual(len(eh), 1)
        self.assertEqual(eh[0], vsldiff.hash_entry(doc.entries[0]))

    def test_roundtrip_all_examples(self):
        for path in sorted(Path(EXAMPLES).rglob("*.vsl")):
            with self.subTest(path=os.path.relpath(path, EXAMPLES)):
                with open(path, encoding="utf-8") as f:
                    src = f.read()
                doc, d = parse(src)
                self.assertFalse(d.errors(), d.items)
                data = vslb.encode(doc)
                decoded = vslb.decode(data)
                self.assertEqual(doc, decoded)
                self.assertEqual(vsl.print_document(doc), vsl.print_document(decoded))

    def test_invalid_model_cannot_bypass_member_rules(self):
        doc, _ = parse("A = 1\nB = 2\n")
        decoder = vslb.Decoder(vslb.encode(doc))
        _, _, _, off, _, _, _, _ = decoder.root
        decoder.chld[off + 1] = decoder.chld[off]
        with self.assertRaisesRegex(ValueError, "duplicate member"):
            decoder.document()
        doc.entries[1] = doc.entries[0]
        with self.assertRaisesRegex(ValueError, "duplicate member"):
            vslb.encode(doc)

    def test_deterministic_bytes(self):
        with open(os.path.join(EXAMPLES, "09-metadata.vsl"), encoding="utf-8") as f:
            src = f.read()
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        b1 = vslb.encode(doc)
        b2 = vslb.encode(vslb.decode(b1))
        self.assertEqual(b1, b2)

    def test_empty_document(self):
        doc, d = parse("")
        self.assertFalse(d.errors(), d.items)
        b = vslb.encode(doc)
        self.assertEqual(doc, vslb.decode(b))

    def test_scalars(self):
        src = ('A = 0\nB = -7\nC = 4294967296\nD = 3.5\nE = nan\nF = inf\n'
               'G = -inf\nH = "hi"\nI = 1e20\n')
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        out = vslb.decode(vslb.encode(doc))
        self.assertEqual(doc, out)

    def test_types(self):
        src = ("A : Map<String, Int> = M\n"
               "B : [Row{Name, Score}][3] = [ [\"Ada\", 1] ]\n"
               "C : (Int, Float) -> Bool = F\n")
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(doc, vslb.decode(vslb.encode(doc)))

    def test_unified_addressing_and_frame_mounts(self):
        src = (
            '#[Asset{ class = "BP" }]\n'
            'package /Game/BP\n'
            '#[Optional]\n'
            'using /std/meta\n'
            'A = ./local/X\n'
            'B = ../../Grand.Y\n'
            'C = .self\n'
            'D = ..outer\n'
            'E = #0\n'
        )
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(doc, vslb.decode(vslb.encode(doc)))

    def test_metadata_section(self):
        doc, d = parse('#[!A] A = 1\n!A = [!0, Foo]\n!0 = [Bar(2)]\n')
        self.assertFalse(d.errors(), d.items)
        for hashes in (False, True):
            data = vslb.encode(doc, hashes)
            self.assertIn(b"META", vslb.Decoder(data).sections)
            self.assertEqual(doc, vslb.decode(data))
            self.assertEqual(data, vslb.encode(vslb.decode(data), hashes))
        self.assertNotIn(b"META", vslb.Decoder(vslb.encode(vsl.Document())).sections)

    def test_decorators_and_inline_flow(self):
        src = (
            '#[Doc{ text = "HP", i18n = { lang = "zh" } }, Label("hp"), !theme]\n'
            'X : Int = 1\n'
            'Run() => [\n'
            '    #[Layout{ x = 1, y = 2 }]\n'
            '    Temp <- Add { A <- #[Layout{ x = 0, y = 0 }] Const { V = 1 } }\n'
            '    #[Layout{ x = 3, y = 2 }]\n'
            '    <- Temp\n'
            ']\n'
            '!theme = [ReadOnly]\n'
        )
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(doc, vslb.decode(vslb.encode(doc)))


if __name__ == "__main__":
    unittest.main()
