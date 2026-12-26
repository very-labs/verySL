"""Cross-implementation grammar parity check between C++ `vsl` CLI and `prototype/vsl.py`."""

import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "prototype"))
import vsl as proto  # noqa: E402

VALID_CASES = [
    ("basic_config", "package /p\nA { X : Int = 1 }\n"),
    ("inheritance", "package /p\nBase { P : Int = 1 }\nSub : Base { P = 2 }\n"),
    ("scopes", "package /p\nA { X = 1\n  B { Y = ..X }\n}\n"),
    ("relations", "package /p\nA { In <- B\n  Out -> C\n  Bi <-> D\n}\n"),
    ("body_named", "package /p\nRun => { Start { Then -> End }\n  End {}\n}\n"),
    ("body_seq", "package /p\nRun => [ Print { Text = 1 }, Print { Text = 2 }, <- Run.#0 ]\n"),
    ("metadata", "package /p\n#[!M]\nItem { #[Range{ min = 1, max = 5 }] N : Int = 2 }\n!M = [Tag]\n"),
    ("data_ref", "package /p\nAsset { Raw = @#0\n  Icon = @a/b.png(size = 4)#sha256:abcd\n}\n"),
    ("eval_ref", "package /p\nA { X = 1\n  Y = ${X}\n}\n"),
    ("generics", "package /p\nBox<T> { Items : [T] = [] }\n"),
    ("nested_containers", "package /p\nA { M = { X = [1, 2, 3], Y = { Z = \"ok\" } } }\n"),
    ("comments", "package /p\n// top comment\nA { X = 1 // trailing\n}\n"),
    ("trailing_comma", "package /p\nA { X = 1, Y = 2, }\n"),
    ("quoted_key", "package /p\nA { `k-1` = 42 }\n"),
    ("using_decl", "package /p\nusing /other/lib\nA { X = 1 }\n"),
    ("arrow_block", "package /p\nA -> B { P = 1 }\n"),
    ("unicode_escape", "package /p\nS = \"hi\\n\\u0041\"\n"),
    ("entry_value_meta", "package /p\nA { B <- #[Tag] Clamp { V = 1 } }\n"),
]

INVALID_CASES = [
    ("second_tail", "package /p\nA = 1 => {}\n"),
    ("headless_typed", "package /p\n: Int\n"),
    ("headless_params", "package /p\n(1)\n"),
    ("arrow_empty", "package /p\nA ->\n"),
    ("meta_on_scalar", "package /p\nL = [#[Tag] 1]\n"),
    ("unclosed_brace", "package /p\nA { X = 1\n"),
    ("unclosed_bracket", "package /p\nL = [1, 2\n"),
    ("duplicate_key", "package /p\nA { X = 1\n  X = 2\n}\n"),
    ("double_equals_tail", "package /p\nA == 1\n"),
    ("empty_eval_ref", "package /p\nA = ${}\n"),
]


def cpp_ok(cli: Path, src: str) -> bool:
    with tempfile.NamedTemporaryFile("w", suffix=".vsl", delete=False, encoding="utf-8") as f:
        f.write(src)
        path = Path(f.name)
    try:
        r = subprocess.run([str(cli), "check", str(path)], capture_output=True, text=True)
        return r.returncode == 0
    finally:
        path.unlink(missing_ok=True)


def py_ok(src: str) -> bool:
    _, diags = proto.parse_text(src, "<parity>")
    return not diags.errors()


def main() -> int:
    cli = Path(sys.argv[1])
    failures = []
    for name, src in VALID_CASES:
        c, p = cpp_ok(cli, src), py_ok(src)
        if not (c and p):
            failures.append(f"VALID {name}: cpp={c} py={p}")
    for name, src in INVALID_CASES:
        c, p = cpp_ok(cli, src), py_ok(src)
        if c or p:
            failures.append(f"INVALID {name}: cpp={c} py={p}")
    if failures:
        print("\n".join(failures), file=sys.stderr)
        return 1
    print(f"grammar parity ok: {len(VALID_CASES)} valid, {len(INVALID_CASES)} invalid")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
