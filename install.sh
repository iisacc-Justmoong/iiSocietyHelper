#!/usr/bin/env bash
# iisdk:module
set -euo pipefail
module_dir="$(CDPATH= cd -P -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)"
sdk_root="${IISDK_PREFIX_ROOT:-$HOME/.local/SDK}"
driver="$module_dir/../iiSDKBuilder/src/Python/InstallModule.py"
if [[ ! -f "$driver" ]]; then
    driver="$sdk_root/iiSDKBuilder/share/iiSDKBuilder/python/InstallModule.py"
fi
exec "${PYTHON_BINARY:-python3}" -B "$driver" "$module_dir" "$@"
