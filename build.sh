#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
if [[ ${1:-} == --clean-build ]]; then
    # Keep installed runtime binaries/libraries and remove compilation/test artifacts.
    rm -rf out/atrac9 out/libatrac9.a out/gpu-build.log out/gpu-cmake.log out/trophy_test_tmp out/dlss-bridge out/.bb-probe.* out/*-test
    if [[ -d out/gpu ]]; then
        find out/gpu -mindepth 1 -maxdepth 1 \
            ! -name 'libbbgpu.so' ! -name 'libbbnet20.so' ! -name 'rebirth-script-tool' \
            -exec rm -rf -- {} +
    fi
    rm -rf pgo/raw pgo/*.profraw pgo/*.profdata
    rmdir pgo 2>/dev/null || true
    echo "Cleaned build artifacts in $PWD/out and $PWD/pgo (runtime binaries preserved)."
    exit 0
fi
mkdir -p out
# A user installation can keep missing development packages in this private prefix.
local_prefix=$PWD/out/native-deps/usr
if [[ -x $local_prefix/bin/mold ]]; then
    export PATH="$local_prefix/bin:$PATH"
    export CMAKE_PREFIX_PATH="$local_prefix${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
    export LD_LIBRARY_PATH="$local_prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export LIBRARY_PATH="$local_prefix/lib${LIBRARY_PATH:+:$LIBRARY_PATH}"
    export CPATH="$local_prefix/include${CPATH:+:$CPATH}"
fi
[[ $(uname -s) == Linux ]] || { echo 'Cachyborne requires Linux.' >&2; exit 1; }
export CC=${CC:-clang} CXX=${CXX:-clang++}
for tool in "$CC" "$CXX" mold pkg-config cmake ninja; do
    command -v "$tool" >/dev/null || { echo "Missing $tool; run cachyborne-install.sh" >&2; exit 1; }
done
"$CC" --version | grep -qi clang || { echo 'Native build requires Clang.' >&2; exit 1; }
pkg-config --exists vulkan sdl3 || { echo 'Need Vulkan and SDL3 development packages.' >&2; exit 1; }
native=(-march=native -mtune=native -O3 -pipe -fno-plt -fno-semantic-interposition -fno-omit-frame-pointer)
link=(-fuse-ld=mold -Wl,-O3,--as-needed)
if [[ ${BB_LTO:-ON} == ON ]]; then native+=(-flto=thin); fi
read -r -a includes <<< "$(pkg-config --cflags vulkan sdl3)"
read -r -a libraries <<< "$(pkg-config --libs vulkan sdl3)"
# GPU library (shadPS4 video core + drivers), built by CMake into out/gpu/libbbgpu.so.
# Native Clang builds use ThinLTO and optional Clang LLVM IR PGO (off | generate | use).
pgo=${BB_PGO:-off}
pgo_dir=$PWD/pgo
pgo_raw=$pgo_dir/raw
pgo_data=$pgo_dir/cachyborne.profdata
pgo_compile=()
pgo_link=()
case "$pgo" in
    off) ;;
    generate)
        mkdir -p "$pgo_raw"
        pgo_compile=(-fprofile-generate="$pgo_raw" -DCACHY_LLVM_PGO_GENERATE=1)
        pgo_link=(-fprofile-generate="$pgo_raw")
        ;;
    use)
        [[ -s $pgo_data ]] || { echo "BB_PGO=use requires $pgo_data (run BB_PGO=generate, play/profile, and merge with llvm-profdata)." >&2; exit 1; }
        if command -v llvm-profdata >/dev/null; then
            llvm-profdata show --topn=1 "$pgo_data" >/dev/null 2>&1 || {
                echo "Invalid Clang LLVM profile $pgo_data (GCC .gcda profiles are unsupported)." >&2
                exit 1
            }
        fi
        pgo_compile=(-fprofile-use="$pgo_data" -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled -Wno-backend-plugin)
        pgo_link=(-fprofile-use="$pgo_data" -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled -Wno-backend-plugin)
        ;;
    *)
        echo "Unsupported BB_PGO='$pgo': expected off, generate, or use (GCC PGO profiles are incompatible with Clang)." >&2
        exit 1
        ;;
esac
# Submodules (git clone --recursive, or: git submodule update --init) and this port's changes
# to FSR-Vulkan (gpu/patches/fsr-vulkan), applied to its working tree once.
if [[ ! -f gpu/third_party/fsr-vulkan/CMakeLists.txt || ! -f gpu/third_party/imgui/imgui.h || ! -f third_party/LibAtrac9/C/src/decoder.c ]]; then
    git submodule update --init --recursive
fi
# Check all patches before applying; preserve any existing submodule work on conflict.
fsr_patches_apply() {
    for patch in gpu/patches/fsr-vulkan/*.patch; do
        if ! git -C gpu/third_party/fsr-vulkan apply --reverse --check "$PWD/$patch" 2>/dev/null; then
            git -C gpu/third_party/fsr-vulkan apply "$@" "$PWD/$patch" || return 1
        fi
    done
}
if ! fsr_patches_apply --check 2>/dev/null; then
    echo 'FSR-Vulkan patches conflict with the submodule working tree; inspect its changes before rebuilding.' >&2
    exit 1
fi
fsr_patches_apply
cmake -S gpu -B out/gpu -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" -DBB_PGO="$pgo" \
    -DBB_LTO="${BB_LTO:-ON}" > out/gpu-cmake.log
grep '^-- Online module' out/gpu-cmake.log || true
echo "GPU library: PGO $pgo, LTO ${BB_LTO:-ON}"
# A failed GPU build must stop here: an older libbbgpu.so would otherwise be used silently.
if ! ninja -C out/gpu -j "${BB_BUILD_JOBS:-4}" bbgpu rebirth-script-tool $(grep -q "^build bbnet20:" out/gpu/build.ninja && echo bbnet20) > out/gpu-build.log 2>&1; then
    grep -v '^\[' out/gpu-build.log | tail -40 >&2
    echo 'GPU library build failed (full log: out/gpu-build.log)' >&2; exit 1
fi
# Optional DLSS (NVIDIA RTX): DLSS_SDK_ROOT=<github.com/NVIDIA/DLSS checkout> builds the bridge
# (gpu/dlss_bridge, the only code using NVIDIA's SDK) and puts it next to bb-probe with NVIDIA's
# libnvidia-ngx-dlss.so (Super Resolution) and libnvidia-ngx-dlssg.so (Frame Generation, GeForce
# RTX 40 and newer; SDK 310.7 or newer has it). Without them the DLSS upscaler and DLSS Frame
# Generation are listed as unavailable.
if [[ -n ${DLSS_SDK_ROOT:-} ]]; then
    cmake -S gpu/dlss_bridge -B out/dlss-bridge -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DDLSS_SDK_ROOT="$DLSS_SDK_ROOT" >/dev/null
    ninja -C out/dlss-bridge >/dev/null
    rm -f out/libnvidia-ngx-dlss.so.* out/libnvidia-ngx-dlssg.so.*
    cp out/dlss-bridge/libbbport_dlss.so "$DLSS_SDK_ROOT"/lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so.* out/
    if ls "$DLSS_SDK_ROOT"/lib/Linux_x86_64/rel/libnvidia-ngx-dlssg.so.* >/dev/null 2>&1; then
        cp "$DLSS_SDK_ROOT"/lib/Linux_x86_64/rel/libnvidia-ngx-dlssg.so.* out/
        echo "DLSS Frame Generation library: $(ls out/libnvidia-ngx-dlssg.so.*)"
    else
        echo "DLSS Frame Generation library not in this SDK (lib/Linux_x86_64/rel/libnvidia-ngx-dlssg.so.*): DLSS Super Resolution only"
    fi
    cp "$DLSS_SDK_ROOT/LICENSE.txt" out/NVIDIA-DLSS-LICENSE.txt
    echo "DLSS bridge: out/libbbport_dlss.so"
fi
# $ORIGIN/gpu: packaged copies keep the library next to the binary without patching it.
gpu=(-Lout/gpu -lbbgpu -Wl,-rpath,'$ORIGIN/gpu' -Wl,-rpath,"$PWD/out/gpu" -rdynamic)
runtime=(src/runtime*.c)
# Third-party decoders: compiled once per PGO mode, without this project's -Werror policy.
atrac9=(third_party/LibAtrac9/C/src/*.c)
if [[ ! -f out/libatrac9.a || ! -f out/atrac9/.pgo-mode || $(cat out/atrac9/.pgo-mode) != "$pgo" || build.sh -nt out/libatrac9.a || -n $(find third_party/LibAtrac9/C/src -newer out/libatrac9.a -name '*.c') ]]; then
    rm -rf out/atrac9 && mkdir -p out/atrac9
    for source in "${atrac9[@]}"; do "$CC" -std=c99 "${native[@]}" "${pgo_compile[@]}" -g -w -c "$source" -o "out/atrac9/$(basename "${source%.c}").o"; done
    ar rcs out/libatrac9.a out/atrac9/*.o
    printf '%s\n' "$pgo" > out/atrac9/.pgo-mode
fi
# Link to a new inode: replacing a running bb-probe directly fails with ETXTBSY.
probe_temp=$(mktemp out/.bb-probe.XXXXXX)
trap 'rm -f -- "$probe_temp"' EXIT
"$CC" -std=c11 "${native[@]}" "${pgo_compile[@]}" "${link[@]}" -g -Wall -Wextra -Werror -pthread -no-pie "${includes[@]}" -I. -Isrc src/probe.c "${runtime[@]}" src/vulkan_smoke.c out/libatrac9.a -lm "${gpu[@]}" "${libraries[@]}" -o "$probe_temp"
chmod 755 "$probe_temp"
mv -f -- "$probe_temp" out/bb-probe
echo "Built $PWD/out/bb-probe"
# GPU check for run.sh (live_resolution=auto) and the launcher's gamepad list (--gamepads).
"$CC" -std=c11 "${native[@]}" "${link[@]}" -Wall -Wextra -Werror "${includes[@]}" tools/gpu_capabilities.c "${libraries[@]}" -o out/bb-gpu-capabilities
if [[ ${1:-} == --test ]]; then
    "$CC" -std=c11 "${native[@]}" "${link[@]}" -g -Wall -Wextra -Werror -pthread "${includes[@]}" -I. -Isrc tests/test_pad.c "${libraries[@]}" -lm -o out/pad-test
    out/pad-test
    "$CC" -std=c11 "${native[@]}" "${link[@]}" "${pgo_link[@]}" -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_runtime.c "${runtime[@]}" out/libatrac9.a -lm "${gpu[@]}" "${libraries[@]}" -o out/runtime-test
    LLVM_PROFILE_FILE=/dev/null out/runtime-test
    "$CC" -std=c11 "${native[@]}" "${link[@]}" -g -Wall -Wextra -Werror -pthread "${includes[@]}" -Isrc tests/test_quit.c -o out/quit-test
    out/quit-test
    "$CC" -std=c11 "${native[@]}" "${link[@]}" -g -Wall -Wextra -Werror -pthread "${includes[@]}" -Isrc tests/test_savedata_quit.c -o out/savedata-quit-test
    out/savedata-quit-test
    "$CC" -std=c11 "${native[@]}" "${link[@]}" -g -Wall -Wextra -Werror -pthread -Isrc tests/test_file_mods.c src/runtime_remote.c -o out/file-mods-test
    out/file-mods-test
    "$CC" -std=c11 "${native[@]}" "${link[@]}" "${pgo_link[@]}" -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_sema.c "${runtime[@]}" out/libatrac9.a -lm "${gpu[@]}" "${libraries[@]}" -o out/sema-test
    LLVM_PROFILE_FILE=/dev/null out/sema-test
    "$CC" -std=c11 "${native[@]}" "${link[@]}" "${pgo_link[@]}" -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_online.c "${runtime[@]}" out/libatrac9.a -lm "${gpu[@]}" "${libraries[@]}" -o out/online-test
    LLVM_PROFILE_FILE=/dev/null out/online-test
    "$CC" -std=c11 -D_GNU_SOURCE "${native[@]}" "${link[@]}" -g -Wall -Wextra -Werror -I. -Isrc tests/test_content.c src/runtime_content.c -o out/content-test
    out/content-test
    "$CC" -std=c11 "${native[@]}" "${link[@]}" -Wall -Wextra -Werror -pthread -I. tests/test_cachy_affinity.c -o out/cachy-affinity-test
    out/cachy-affinity-test
    "$CC" -std=c11 "${native[@]}" "${link[@]}" -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_heap_commit_leak.c -o out/heap-commit-leak-test
    out/heap-commit-leak-test
    "$CC" -std=c11 "${native[@]}" "${link[@]}" -g -Wall -Wextra -Werror -pthread -I. -Isrc tests/test_file_concurrency.c -o out/file-concurrency-test
    out/file-concurrency-test
    "$CC" -std=c11 "${native[@]}" "${link[@]}" -g -Wall -Wextra -Werror -pthread -Isrc tests/test_trophy.c src/runtime_trophy.c -o out/trophy-test
    out/trophy-test out/trophy_test_tmp
fi
