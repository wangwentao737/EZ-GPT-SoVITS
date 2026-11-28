"""Run offline acceptance and normal synthesis from the same unregistered build."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import uuid


ROOT = Path(__file__).resolve().parents[1]
SCRATCH = ROOT / ".test"
FILE_TYPES = {".bin", ".ckpt", ".dll", ".exe", ".lib", ".onnx", ".pth", ".pt", ".pyd", ".safetensors"}


def digest(path):
    with path.open("rb") as source:
        return hashlib.file_digest(source, "sha256").hexdigest()


def write_json(path, value):
    path.write_text(json.dumps(value, ensure_ascii=False), encoding="utf-8")


def clone_engine(source, destination):
    def ignore(directory, entries):
        if Path(directory) == source:
            return [name for name in entries if name.startswith(("GPT_weights", "SoVITS_weights"))
                    or name in {"logs", "TEMP", "__pycache__"}]
        return [name for name in entries if name == "__pycache__"]

    def copy_file(source_file, target):
        if Path(source_file).suffix.lower() in FILE_TYPES:
            try:
                os.link(source_file, target)
                return
            except OSError:
                pass
        shutil.copy2(source_file, target)

    shutil.copytree(source, destination, ignore=ignore, copy_function=copy_file)
    with (destination / "webui.py").open("ab") as script:
        script.write(b"\n# Isolated unregistered build for the EZ local acceptance test.\n")


def request_for(fixture, workspace, language):
    workspace.mkdir(parents=True, exist_ok=True)
    request = {**fixture, "language": language, "voice_id": str(uuid.uuid4())}
    for field in ("gpt", "sovits", "reference"):
        source = Path(request[field]).resolve(strict=True)
        assert source.is_relative_to(SCRATCH), source
        target = workspace / (field + source.suffix)
        if not target.exists():
            try:
                os.link(source, target)
            except OSError:
                shutil.copyfile(source, target)
        request[field] = target.as_posix()
    return request


def invoke(executable, arguments, expected=0):
    completed = subprocess.run(
        [str(executable), *map(str, arguments)], capture_output=True, encoding="utf-8", errors="replace",
        timeout=150, creationflags=subprocess.CREATE_NO_WINDOW,
        env={**os.environ, "QT_QPA_PLATFORM": "windows", "GRADIO_ANALYTICS_ENABLED": "False",
             "HTTP_PROXY": "http://127.0.0.1:1", "HTTPS_PROXY": "http://127.0.0.1:1",
             "NO_PROXY": "127.0.0.1,localhost", "BROWSER": r"C:\Windows\System32\cmd.exe /d /c rem %s"},
    )
    assert completed.returncode == expected, (completed.returncode, completed.stdout, completed.stderr)
    return completed.stdout.strip()


def verify_jobs(workspace):
    with sqlite3.connect(workspace / "library.sqlite") as database:
        return [(state, json.loads(result)) for state, result in
                database.execute("SELECT state,result FROM jobs ORDER BY rowid")]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--checks", type=Path, required=True)
    parser.add_argument("--engine", type=Path, default=SCRATCH / "engine-20261006")
    parser.add_argument("--fixture", type=Path, default=SCRATCH / "synthesis/fixtures/synthesis.json")
    args = parser.parse_args()
    app, checks, source, fixture_path = (path.resolve(strict=True) for path in
                                         (args.app, args.checks, args.engine, args.fixture))
    assert source.is_relative_to(SCRATCH) and fixture_path.is_relative_to(SCRATCH)
    fixture = json.loads(fixture_path.read_text(encoding="utf-8-sig"))
    assert fixture["family"] == "v5turbo"
    work = SCRATCH / f"loc-{uuid.uuid4().hex[:10]}"
    work.mkdir()
    engine = work / "engine"
    clone_engine(source, engine)
    launcher = (engine / "go-webui.bat").as_posix()
    print("Unregistered fixture and evidence directory:", work, flush=True)

    registry = json.loads((ROOT / "compat/registry-v1.json").read_bytes())
    package = next(package for package in registry["packages"] if package["id"] == "20261006")
    package["id"] = "local-acceptance-real"
    package["scripts"] = {name: digest(engine / name) for name in package["scripts"]}
    package["capabilities"] = [row for row in package["capabilities"] if row["operation"] == "start"
                               or (row["operation"] == "synthesize" and row.get("family") == "v5turbo")]
    assert len(package["capabilities"]) == 2
    for row in package["capabilities"]:
        if "scripts" in row:
            row["scripts"] = {name: digest(engine / name) for name in row["scripts"]}
    registry["packages"] = [package]
    test = work / "registry-local-test.json"
    write_json(test, {"format": "ez-compatibility-test-v1", "engine_directory": engine.as_posix(), "registry": registry})

    normal = work / "normal"
    request_path = work / "request.json"
    queue = ["--probe-queue", "--probe-job", request_path]
    normal_args = ["--data-root", normal, "--probe-engine", launcher, *queue]
    write_json(request_path, request_for(fixture, normal, "中文"))
    invoke(app, normal_args, expected=3)
    assert verify_jobs(normal)[0][0] == "failed"
    assert not (normal / "compat-local-v1.json").exists()

    isolated = work / "test-workspace"
    write_json(request_path, request_for(fixture, isolated, "中文"))
    invoke(app, ["--compatibility-test", test, *queue])
    [(state, result)] = verify_jobs(isolated)
    assert state == "succeeded"
    proof = result["adaptation_test"]
    assert proof["language"] == "中文" and proof["family"] == "v5turbo"
    assert digest(isolated / proof["wave"]) == result["sha256"]
    print(invoke(checks, ["--apply-local-adaptation", test, normal, launcher]), flush=True)
    local = json.loads((normal / "compat-local-v1.json").read_bytes())
    assert {(row["operation"], row["language"]) for row in local["records"]} == {("start", ""), ("synthesize", "中文")}
    assert not (normal / "compat-registry-v1.json").exists()

    write_json(request_path, request_for(fixture, normal, "中文"))
    invoke(app, normal_args)
    write_json(request_path, request_for(fixture, normal, "英文"))
    invoke(app, normal_args, expected=3)
    jobs = verify_jobs(normal)
    assert [state for state, _ in jobs] == ["failed", "succeeded", "failed"], jobs
    assert "adaptation_test" not in jobs[1][1]
    print("Real v5turbo: isolated Chinese synthesis and normal synthesis succeeded after restart. English stayed restricted.",
          flush=True)


if __name__ == "__main__":
    main()
