"""Tests for L0 Merkle Structural Hash & Identity-Aligned Diff/Patch.

Run: python3 -m unittest discover -s prototype/tests -v
"""

from __future__ import annotations

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

import vsl  # noqa: E402
import vsldiff  # noqa: E402


def parse(src: str) -> vsl.Document:
    doc, d = vsl.parse_text(src, "<test>")
    assert not d.errors(), d.items
    return doc


class MerkleAndDiffTests(unittest.TestCase):
    def test_hash_ignores_whitespace_and_comments(self):
        a = parse("package /demo\n// comment\nA : Int = 1\nB : Int = 2\n")
        b = parse("package /demo\nA:Int=1; B:Int=2\n")
        self.assertEqual(vsldiff.hash_document(a), vsldiff.hash_document(b))

    def test_identical_docs_produce_empty_patch(self):
        a = parse("Panel : Widget { Title : Text = \"Hi\", Size = [10, 20] }\n")
        b = parse("Panel : Widget {\n    Title : Text = \"Hi\"\n    Size = [10, 20]\n}\n")
        patch = vsldiff.diff_documents(a, b)
        self.assertEqual(patch.ops, [])
        self.assertGreaterEqual(patch.stats.skipped_subtrees, 1)

    def test_insert_at_head_does_not_invalidate_later_entries(self):
        """Pre-order ID shift would invalidate every entry; identity diff skips unchanged ones."""
        old = parse(
            "PanelA : Widget { X = 1, Y = 2 }\n"
            "PanelB : Widget { X = 3, Y = 4 }\n"
            "PanelC : Widget { X = 5, Y = 6 }\n"
        )
        new = parse(
            "Header : Text = \"New\"\n"
            "PanelA : Widget { X = 1, Y = 2 }\n"
            "PanelB : Widget { X = 3, Y = 4 }\n"
            "PanelC : Widget { X = 5, Y = 6 }\n"
        )
        patch = vsldiff.diff_documents(old, new)
        self.assertEqual(len(patch.ops), 1)
        self.assertEqual(patch.ops[0].op, "insert_entry")
        self.assertEqual(patch.ops[0].key, "Header")
        # All 3 unchanged panels pruned in O(1) via Merkle hash
        self.assertEqual(patch.stats.skipped_subtrees, 3)
        self.assertEqual(vsldiff.apply_patch(old, patch), new)

    def test_nested_field_update_recurses_into_container(self):
        old = parse(
            "Panel : Widget {\n"
            "    Title : Text = \"Old\"\n"
            "    Footer : Text = \"Same\"\n"
            "}\n"
        )
        new = parse(
            "Panel : Widget {\n"
            "    Title : Text = \"New\"\n"
            "    Footer : Text = \"Same\"\n"
            "}\n"
        )
        patch = vsldiff.diff_documents(old, new)
        self.assertEqual(len(patch.ops), 1)
        self.assertEqual(patch.ops[0].op, "set_tail")
        self.assertEqual(patch.ops[0].path, "/Panel")
        self.assertEqual(patch.ops[0].key, "Title")
        self.assertGreaterEqual(patch.stats.skipped_subtrees, 1)
        self.assertEqual(vsldiff.apply_patch(old, patch), new)

    def test_decorator_only_change_emits_set_mounts(self):
        old = parse('#[Layout{ x = 10, y = 20 }]\nPrintString { InString = "Hi" }\n')
        new = parse('#[Layout{ x = 99, y = 20 }]\nPrintString { InString = "Hi" }\n')
        patch = vsldiff.diff_documents(old, new)
        self.assertEqual(len(patch.ops), 1)
        self.assertEqual(patch.ops[0].op, "set_mounts")
        self.assertEqual(vsldiff.apply_patch(old, patch), new)

    def test_metadata_diff_does_not_touch_objects(self):
        old = parse('#[!0] X = 1\n!0 = [A]\n')
        new = parse('#[!0] X = 1\n!0 = [!X, A]\n!X = [B]\n')
        patch = vsldiff.diff_documents(old, new)
        self.assertNotEqual(patch.base_hash, patch.target_hash)
        self.assertEqual([op.op for op in patch.ops], ["set_metadata"])
        self.assertEqual(vsldiff.apply_patch(old, patch), new)

    def test_delete_reorder_and_frame_change_roundtrip(self):
        old = parse(
            "package /demo/a\n"
            "using /std/a\n"
            "A : Int = 1\n"
            "B : Int = 2\n"
            "C : Int = 3\n"
        )
        new = parse(
            '#[Asset{ class = "BP" }]\n'
            "package /demo/b\n"
            "using /std/b\n"
            "C : Int = 3\n"
            "A : Int = 1\n"
            "D : Int = 4\n"
        )
        patch = vsldiff.diff_documents(old, new)
        self.assertEqual(vsldiff.apply_patch(old, patch), new)

    def test_base_hash_mismatch_rejected(self):
        a = parse("A = 1\n")
        b = parse("A = 2\n")
        c = parse("A = 3\n")
        patch = vsldiff.diff_documents(a, b)
        with self.assertRaises(ValueError):
            vsldiff.apply_patch(c, patch)

    def test_list_segments_count_every_element(self):
        old = parse('Run => [Print {}, 1, Print { `X/Y` = 0 }]')
        new = parse('Run => [Print {}, 1, Print { `X/Y` = 2 }]')
        patch = vsldiff.diff_documents(old, new)
        self.assertEqual([o.path for o in patch.ops], ["/Run/#2"])
        self.assertEqual(vsldiff.apply_patch(old, patch), new)

    def test_list_front_insert_and_remove(self):
        old = parse('`A/B` = [1, 2, 3]')
        new = parse('`A/B` = [Print {}, 1, 2, 3]')
        for before, after in ((old, new), (new, old)):
            patch = vsldiff.diff_documents(before, after)
            self.assertEqual(len(patch.ops), 1)
            self.assertEqual(patch.ops[0].key, "#0")
            self.assertEqual(vsldiff.apply_patch(before, patch), after)


if __name__ == "__main__":
    unittest.main()
