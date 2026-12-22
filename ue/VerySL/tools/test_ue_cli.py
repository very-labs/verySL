import subprocess
import sys
import tempfile
from pathlib import Path


def run_cli(cli: str, *args: str) -> subprocess.CompletedProcess:
    return subprocess.run([cli, *args], capture_output=True, text=True)


def check(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: test_ue_cli.py <vsl-ue>", file=sys.stderr)
        return 2
    cli = sys.argv[1]
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        r = run_cli(cli, "deps", "/Game/A", "--mount", f"/Game={root}", "--is-a", "/Script/Test.A", "--is-a", "/Script/Test.B")
        check(r.returncode != 0 and "duplicate --is-a" in r.stderr, f"expected duplicate --is-a error: {r.stderr}")

        r = run_cli(cli, "deps", "/Game/A", "--mount", f"/Game={root}", "--fork-bootstrap", str(root / "fork.vsl"))
        check(r.returncode != 0 and "bootstrap overrides require --bootstrap" in r.stderr, f"expected bootstrap error: {r.stderr}")

        r = run_cli(cli, "bp", "uses", "/Game/A", "--mount", f"={root}")
        check(r.returncode != 0 and "expected /Root=Content" in r.stderr, f"expected empty mount root error: {r.stderr}")

        r = run_cli(cli, "bp", "impact", "/Game/A", "1", "--mount", f"/Game={root}", "--entry", "bad_pkg", "1")
        check(r.returncode != 0 and "expected package path for --entry" in r.stderr, f"expected entry error: {r.stderr}")

        r = run_cli(cli, "bp", "uses", "/Game/A", "--mount", f"/Game={root}", "--fork-bootstrap", str(root / "fork.vsl"))
        check(r.returncode != 0 and "bootstrap overrides require --bootstrap" in r.stderr, f"expected bp bootstrap error: {r.stderr}")

        r = run_cli(cli, "scan", str(root), "--limit")
        check(r.returncode == 2 and "missing value for --limit" in r.stderr, f"expected missing value error: {r.stderr}")

    print("UE CLI checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
