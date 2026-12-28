"""Read a detached Society metadata tree through the native Helper."""
import os
import json
import subprocess


def read_container_tree(executable, path):
    """Inspect an explicit drive without discovery. Check truncated before inferring absence."""
    result = subprocess.run([os.fspath(executable), "--container-tree", os.fspath(path)],
                            stdout=subprocess.PIPE, check=False)
    tree = json.loads(result.stdout)
    if result.returncode or not tree.get("containerId"):
        raise OSError(tree.get("error") or "Cannot read the selected Society drive.")
    return tree
