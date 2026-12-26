"""Integration tests for kernel CLI commands: refs, schema, check --no-dangling-refs."""

import json
import subprocess
import sys
import tempfile
from pathlib import Path


def run_cli(cli: Path, *args: str) -> subprocess.CompletedProcess[str]:
    return subprocess.run([str(cli), *args], capture_output=True, text=True)


def main() -> int:
    cli = Path(sys.argv[1])
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)

        graph = d / "graph.vsl"
        graph.write_text(
            "package /demo/graph\n"
            "#[Core]\n"
            "A -> B\n"
            "#[Core]\n"
            "B -> C\n"
            "C {}\n",
            encoding="utf-8",
        )
        r = run_cli(cli, "refs", "--meta", "Core", str(graph))
        assert r.returncode == 0, r.stderr
        assert "A" in r.stdout and "B" in r.stdout and "C" not in r.stdout, r.stdout

        r = run_cli(cli, "refs", "--path", "A", "--closure", str(graph))
        assert r.returncode == 0, r.stderr
        assert "B" in r.stdout and "C" in r.stdout, r.stdout

        r = run_cli(cli, "refs", "--path", "C", "--reverse", "--closure", str(graph))
        assert r.returncode == 0, r.stderr
        assert "A" in r.stdout and "B" in r.stdout, r.stdout

        r = run_cli(cli, "refs", "--cycles", str(graph))
        assert r.returncode == 0, r.stderr

        cycle = d / "cycle.vsl"
        cycle.write_text("package /demo/cycle\nA -> B\nB -> A\n", encoding="utf-8")
        r = run_cli(cli, "refs", "--cycles", str(cycle))
        assert r.returncode == 1 and "A" in r.stdout and "B" in r.stdout, r.stdout

        dangling = d / "dangling.vsl"
        dangling.write_text("package /demo/dangling\nA { Link <- Missing }\n", encoding="utf-8")
        r = run_cli(cli, "check", "--no-dangling-refs", str(dangling))
        assert r.returncode == 1 and "no_dangling_ref" in r.stderr, r.stderr

        r = run_cli(cli, "check", "--no-dangling-refs", str(graph))
        assert r.returncode == 0, r.stderr

        schema_file = d / "schema.vsl"
        schema_file.write_text(
            "package /demo/schema\n"
            "Queue {\n"
            "  #[Range{ min = 1, max = 64 }]\n"
            "  Size : Int = 8\n"
            "}\n",
            encoding="utf-8",
        )
        out_json = d / "schema.json"
        r = run_cli(cli, "schema", "--title", "Demo", "--out", str(out_json), str(schema_file))
        assert r.returncode == 0, r.stderr
        data = json.loads(out_json.read_text(encoding="utf-8"))
        assert data["title"] == "Demo", data
        assert "Queue" in data["$defs"], data

    print("cli kernel tests ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
