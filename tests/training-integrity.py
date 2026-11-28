"""Exercise dataset validation, fresh training runs, and synthesis with the new weights."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import sqlite3
import subprocess
import uuid

from workspace_paths import workspace_path


def clone(source, target):
    source, target = Path(source), Path(target)
    try:
        os.link(source, target)
    except OSError:
        shutil.copyfile(source, target)


def identifier():
    return "ez_" + uuid.uuid4().hex


def run(program, engine, data, requests, expected):
    batch = data / f"batch-{uuid.uuid4().hex}.json"
    batch.write_text(json.dumps(requests, ensure_ascii=False), encoding="utf-8")
    before = 0
    database_path = data / "library.sqlite"
    if database_path.exists():
        with sqlite3.connect(database_path) as database:
            before = database.execute("SELECT COALESCE(MAX(rowid), 0) FROM jobs").fetchone()[0]
    handle = subprocess.run(
        [str(program), "--data-root", str(data), "--probe-engine", str(engine / "go-webui.bat"),
         "--probe-queue", "--probe-job", str(batch)],
        env={
            **os.environ, "QT_QPA_PLATFORM": "windows", "GRADIO_ANALYTICS_ENABLED": "False",
            "BROWSER": r"C:\Windows\System32\cmd.exe /d /c rem %s",
        },
        capture_output=True, encoding="utf-8", errors="replace", timeout=420,
        creationflags=subprocess.CREATE_NO_WINDOW,
    )
    assert handle.returncode == expected, (handle.returncode, handle.stdout, handle.stderr, data)
    with sqlite3.connect(database_path) as database:
        return list(database.execute(
            "SELECT id, state, message, result FROM jobs WHERE rowid>? ORDER BY rowid", (before,)
        ))


def clone_dataset(source, target, missing=None, duplicate=False, empty_semantics=False):
    target.mkdir()
    for name in ("2-name2text.txt", "6-name2semantic.tsv", "3-bert", "4-cnhubert", "5-wav32k", "ez-dataset.json"):
        old = source / name
        new = target / name
        if name == "6-name2semantic.tsv" and duplicate:
            content = old.read_text(encoding="utf-8").splitlines()
            new.write_text("\n".join([*content, content[1]]) + "\n", encoding="utf-8")
        elif name == "6-name2semantic.tsv" and empty_semantics:
            new.write_text("item_name\tsemantic_audio\n", encoding="utf-8")
        elif old.is_dir():
            shutil.copytree(old, new, copy_function=clone, ignore=(
                (lambda _folder, filenames: [missing] if missing in filenames else [])
                if name == "4-cnhubert" and missing is not None else None
            ))
        elif old.is_file():
            clone(old, new)


def progress_updates(data, job):
    output = (data / "jobs" / job / "result.log").read_text(encoding="utf-8", errors="replace")
    return [json.loads(line.removeprefix("EZ_PROGRESS ")) for line in output.splitlines()
            if line.startswith("EZ_PROGRESS ")]


def main():
    workspace = Path(__file__).resolve().parents[1]
    scratch = workspace / ".test"
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, default=workspace / "out" / "portable" / "EZ-GPT-SoVITS.exe")
    parser.add_argument("--engine", type=Path, default=scratch / "engine-20261006")
    parser.add_argument("--prepared", type=Path, default=scratch / "training" / "prepare.json")
    parser.add_argument("--labels", type=Path, help="Use alternate annotated WAV files under .test.")
    parser.add_argument("--long-paths", action="store_true", help="Use CJK clip paths beyond the bundled FFmpeg limit.")
    parser.add_argument("--voice", type=Path, default=scratch / "synthesis" / "fixtures" / "synthesis.json")
    args = parser.parse_args()
    engine = args.engine.resolve(strict=True)
    fixture_path = args.prepared.resolve(strict=True)
    voice_path = args.voice.resolve(strict=True)
    assert all(path.is_relative_to(scratch) for path in (engine, fixture_path, voice_path))
    fixture = json.loads(fixture_path.read_text(encoding="utf-8-sig"))
    voice = json.loads(voice_path.read_text(encoding="utf-8-sig"))

    data = scratch / f"integrity-{uuid.uuid4().hex}"
    project = data / "projects" / "训练样本 (校验)"
    clips = project / "clips"
    clips.mkdir(parents=True)
    label_path = (args.labels or Path(fixture["annotation"])).resolve(strict=True)
    assert label_path.is_relative_to(scratch), label_path
    lines = []
    originals = {}
    for index, line in enumerate(label_path.read_text(encoding="utf-8-sig").splitlines(), 1):
        source, speaker, language, text = line.split("|", 3)
        origin = Path(source).resolve(strict=True)
        assert origin.is_relative_to(scratch), origin
        clip = clips / (f"{index:02d}-{('这是一段用于校验的中文录音' * 12)}.wav" if args.long_paths else origin.name)
        if args.long_paths:
            assert len(str(clip).encode("utf-16-le")) // 2 >= 260
            originals[clip] = hashlib.sha256(origin.read_bytes()).hexdigest()
        clone(origin, clip)
        lines.append(f"{clip.as_posix()}|{speaker}|{language.lower()}|{text}")
    annotation = project / "annotations.list"
    annotation.write_text("\n".join(lines) + "\n", encoding="utf-8")
    annotated_bytes = annotation.read_bytes()

    prepare = {**fixture, "operation": "prepare", "experiment": identifier(), "project": str(project),
               "source": str(clips), "annotation": str(annotation), "batch": 1, "epochs": 2}
    rows = run(args.app, engine, data, [prepare], expected=0)
    assert len(rows) == 1 and rows[0][1] == "succeeded", rows
    prepared = json.loads(rows[0][3])
    phases = [entry["phase"] for entry in progress_updates(data, rows[0][0])]
    expected_phases = ("处理训练文本", "提取声学特征", "提取语义特征", "校验预处理产物")
    assert all(phase in phases for phase in expected_phases), phases
    assert [phases.index(phase) for phase in expected_phases] == sorted(phases.index(phase) for phase in expected_phases)
    assert prepared["elapsed_ms"] > 0
    dataset = Path(prepared["dataset"])
    assert prepared["sample_count"] == len(lines)
    manifest = json.loads((dataset / "ez-dataset.json").read_text(encoding="utf-8"))
    assert set(manifest["samples"]) == {clip.name for clip in clips.glob("*.wav")}
    engine_names = manifest.get("engine_samples")
    if args.long_paths:
        assert set(engine_names) == set(manifest["samples"])
        assert set(engine_names.values()) == {path.name for path in (dataset / "5-wav32k").glob("*.wav")}
        assert annotation.read_bytes() == annotated_bytes
        assert all(hashlib.sha256(clip.read_bytes()).hexdigest() == digest for clip, digest in originals.items())
        assert not list((data / "jobs" / rows[0][0]).glob("ezp-*"))
        print("Long original filenames, audio bytes, and reviewed annotations were preserved.", flush=True)
    print(f"Real preparation: {prepared['sample_count']} samples and their required artifacts matched.", flush=True)

    missing_id, duplicate_id, empty_id = identifier(), identifier(), identifier()
    missing = next(iter(manifest["samples"]))
    artifact = engine_names[missing] if engine_names is not None else missing
    clone_dataset(dataset, engine / "logs" / missing_id, missing=artifact + ".pt")
    clone_dataset(dataset, engine / "logs" / duplicate_id, duplicate=True)
    clone_dataset(dataset, engine / "logs" / empty_id, empty_semantics=True)
    changed = project / "changed.list"
    changed.write_text(annotation.read_text(encoding="utf-8").replace("\n", " edited\n", 1), encoding="utf-8")

    # Leave a real earlier checkpoint in the prepared directory to detect accidental reuse.
    old_folder = engine / "logs" / fixture["experiment"] / "logs_s2_v5turbo_lora_32"
    old_checkpoint = next(old_folder.glob("G_*.pth"))
    old_copy = dataset / old_folder.name / old_checkpoint.name
    old_copy.parent.mkdir()
    clone(old_checkpoint, old_copy)
    old_stat = old_copy.stat()

    text_index = dataset / "2-name2text.txt"
    text_rows = text_index.read_text(encoding="utf-8").splitlines()
    text_index.write_text("\n".join(["", text_rows[0], "", *text_rows[1:], "", ""]), encoding="utf-8")

    train = {**prepare, "operation": "train_sovits"}
    rows = run(args.app, engine, data, [
        {**train, "experiment": missing_id},
        {**train, "experiment": duplicate_id},
        {**train, "experiment": empty_id},
        {**train, "annotation": str(changed)},
        train,
        {**train, "operation": "train_gpt"},
    ], expected=3)
    assert len(rows) == 6, rows
    for (job, state, message, _), expected in zip(
        rows[:4], (missing, "重复样本", "语义提取阶段没有产出有效记录", "标注与预处理版本不同"), strict=True
    ):
        assert state == "failed" and expected in message, (state, message)
        assert not (data / "jobs" / job / "training-run.json").exists()
    empty_job = rows[2][0]
    failure = json.loads(rows[2][3])["failure"]
    assert failure["phase"] == "语义提取" and failure["retry"] == "prepare", failure
    assert "clip_name" not in failure and (data / "jobs" / empty_job / failure["log_file"]).is_file(), failure
    runs = []
    for kind, (job, state, message, result) in zip(("sovits", "gpt"), rows[4:], strict=True):
        assert state == "succeeded", (state, message)
        output = json.loads(result)
        updates = [entry for entry in progress_updates(data, job) if entry["unit"] == "轮"]
        assert any(entry["completed"] > 0 and entry["total"] == 2 for entry in updates), updates
        assert updates[-1]["completed"] == 2 and output["elapsed_ms"] > 0, updates
        assert Path(output["dataset"]) == dataset and output["sample_count"] == len(lines)
        assert Path(output["checkpoints"]) != dataset
        weight = workspace_path(data, output["weight"])
        assert weight.is_file() and weight.is_relative_to(project)
        extension = "pth" if kind == "sovits" else "ckpt"
        assert re.fullmatch(rf"{kind}-[0-9]{{12}}(?:-[0-9]+)?\.{extension}", weight.name)
        output["weight"] = weight.as_posix()
        record = json.loads((data / "jobs" / job / "training-run.json").read_text(encoding="utf-8"))
        assert record["checkpoints"] == output["checkpoints"] and record["epochs"] == 2
        runs.append(output)
    assert runs[0]["checkpoints"] != runs[1]["checkpoints"]
    assert (old_copy.stat().st_size, old_copy.stat().st_mtime_ns) == (old_stat.st_size, old_stat.st_mtime_ns)
    assert annotation.read_bytes() == annotated_bytes
    print("Invalid datasets rejected; both stages trained with blank text-index lines in fresh directories.", flush=True)

    source = Path(voice["reference"]).resolve(strict=True)
    assert source.is_relative_to(scratch)
    reference = project / "reference.wav"
    clone(source, reference)
    rows = run(args.app, engine, data, [{**voice, "sovits": runs[0]["weight"], "gpt": runs[1]["weight"],
                                         "reference": str(reference), "voice_id": str(uuid.uuid4())}], expected=0)
    assert len(rows) == 1 and rows[0][1] == "succeeded", rows
    audio = json.loads(rows[0][3])
    file = workspace_path(data, audio["audio"])
    assert re.fullmatch(r"synth-[0-9]{12}(?:-[0-9]+)?\.wav", file.name)
    assert hashlib.sha256(file.read_bytes()).hexdigest() == audio["sha256"]
    print("The newly trained pair synthesized and archived a WAV with a matching checksum.", flush=True)


if __name__ == "__main__":
    main()
