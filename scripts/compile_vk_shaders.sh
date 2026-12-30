#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p src/kernels_vk/spv
for src in src/kernels_vk/*.comp; do
    name="$(basename "$src" .comp)"
    glslc --target-env=vulkan1.3 -O "$src" -o "src/kernels_vk/spv/${name}.spv"
done
echo "compiled $(ls src/kernels_vk/spv/*.spv | wc -l) SPIR-V shaders into src/kernels_vk/spv/"
