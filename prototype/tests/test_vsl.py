"""Tests for the non-normative verySL v0.7 prototype.

Run: python3 -m unittest discover -s prototype/tests -v
"""

from __future__ import annotations

import os
import sys
import unittest
from pathlib import Path

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

import vsl  # noqa: E402

HERE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXAMPLES = os.path.join(os.path.dirname(HERE), "examples")


def parse(src: str) -> tuple[vsl.Document, vsl.Diags]:
    return vsl.parse_text(src, "<test>")


def codes(src: str) -> list[str]:
    _, d = parse(src)
    return [x.code for x in d.items if x.severity == "error"]


class ExampleTests(unittest.TestCase):
    def _all_example_paths(self) -> list[Path]:
        return sorted(Path(EXAMPLES).rglob("*.vsl"))

    def test_every_example_parses(self):
        paths = self._all_example_paths()
        self.assertGreaterEqual(len(paths), 19)
        for path in paths:
            with self.subTest(path=os.path.relpath(path, EXAMPLES)):
                with open(path, encoding="utf-8") as f:
                    src = f.read()
                doc, diags = parse(src)
                self.assertFalse(diags.errors(), f"{path}: {diags.errors()}")
                self.assertTrue(doc.entries or doc.metadata_decls, f"{path}: no entries or metadata")

    def test_fixed_point_and_model_equality(self):
        for path in self._all_example_paths():
            with self.subTest(path=os.path.relpath(path, EXAMPLES)):
                with open(path, encoding="utf-8") as f:
                    src = f.read()
                doc1, d1 = parse(src)
                self.assertFalse(d1.errors(), d1.items)
                out1 = vsl.print_document(doc1)
                doc2, d2 = parse(out1)
                self.assertFalse(d2.errors(), f"{path}:\n{out1}\n{d2.items}")
                self.assertEqual(doc1, doc2)
                self.assertEqual(out1, vsl.print_document(doc2))


class TokenizerTests(unittest.TestCase):
    def test_comments_and_semicolon(self):
        doc, d = parse("// leading\nA = 1; B = 2 // trailing\n")
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(len(doc.entries), 2)

    def test_newlines_separate_in_blocks_lists_parens(self):
        src = "A = [\n  1\n  2\n]\nB = {\n  x = 1\n  y = 2\n}\nC = F(\n  1\n  2\n)\n"
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(len(doc.entries), 3)

    def test_angle_suppresses_newline(self):
        doc, d = parse("A : Map<\n  String,\n  Int\n> = M\n")
        self.assertFalse(d.errors(), d.items)

    def test_backtick_identifier_and_escaped_tick(self):
        doc, d = parse("`B Z (Yaw)` = 1\n`a ``tick`` b` = 2\n")
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(doc.entries[0].head.parts[0].name, "B Z (Yaw)")
        self.assertTrue(doc.entries[0].head.parts[0].quoted)
        self.assertEqual(doc.entries[1].head.parts[0].name, "a `tick` b")

    def test_string_escapes(self):
        doc, d = parse(r'A = "a\\b\"c\n"')
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(doc.entries[0].tail.value.value, 'a\\b"c\n')

    def test_fenced_string_margin(self):
        doc, d = parse('A = """hlsl\n    x\n    y\n    """\n')
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(doc.entries[0].tail.value.value, "x\ny")

    def test_reserved_operator(self):
        self.assertIn("E0006", codes("A = 1 + 2"))

    def test_illegal_block_comment(self):
        self.assertIn("E0005", codes("/* nope */\nA = 1\n"))

    def test_triple_dot_is_rejected(self):
        self.assertIn("E0115", codes("A = ...Health\n"))


class AddressingTests(unittest.TestCase):
    def test_unified_addressing_prefixes(self):
        src = "\n".join([
            "a = /root/mod/Item/#2",
            "b = ./peer/Item",
            "c = ../Parent",
            "d = ../../GrandParent.Health",
            "e = .SelfMember",
            "f = ..OuterMember",
            "g = #0",
            "h = `A.B`.#1.child",
        ]) + "\n"
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        refs = [e.tail.value for e in doc.entries]
        self.assertEqual(refs[0].scope, "/")
        self.assertEqual(refs[0].parts[-1].ordinal, 2)
        self.assertEqual(refs[1].scope, "./")
        self.assertEqual(refs[2].scope, "../")
        self.assertEqual(refs[2].up_levels, 1)
        self.assertEqual(refs[3].scope, "../")
        self.assertEqual(refs[3].up_levels, 2)
        self.assertEqual(refs[4].scope, ".")
        self.assertEqual(refs[5].scope, "..")
        self.assertEqual(refs[6].parts[0].name, "")
        self.assertEqual(refs[6].parts[0].ordinal, 0)
        self.assertTrue(refs[7].parts[0].quoted)
        self.assertEqual(refs[7].parts[0].name, "A.B")
        self.assertEqual(refs[7].parts[1].ordinal, 1)
        self.assertEqual(refs[7].parts[2].name, "child")


