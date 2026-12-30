import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import tempfile


def check(editor, project, prefix):
    if not re.fullmatch(r"[A-Za-z][A-Za-z0-9_]{0,80}", prefix):
        raise ValueError("invalid stage prefix")
    root = project.parent / "Saved" / "VerySL" / "Animation"
    args = [editor, project, "-run=VerySLAnimationSource", "-EnablePlugins=MetaHumanCharacter,NetworkPredictionExtras,AnimatorKit",
            "-unattended", "-NullRHI", "-NoP4", "-nosplash", "-nosound", "-stdout", "-FullStdOutLogOutput"]

    def run(*options, expect=True):
        with tempfile.TemporaryFile() as stream:
            proc = subprocess.run([*args, *options], stdout=stream, stderr=subprocess.STDOUT, timeout=600)
            stream.seek(0)
            log = stream.read().decode("utf-8", errors="replace")
        if (proc.returncode == 0) != expect or (not expect and "Animation dependency validation failed" not in log):
            raise RuntimeError(f"{options}: {proc.returncode}\n{log[-5000:]}")
        for line in log.splitlines():
            if any(marker in line for marker in ("Display: Blend profile ", "Display: Reference pose ", "Display: LOD: ")):
                print(line, flush=True)

    def stage(label, path, options):
        name = prefix + label
        package = root / name / (path.rsplit("/", 1)[1] + ".uasset")
        if package.parent.exists():
            raise FileExistsError(package.parent)
        params = [f"-Stage={name}", *options]
        run(*params)
        digest = hashlib.sha256(package.read_bytes()).digest()
        run(*params, "-Verify")
        if label == "Head":
            run(*params, expect=False)
            run(*params[:-1], "-Weight=3", "-Verify", expect=False)
        if hashlib.sha256(package.read_bytes()).digest() != digest:
            raise RuntimeError("verification modified the staged package")
        return package.relative_to(root).as_posix()

    result = {}
    for label, path, profile, bones in (
        ("Head", "/MetaHumanCharacter/Face/Face_Archetype_Skeleton", "JawResponse", "FACIAL_C_Jaw+FACIAL_C_Chin"),
        ("Body", "/MetaHumanCharacter/Female/Medium/NormalWeight/Body/metahuman_base_skel", "FastFeet", "foot_l+foot_r"),
        ("Mannequin", "/NetworkPredictionExtras/Animation/Characters/UE4_Guy/Mesh/UE4_Mannequin_Skeleton", "FastFeet", "foot_l+foot_r"),
    ):
        asset = stage(label, path, [f"-Skeleton={path}", f"-Profile={profile}", f"-Bones={bones}", "-Weight=2"])
        result[path] = [path + "." + path.rsplit("/", 1)[1] + ":" + profile, asset]
    for label, mesh in (("Empty", "/AnimatorKit/Meshes/SKM_EmptyMesh"), ("Default", "/Engine/EditorMeshes/SkeletalMesh/DefaultSkeletalMesh"),
                        ("Physics", "/AnimatorKit/Meshes/SKM_PhysEmpty")):
        name = "AS_" + mesh.rsplit("/", 1)[1] + "_Reference"
        path = "/Game/Animation/" + name
        asset = stage(label, path, [f"-Mesh={mesh}", f"-Pose={path}"])
        result[mesh] = [path + "." + name, asset]
    settings = "-Settings=/MetaHumanCharacter/Face/Face_LODSettings_Low"
    sequence = "-Animation=/MetaHumanCharacter/Face/ARKit/AS_MetaHuman_ARKit_Mapping"
    run("-Mesh=/MetaHumanCharacter/Face/SKM_Face", settings, sequence)
    run("-Mesh=/AnimatorKit/Meshes/SKM_EmptyMesh", settings, sequence, expect=False)
    print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("editor", type=Path)
    parser.add_argument("project", type=Path)
    parser.add_argument("prefix")
    options = parser.parse_args()
    check(options.editor.resolve(strict=True), options.project.resolve(strict=True), options.prefix)
