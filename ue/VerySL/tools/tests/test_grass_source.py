import argparse
import hashlib
from pathlib import Path
import re
import subprocess
import tempfile


def check(editor, project, stage):
    if not re.fullmatch(r"[A-Za-z][A-Za-z0-9_]{0,80}", stage):
        raise ValueError("invalid stage")
    folder = project.parent / "Saved" / "VerySL" / "Grass" / stage
    if folder.exists():
        raise FileExistsError(folder)
    package = folder / "GT_Seedlings.uasset"
    args = [editor, project, "-run=VerySLGrassSource", "-EnablePlugins=PCGBiomeSample", "-unattended", "-NullRHI",
            "-NoP4", "-nosplash", "-nosound", "-stdout", "-FullStdOutLogOutput", f"-Stage={stage}", "-Grass=/Game/Landscape/GT_Seedlings"]

    def run(verify=False, mesh="PCG_Seedling_01", density=60, expect=True):
        cmd = [*args, f"-Mesh=/PCGBiomeSample/Meshes/{mesh}", f"-Density={density}"]
        if verify:
            cmd.append("-Verify")
        with tempfile.TemporaryFile() as stream:
            result = subprocess.run(cmd, stdout=stream, stderr=subprocess.STDOUT, timeout=600)
            stream.seek(0)
            log = stream.read().decode("utf-8", errors="replace")
        if (result.returncode == 0) != expect or (not expect and "Grass dependency validation failed" not in log):
            raise RuntimeError(f"{mesh}, {density}, {verify}: {result.returncode}\n{log[-5000:]}")
        for line in log.splitlines():
            if "Display: Landscape grass " in line:
                print(line, flush=True)

    run(density=0, expect=False)
    run()
    digest = hashlib.sha256(package.read_bytes()).digest()
    run(verify=True)
    run(expect=False)
    run(verify=True, mesh="PCG_Seedling_02", expect=False)
    run(verify=True, density=30, expect=False)
    if hashlib.sha256(package.read_bytes()).digest() != digest:
        raise RuntimeError("verification modified the staged package")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("editor", type=Path)
    parser.add_argument("project", type=Path)
    parser.add_argument("stage")
    options = parser.parse_args()
    check(options.editor.resolve(strict=True), options.project.resolve(strict=True), options.stage)