class EntryAndDecoratorTests(unittest.TestCase):
    def test_node_entry_forms(self):
        src = "\n".join([
            "A : T",
            "B : T = 1",
            "C : T { x = 1 }",
            "D : T => [ <- 1 ]",
            "E = 1",
            "F <- 1",
            "G -> H",
            "I <-> J",
            "K { x = 1 }",
            "L(1, 2)",
            "M",
            "Run [ <- 1, -> H ]",
            "#[Deprecated]",
            "N",
        ]) + "\n"
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(len(doc.entries), 13)
        self.assertEqual(len(doc.entries[-1].mounts), 1)

    def test_prefix_decorators_and_refs(self):
        src = (
            '#[Doc{ text = "HP" }, !theme, Range{ min = 0 }, !layout]\n'
            'Health : Int = 100\n'
        )
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(len(doc.entries), 1)
        self.assertEqual(len(doc.entries[0].mounts), 4)

    def test_default_meta_bag_and_single_value_and_list(self):
        src = (
            '#[{ note = "plain" }\n'
            'Label("HP")\n'
            'Tags["core", "combat"]\n'
            'ReadOnly,]\n'
            'Health : Int = 100\n'
        )
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        ms = doc.entries[0].mounts
        self.assertEqual(len(ms), 4)
        self.assertIsNone(ms[0].path)
        self.assertEqual(ms[1].payload.value, "HP")
        self.assertEqual(ms[2].payload.role, "list")
        self.assertIsNone(ms[3].payload)

    def test_frame_decorators(self):
        src = (
            '#[Asset{ class = "Blueprint" }]\n'
            'package /Game/BP\n'
            '#[Optional]\n'
            'using /std/meta\n'
            'A : Int = 1\n'
        )
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(len(doc.package_mounts), 1)
        self.assertEqual(len(doc.using_mounts[0]), 1)

    def test_flow_anonymous_node_and_inline_call_meta(self):
        src = (
            'Compute(A: Int) => [\n'
            '    #[Layout{ x = 10, y = 20 }]\n'
            '    PrintString { InString = "hi" }\n'
            '    #[Layout{ x = 30, y = 20 }]\n'
            '    Temp <- Add { X <- A, Y <- #[Layout{ x = 25, y = 40 }] Clamp { V <- A } }\n'
            '    #[Layout{ x = 50, y = 20 }]\n'
            '    <- Temp\n'
            ']\n'
        )
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        body = doc.entries[0].tail.block
        self.assertEqual(len(body.entries), 3)
        self.assertEqual(len(body.entries[0].mounts), 1)
        self.assertEqual(len(body.entries[1].mounts), 1)
        self.assertEqual(len(body.entries[2].mounts), 1)
        # inline Clamp inside Add.Y carries its own mount
        add_obj = body.entries[1].tail.value.entry.tail.value
        clamp_ev = add_obj.entries[1].tail.value
        self.assertIsInstance(clamp_ev, vsl.EntryValue)
        self.assertEqual(len(clamp_ev.entry.mounts), 1)

    def test_empty_parens_vs_no_parens(self):
        doc, d = parse("A()\nB\n")
        self.assertFalse(d.errors(), d.items)
        self.assertIsNotNone(doc.entries[0].params)
        self.assertIsNone(doc.entries[1].params)

    def test_table_type_and_rows(self):
        doc, d = parse('Scores : [Row{Name, Score}][3] = [\n  ["Ada", 100]\n  ["Bob", 87]\n]\n')
        self.assertFalse(d.errors(), d.items)
        typ = doc.entries[0].tail.type
        self.assertIsInstance(typ, vsl.TSeq)
        self.assertEqual(typ.length, 3)
        self.assertIsInstance(typ.elem, vsl.TColumns)
        self.assertEqual(typ.elem.names, ["Name", "Score"])

    def test_top_level_comma_is_a_separator(self):
        doc, d = parse("A = 1, B = 2\n")
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(len(doc.entries), 2)

    def test_trailing_comma_accepted_in_list(self):
        doc, d = parse("A = [1, 2,]\n")
        self.assertFalse(d.errors(), d.items)
        self.assertEqual(len(doc.entries[0].tail.value.entries), 2)


