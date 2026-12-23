"""Run one contract test in a disposable project resource workspace."""
from pathlib import Path
import os
import shutil
import subprocess
import sys
import uuid

_issued = set()


def run(resources, command, *, execute=subprocess.run):
    import ii_file_provider as provider
    resources = Path(resources)
    if resources.is_symlink():
        raise ValueError("Resource root cannot be a symlink")
    resources = resources.resolve(strict=True)
    # Keep ancestors visible so asynchronous presentation intake exercises the
    # same eligibility rules as files in a normal Society container.
    state = resources / "t"
    if state.is_symlink():
        raise ValueError("Test state cannot be a symlink")
    provider.mkdir(state, parents=True, exist_ok=True)
    for _ in range(32):
        token = uuid.uuid4().hex[:4]
        if token in _issued:
            continue
        owner = state / token
        try:
            provider.mkdir(owner, exist_ok=False)
            _issued.add(token)
            break
        except FileExistsError:
            continue
    else:
        raise FileExistsError("Cannot reserve a test workspace")
    try:
        expanded = [part.replace("@WORK@", str(owner)) for part in command]
        env = dict(os.environ, TMPDIR=str(owner), TMP=str(owner), TEMP=str(owner),
                   PYTHONDONTWRITEBYTECODE="1",
                   IISOCIETYHELPER_TEST_DIRECTORY=str(owner),
                   SOCIETY_STORAGE_SETTINGS_PATH=str(owner / "storage.json"),
                   IISACC_SHARED_STORAGE_ROOT=str(owner))
        # A fixture may select its own container, but it must never inherit a
        # real user's selection or fall back to the user's shared registration.
        env.pop("SOCIETY_CONTAINER_PATH", None)
        return execute(expanded, cwd=owner, env=env, check=False).returncode
    finally:
        shutil.rmtree(owner)


def main(argv):
    if len(argv) < 3:
        raise ValueError("Expected provider directory, resources and command")
    provider_dir = argv[0]
    if provider_dir in ("", "auto"):
        provider_dir = os.environ.get("IIFILEPROVIDER_PYTHON_DIRECTORY") or str(
            Path.home() / ".local/SDK/iiFileProvider/share/iiFileProvider/python")
    sys.path.insert(0, provider_dir)
    inherited = os.environ.get("PYTHONPATH", "")
    os.environ["PYTHONPATH"] = provider_dir + (os.pathsep + inherited if inherited else "")
    return run(argv[1], argv[2:])


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
