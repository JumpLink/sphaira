#!/bin/sh
# Build sphaira.nro in a container: tools/bench/build.sh [preset]
# The image is built once and reused; the output lands in build/<preset>/sphaira.nro.
set -eu
preset=${1:-Release}
root=$(cd "$(dirname "$0")/../.." && pwd)
image=localhost/sphaira-build:latest
engine=${CONTAINER_ENGINE:-podman}

if ! "$engine" image exists "$image" 2>/dev/null; then
    "$engine" build -t "$image" -f "$root/tools/bench/Containerfile" "$root/tools/bench"
fi
"$engine" run --rm --userns=keep-id -v "$root:/src:Z" -w /src "$image" \
    sh -c "cmake --preset $preset && cmake --build --preset $preset --parallel \$(nproc)"
ls -l "$root/build/$preset/sphaira.nro"