class ErrorTests(unittest.TestCase):
    def test_mixed_object(self):
        self.assertIn("E0104", codes('A = { x = 1, 2 }\n'))
        self.assertFalse(codes('A = { x = 1, Foo }\n'))
        for src in ("<- 1", "#0 = 3", "A = {1, 2}", "A { <- 4 }"):
            self.assertIn("E0104", codes(src), src)
        for src in ("A = 1, A = 2", "X { A {}, A {} }", "X = {A, A}", "#[T{A=1,A=2}] Y"):
            self.assertIn("E0202", codes(src), src)

    def test_list_indices(self):
        self.assertIn("E0205", codes("package /a/#0"))
        self.assertIn("E0205", codes("using /a/#1"))
        for path in ("X#0", "X.#-1", "X.# 1", "X.#4294967295", "X.#0x1"):
            self.assertTrue(codes("A = " + path), path)
        self.assertFalse(codes("X : Item [ Item {}, 5, Item {} ]\nY = X.#2\nZ = `X#0`"))

    def test_type_arg_colon(self):
        self.assertIn("E0113", codes("A : Map<K:V>\n"))

    def test_arrow_needs_target_or_block(self):
        self.assertIn("E0116", codes("A ->\n"))

    def test_meta_inside_meta_is_rejected(self):
        self.assertIn("E0130", codes('#[Doc{ #[I18n{ lang = "zh" }] text = "HP" }]\nX : Int = 1\n'))
        self.assertIn("E0130", codes('#[Doc{ text = "HP" #[!other] }]\nX : Int = 1\n'))

    def test_ref_with_payload_rejected(self):
        self.assertIn("E0131", codes('#[!theme{ color = "red" }]\nX : Int = 1\n'))
        self.assertIn("E0131", codes('#[!theme = { color = "red" }] X : Int = 1\n'))

    def test_old_equals_mount_syntax_rejected(self):
        self.assertIn("E0132", codes('@Doc = { text = "HP" }\nX : Int = 1\n'))

    def test_dangling_decorator_and_scalar_host_rejected(self):
        self.assertIn("E0133", codes('#[Doc{ text = "orphan" }]\n'))
        self.assertIn("E0133", codes('#[Doc{ text = "scalar" }]\n1\n'))

    def test_trailing_category_rejected(self):
        self.assertIn("E0135", codes('Panel { x = 1 } #[Doc{ text = "no" }]\n'))

    def test_trailing_comma_after_decorator_rejected(self):
        self.assertIn("E0136", codes('#[Doc{ text = "x" }],\nX : Int = 1\n'))
        self.assertEqual([], codes('X : Int = 1 #[!theme],\n'))

    def test_trailing_ref_only_mount(self):
        doc, diags = parse('#[A] X : Int = 1 #[!theme] #[!0]\n!theme = [B]\n!0 = [C]\n')
        self.assertEqual([], [d.code for d in diags.items if d.severity == "error"])
        self.assertEqual(3, len(doc.entries[0].mounts))
        self.assertFalse(doc.entries[0].mounts[0].ref)
        self.assertTrue(doc.entries[0].mounts[1].ref)
        self.assertTrue(doc.entries[0].mounts[2].ref)
        self.assertIn("E0135", codes('X : Int = 1 #[!theme, ReadOnly]\n!theme = [B]\n'))
        self.assertIn("E0133", codes('1 #[!theme]\n!theme = [B]\n'))
        self.assertIn("E0135", codes('Items = [ 1 #[!theme] ]\n!theme = [B]\n'))
        self.assertEqual([], codes('package /demo #[!0]\n!0 = [B]\n'))
        self.assertIn("E0135", codes('package /demo #[ReadOnly]\n'))
        self.assertIn("E0132", codes('package /demo #[!0\nX = 1\n'))

    def test_headless_typed(self):
        self.assertIn("E0120", codes(": T\n"))

    def test_headless_params(self):
        self.assertIn("E0121", codes("(A)\n"))

    def test_head_then_bare_value(self):
        self.assertIn("E0122", codes("F 1\n"))

    def test_empty_backtick(self):
        self.assertIn("E0107", codes("`` = 1\n"))

    def test_same_line_without_separator(self):
        self.assertIn("E0102", codes("A = 1 B = 2\n"))

    def test_stray_closing_token_terminates(self):
        self.assertIn("E0102", codes("}\nA = 1\n"))

    def test_second_tail_connective(self):
        self.assertIn("E0110", codes("A = 1 => { }\n"))

    def test_body_list_is_supported(self):
        self.assertFalse(codes("A => [1]\n"))


