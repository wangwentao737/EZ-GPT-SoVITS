"""Exercise first install, portable migration, upgrade, uninstall, and reinstall."""

import argparse
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import time
import uuid
import wave
import winreg


ROOT = Path(__file__).resolve().parents[1]


def run(arguments, timeout=90):
    result = subprocess.run(
        [str(argument) for argument in arguments], timeout=timeout, capture_output=True, text=True,
        encoding="utf-8", errors="replace", creationflags=subprocess.CREATE_NO_WINDOW,
    )
    assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)


def registry_value(key, name):
    with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key) as record:
        return winreg.QueryValueEx(record, name)[0]


def wait_until(predicate, seconds=20):
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        if predicate():
            return
        time.sleep(0.2)
    raise AssertionError("Installer operation did not finish")


def registry_missing(key):
    try:
        with winreg.OpenKey(winreg.HKEY_CURRENT_USER, key):
            return False
    except FileNotFoundError:
        return True


def seed_portable(portable, data, fixture):
    run([portable, "--data-root", data, "--smoke-test"])
    project = data / "projects" / "portable-project"
    audio = project / "clips" / "reference.wav"
    audio.parent.mkdir(parents=True)
    with wave.open(str(audio), "wb") as recording:
        recording.setparams((1, 2, 16000, 0, "NONE", "not compressed"))
        recording.writeframes(b"\0\0" * 48000)
    annotation = project / "labels.list"
    annotation.write_text(f"{audio.as_posix()}|Speaker|zh|字幕迁移验证\n", encoding="utf-8")
    model = data / "assets" / "fixture.ckpt"
    model.parent.mkdir(exist_ok=True)
    model.write_bytes(b"portable model fixture")
    output = fixture / "original-custom-outputs"
    output.mkdir()
    engine = fixture / "engine"
    engine.mkdir()
    launcher = engine / "go-webui.bat"
    launcher.write_text("@exit /b 0\n", encoding="ascii")
    with sqlite3.connect(data / "library.sqlite") as database:
        database.execute("INSERT INTO projects(id,name,state) VALUES(?,?,?)", ("portable-project", "Migrated project",
            json.dumps({"id": "portable-project", "name": "Migrated project", "directory": project.as_posix(),
                        "clips": audio.parent.as_posix(), "annotation": annotation.as_posix(),
                        "speaker": "Speaker", "family": "v5turbo", "language": "zh"})))
        database.execute("INSERT INTO voices(id,name,settings) VALUES(?,?,?)", (str(uuid.uuid4()), "Migrated voice",
            json.dumps({"project_id": "portable-project", "reference": audio.as_posix(), "gpt": model.as_posix(),
                        "family": "v5turbo", "prompt": "Reference transcript"})))
        database.execute("INSERT INTO engines(name,launcher) VALUES(?,?)", ("Portable engine", launcher.as_posix()))
        database.executemany("INSERT OR REPLACE INTO workspace_settings VALUES(?,?)",
                             [("currentEngine", launcher.as_posix()), ("outputRoot", output.as_posix())])
    return launcher, output


def verify_data(data, launcher, output):
    with sqlite3.connect(data / "library.sqlite") as database:
        settings = dict(database.execute("SELECT key,value FROM workspace_settings"))
        assert Path(settings["outputRoot"]) == output
        assert Path(settings["currentEngine"]) == launcher
        assert database.execute("SELECT name FROM projects").fetchall() == [("Migrated project",)]
        voice = json.loads(database.execute("SELECT settings FROM voices WHERE name='Migrated voice'").fetchone()[0])
    assert voice["prompt"] == "Reference transcript" and voice["gpt"] == "data:assets/fixture.ckpt"
    assert (data / "assets" / "fixture.ckpt").read_bytes() == b"portable model fixture"
    assert (data / "projects" / "portable-project" / "clips" / "reference.wav").is_file()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--app", type=Path, required=True)
    parser.add_argument("--makensis", type=Path, required=True)
    parser.add_argument("--build", type=Path, default=ROOT / "build/compatibility")
    args = parser.parse_args()
    product = "EZ-GPT-SoVITS-Test-" + uuid.uuid4().hex[:10]
    scratch = ROOT / ".test" / product
    scratch.mkdir(parents=True)
    install = scratch / "installed-programs"
    original = scratch / "portable-data"
    installed_data = Path(os.environ["LOCALAPPDATA"]) / product / "data"
    registry = rf"Software\Microsoft\Windows\CurrentVersion\Uninstall\{product}"
    shortcuts = Path(os.environ["APPDATA"]) / "Microsoft/Windows/Start Menu/Programs" / product
    portable = args.app.resolve(strict=True)
    launcher, output = seed_portable(portable, original, scratch)
    packages = []
    for version in ("0.1.24", "0.1.25"):
        run(["pwsh", "-NoProfile", "-File", ROOT / "installer/build.ps1", "-Build", args.build.resolve(),
             "-Output", scratch, "-MakeNsis", args.makensis.resolve(strict=True), "-ProductId", product, "-Version", version])
        packages.append(scratch / f"{product}-{version}-Setup.exe")

    run([packages[0], "/S", f"/D={install}"])
    assert registry_value(registry, "DisplayVersion") == "0.1.24"
    app = install / "bin" / "EZ-GPT-SoVITS.exe"
    wizard = install / "bin" / "EZ-Compatibility-Wizard.exe"
    assert app.is_file() and wizard.is_file()
    assert len(list(shortcuts.glob("*.lnk"))) == 2
    assert not (installed_data / "library.sqlite").exists()
    run([wizard, "--smoke-test"])
    run([app, "--import-portable", original, "--smoke-test"])
    verify_data(installed_data, launcher, output)
    assert (original / "library.sqlite").is_file()
    outdated = install / "bin" / "superseded-fixture.dll"
    outdated.write_bytes(b"old program file")

    run([packages[1], "/S", f"/D={install}"])
    assert registry_value(registry, "DisplayVersion") == "0.1.25" and not outdated.exists()
    run([app, "--smoke-test"])
    verify_data(installed_data, launcher, output)
    run([install / "Uninstall.exe", "/S"])
    wait_until(lambda: registry_missing(registry) and not app.exists() and not shortcuts.exists())
    verify_data(installed_data, launcher, output)
    run([packages[1], "/S", f"/D={install}"])
    run([app, "--smoke-test"])
    run([wizard, "--smoke-test"])
    verify_data(installed_data, launcher, output)
    run([install / "Uninstall.exe", "/S"])
    wait_until(lambda: registry_missing(registry) and not app.exists() and not shortcuts.exists())
    print(f"Install, portable migration, upgrade, uninstall and reinstall passed. Data retained at {installed_data}.")


if __name__ == "__main__":
    main()
