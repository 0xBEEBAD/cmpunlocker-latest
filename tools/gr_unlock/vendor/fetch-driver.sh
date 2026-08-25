#!/bin/sh
# Fetch the stock NVIDIA 610.43.02 Linux x86_64 .run from NVIDIA's CDN.
# The blob is not committed: it is proprietary and ~440 MiB.
set -eu

driver_url='https://us.download.nvidia.com/XFree86/Linux-x86_64/610.43.02/NVIDIA-Linux-x86_64-610.43.02.run'
driver_sha='3034a054bb4cdf7752ff8dc272564cb105513804bff53538945901b16ca77463'
driver_name='NVIDIA-Linux-x86_64-610.43.02.run'

project_dir=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
dest="$project_dir/$driver_name"

check_sha() {
    file=$1
    expect=$2
    if command -v sha256sum >/dev/null 2>&1; then
        actual=$(sha256sum "$file" | awk '{print $1}')
    else
        actual=$(shasum -a 256 "$file" | awk '{print $1}')
    fi
    if [ "$actual" != "$expect" ]; then
        echo "SHA-256 mismatch for $file" >&2
        echo "  got  $actual" >&2
        echo "  want $expect" >&2
        exit 1
    fi
}

if [ -f "$dest" ]; then
    check_sha "$dest" "$driver_sha"
    echo "driver OK: $dest"
    exit 0
fi

echo "downloading $driver_name from NVIDIA (~440 MiB)"
echo "NVIDIA's driver license applies: https://www.nvidia.com/en-us/drivers/details/271414/"
tmp="$dest.partial"
curl -fL --retry 3 --retry-delay 2 --output "$tmp" "$driver_url"
check_sha "$tmp" "$driver_sha"
mv "$tmp" "$dest"
echo "driver OK: $dest"
