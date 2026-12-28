#!/usr/bin/env bash
# Reproducible project regression suite (Python, static checks, native C/C++, CTest, SPIR-V, Vulkan smoke).
# Usage:
#   bash scripts/check-all.sh           # full suite (--fast + --native)
#   bash scripts/check-all.sh --fast    # shell syntax, AST, env_vars --check, pytest -v
#   bash scripts/check-all.sh --native  # build.sh --test, cachyborne-tests, ctest, spirv-val, vulkan smoke
set -euo pipefail
cd -- "$(dirname -- "$(readlink -f -- "$0")")/.."

mode=full
case "${1:-}" in
    ""|--full) mode=full ;;
    --fast) mode=fast ;;
    --native) mode=native ;;
    -h|--help)
        cat <<'USAGE'
Usage: bash scripts/check-all.sh [--fast | --native | --full]

Modes:
  --fast    Shell syntax, Python AST, scripts/env_vars.py --check, and pytest -v.
  --native  Native Clang/ThinLTO/mold build + C tests, CMake cachyborne-tests + ctest,
            SPIR-V validation (when spirv-val is installed), and bb-probe --vulkan-only.
  --full    Run --fast followed by --native (default).
USAGE
        exit 0
        ;;
    *)
        echo "Unknown mode: $1 (expected --fast, --native, --full, or --help)" >&2
        exit 2
        ;;
esac

local_prefix=$PWD/out/native-deps/usr
if [[ -x $local_prefix/bin/mold ]]; then
    export PATH="$local_prefix/bin:$PATH"
    export CMAKE_PREFIX_PATH="$local_prefix${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
    export LD_LIBRARY_PATH="$local_prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export LIBRARY_PATH="$local_prefix/lib${LIBRARY_PATH:+:$LIBRARY_PATH}"
    export CPATH="$local_prefix/include${CPATH:+:$CPATH}"
fi
export VK_LOADER_LAYERS_DISABLE=${VK_LOADER_LAYERS_DISABLE:-'~implicit~'}
export PYTHONDONTWRITEBYTECODE=1

run_fast() {
    bash -n build.sh run.sh cachyborne-install.sh cachyborne-setup.sh cachyborne-launch.sh cachyborne-gui launcher/bb-launcher.sh scripts/check-all.sh tools/debug_attach.sh
    python3 -c 'import ast, pathlib, sys; [ast.parse(pathlib.Path(f).read_bytes(), filename=f) for f in sys.argv[1:]]' launcher/*.py scripts/*.py tools/debug_attach.py
    python3 scripts/env_vars.py --check
    if command -v pytest >/dev/null; then
        pytest -v
    else
        python3 -m unittest discover -s tests -p 'test_*.py'
    fi
}

run_native() {
    bash build.sh --test
    cmake --build out/gpu --target cachyborne-tests fsr4-bench --parallel "${BB_BUILD_JOBS:-4}"
    ctest --test-dir out/gpu --output-on-failure -L cachyborne
    if command -v spirv-val >/dev/null; then
        for shader in out/gpu/test-output/motion-shader-test/*.spv; do
            spirv-val --target-env vulkan1.3 "$shader"
        done
        # Validate the exact production words, including the contact/PCSS shader.
        python3 - <<'SPIRV'
import pathlib, re, struct
header = pathlib.Path('out/gpu/include/bbgpu/shaders/contact_shadow_comp.h').read_text()
words = [int(word, 16) for word in re.findall(r'0x[0-9a-fA-F]+', header)]
assert words and words[0] == 0x07230203, 'Invalid production SPIR-V header'
pathlib.Path('out/gpu/test-output/contact-shadows-test/contact_shadow.spv').write_bytes(
    struct.pack('<' + 'I' * len(words), *words))
SPIRV
        spirv-val --target-env vulkan1.3 out/gpu/test-output/contact-shadows-test/contact_shadow.spv
    fi
    out/bb-probe --vulkan-only
}

if [[ $mode == fast || $mode == full ]]; then
    run_fast
fi
if [[ $mode == native || $mode == full ]]; then
    run_native
fi