class PrinterTests(unittest.TestCase):
    def roundtrip(self, src):
        doc, d = parse(src)
        self.assertFalse(d.errors(), d.items)
        out = vsl.print_document(doc)
        doc2, d2 = parse(out)
        self.assertFalse(d2.errors(), f"reparse failed:\n{out}\n{d2.items}")
        self.assertEqual(doc, doc2)
        self.assertEqual(out, vsl.print_document(doc2))
        return out

    def test_quote_choice(self):
        self.assertEqual(vsl.print_string('He said "hi"'), "'He said \"hi\"'")
        self.assertEqual(vsl.print_string("plain"), '"plain"')
        self.assertEqual(vsl.print_string("a'b"), '"a\'b"')

    def test_number_canonical(self):
        self.assertEqual(vsl.print_scalar(vsl.Scalar("int", 255)), "255")
        self.assertEqual(vsl.print_scalar(vsl.Scalar("float", 1.0)), "1.0")
        self.assertEqual(vsl.print_scalar(vsl.Scalar("float", 0.0)), "0.0")
        self.assertEqual(vsl.print_scalar(vsl.Scalar("nan")), "nan")

    def test_fence_roundtrip(self):
        out = self.roundtrip('A = """\n    x\n    y\n    """\n')
        self.assertIn('"""', out)
        self.assertIn("x", out)

    def test_table_prints_multiline(self):
        out = self.roundtrip('A : [Row{X, Y}][2] = [\n  [1, 2]\n  [3, 4]\n]\n')
        self.assertIn("[\n", out)
        self.assertIn("    [1, 2]", out)

    def test_inline_spacing(self):
        out = self.roundtrip("A = F(1, 2)\nB = F[1, 2]\nC = F { x = 1 }\nD = [1, 2]\nE = { x = 1 }\n")
        self.assertIn("F(1, 2)", out)
        self.assertIn("F[1, 2]", out)
        self.assertIn("F { x = 1 }", out)
        self.assertIn("[1, 2]", out)
        self.assertIn("{ x = 1 }", out)

    def test_decorator_normalization(self):
        out = self.roundtrip('#[!theme], #[Doc{ text = "HP" }, !layout]\nHealth : Int = 100\n')
        self.assertEqual(out, '#[!theme, Doc{ text = "HP" }, !layout]\nHealth : Int = 100\n')

    def test_shared_metadata(self):
        self.roundtrip('#[Tag({ x = 1 }), Other{ y = 2 }, !/base/Editor] X = 42\n')
        out = self.roundtrip('#[!A, End] A = 1\n!A = [First, !0, !0]\n!0 = [Shared]\n')
        doc, _ = parse(out)
        self.assertEqual(len(doc.entries), 1)
        self.assertEqual(len(doc.metadata_decls), 2)
        expanded = doc.expanded_mounts(doc.entries[0].mounts)
        self.assertEqual([vsl.print_ref(m.path) for m in expanded], ["First", "Shared", "Shared", "End"])
        self.assertEqual(self.roundtrip('#[!0] A = 1\n!0 = [ReadOnly]\n'), '#[!0]\nA = 1\n\n!0 = [ReadOnly]\n')

    def test_invalid_metadata(self):
        for bad in ('@Doc', '@Doc(1)', '@Doc{}', '@Doc[1]', '@{}', '#[]', '#[A B]', '#[A,,B]',
                    '#[!0(1)]', '#[#[A]]', '#[!01]', '#[!0xA]', '#[!A.B]', '#[!-1]', '@[A]', '@!A', '#!A'):
            self.assertTrue(codes(bad + ' A = 1\n'), bad)
        for decls in ('', '!A = [!B]\n!B = [!A]', '!A = [X]\n!A = [Y]'):
            doc, _ = parse('#[!A] A = 1\n' + decls)
            with self.assertRaises(ValueError):
                doc.expanded_mounts(doc.entries[0].mounts)

    def test_unified_addressing_roundtrip(self):
        out = self.roundtrip("A = /a/b\nB = ./c\nC = ../../d.e\nD = .self\nE = ..outer\nF = #0\n")
        self.assertIn("../../d.e", out)
        self.assertIn("./c", out)
        self.assertIn("..outer", out)
        self.assertIn("#0", out)

    def test_headless_arrows(self):
        out = self.roundtrip("Flow [\n<- 1\n-> Done\n<-> Peer\n]\n")
        self.assertIn("<- 1", out)
        self.assertIn("-> Done", out)
        self.assertIn("<-> Peer", out)

    def test_canonical_headers_with_frame_mounts(self):
        out = self.roundtrip('#[Asset{ class = "BP" }]\npackage /a\nusing /b\nA : T = 1\n')
        self.assertTrue(out.startswith('#[Asset{ class = "BP" }]\npackage /a\nusing /b\n\n'))


if __name__ == "__main__":
    unittest.main()
