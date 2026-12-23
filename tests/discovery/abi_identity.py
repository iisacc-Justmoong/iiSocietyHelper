#!/usr/bin/env python3
"""Check that changed NearbyDevices layouts use a distinct loader identity.

Only binary metadata is inspected. No application, account, container, or
network service is opened. An old 0.12 consumer must retain its old loader
name while consumers rebuilt for the new layout import the new name.
"""

import argparse
import pathlib
import re
import subprocess
import sys


def inspect(tool, *arguments):
    """Return a tool's text output or report its failure to the caller."""
    return subprocess.run([tool, *map(str, arguments)], check=True, text=True,
                          capture_output=True, timeout=60).stdout


def main():
    """Validate the library identity and any associated consumer imports."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--platform", choices=("macos", "windows"), required=True)
    parser.add_argument("--abi", required=True)
    parser.add_argument("--image", type=pathlib.Path, required=True)
    parser.add_argument("--consumer", type=pathlib.Path, action="append", default=[])
    parser.add_argument("--readobj", default="llvm-readobj")
    args = parser.parse_args()
    if not re.fullmatch(r"[0-9]+\.[0-9]+", args.abi) or args.abi == "0.12":
        raise ValueError("the replacement ABI must differ from legacy 0.12")
    if args.platform == "macos":
        expected = f"@rpath/libiiSocietyHelper.{args.abi}.dylib"
        identity = inspect("otool", "-D", args.image).splitlines()[-1].strip()
        if identity != expected:
            raise ValueError(f"unexpected install name {identity!r}; expected {expected!r}")
        if args.image.name == "libiiSocietyHelper.0.12.1.dylib":
            raise ValueError("the new real library would overwrite the old 0.12 file")
        for consumer in args.consumer:
            imports = inspect("otool", "-L", consumer)
            if expected not in imports or "@rpath/libiiSocietyHelper.0.12.dylib" in imports:
                raise ValueError(f"{consumer} does not import the new ABI exclusively")
    else:
        expected = f"iiSocietyHelper-{args.abi}.dll"
        filename = args.image.name.lower()
        if filename not in (expected.lower(), "lib" + expected.lower()):
            raise ValueError(f"unexpected DLL name {args.image.name!r}; expected {expected!r}")
        if "IMAGE_FILE_MACHINE_AMD64" not in inspect(args.readobj, "--file-headers", args.image):
            raise ValueError("the inspected DLL is not x64 PE")
        for consumer in args.consumer:
            imports = inspect(args.readobj, "--coff-imports", consumer).lower()
            if "name: " + filename not in imports or re.search(r"name:\s+(?:lib)?iisocietyhelper\.dll\b", imports):
                raise ValueError(f"{consumer} does not import the new ABI exclusively")
    print(f"Verified {args.platform} Helper ABI {args.abi} and {len(args.consumer)} consumer(s)")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        print(error, file=sys.stderr)
        raise SystemExit(1)
