#!/usr/bin/env bash
# Build the common single-/dual-DSA application stack. Never load/unload modules.
set -euo pipefail

usage() {
    cat <<'EOF'
Usage: bash script/baseline/build_bam_swarmio.sh [--install] [--dry-run]

Run from the SwarmIO project directory. Single and dual DSA share one build.
  --install  Also install swarmio.ko and run depmod (requires root).
  --dry-run  Print commands only; do not validate dependencies or build anything.

Required environment variables (matching the running kernel and NVIDIA driver):
  IDXD_INCLUDE     Directory containing the private idxd.h and sibling headers
  NVIDIA           Directory containing NVIDIA nv-p2p.h
  NVIDIA_SYMVERS   NVIDIA Module.symvers file for the running kernel

Optional:
  CUDA_ROOT=/usr/local/cuda  CUDA toolkit, not the version reported by nvidia-smi
  CUDA_ARCH=120             RTX PRO 5000 Blackwell
  CC=gcc-12 CXX=g++-12      Host and kernel module compilers
  JOBS=4                   Parallel build jobs
  LOG_DIR=results/build-stack/<timestamp>

BaM is built into bam/build-app-stack/<kernel>-sm<arch> and installed under
bam/Release (including module/libnvm.ko). --install controls SwarmIO only.
Existing source revisions are preserved. No tests or instance loading are run.
EOF
}

install_swarmio=0
dry_run=0
for option in "$@"; do
    case "$option" in
        --install) install_swarmio=1 ;;
        --dry-run) dry_run=1 ;;
        -h|--help) usage; exit 0 ;;
        *) printf 'Unknown option: %s\n' "$option" >&2; exit 2 ;;
    esac
done

die() { printf 'Build stopped: %s\n' "$*" >&2; exit 1; }
[[ -f Kbuild && -f bam/CMakeLists.txt && -f scripts/load.sh ]] ||
    die 'Run from the SwarmIO project directory.'

root_dir="$PWD"
kernel_release="$(uname -r)"
export CC="${CC:-gcc-12}" CXX="${CXX:-g++-12}"
cuda_root="${CUDA_ROOT:-/usr/local/cuda}"
cuda_arch="${CUDA_ARCH:-120}"
jobs="${JOBS:-4}"
kernel_dir="/lib/modules/$kernel_release/build"
idxd_include="${IDXD_INCLUDE:-/path/to/matching-kernel/drivers/dma/idxd}"
nvidia_include="${NVIDIA:-/path/to/matching-nvidia/nvidia}"
nvidia_symvers="${NVIDIA_SYMVERS:-/path/to/running-kernel/nvidia/Module.symvers}"
[[ "$cuda_arch" =~ ^[0-9]+$ ]] || die 'CUDA_ARCH must be one numeric architecture.'
[[ "$jobs" =~ ^[1-9][0-9]*$ ]] || die 'JOBS must be positive.'

if (( ! dry_run )); then
    [[ "$(uname -s)" == Linux ]] || die 'Build on the target Linux server.'
    for program in make cmake git realpath modinfo readelf "$CC" "$CXX"; do
        command -v "$program" >/dev/null || die "Missing command: $program"
    done
    [[ -f "$kernel_dir/Makefile" ]] || die "Missing kernel headers: $kernel_dir"
    [[ -f "$idxd_include/idxd.h" ]] || die 'Set IDXD_INCLUDE to the matching complete private IDXD header directory.'
    [[ -f "$nvidia_include/nv-p2p.h" ]] || die 'Set NVIDIA to the directory containing the matching nv-p2p.h.'
    [[ -f "$nvidia_symvers" ]] || die 'Set NVIDIA_SYMVERS to the NVIDIA Module.symvers for this kernel.'
    [[ -x "$cuda_root/bin/nvcc" ]] || die "Missing CUDA compiler: $cuda_root/bin/nvcc"
    idxd_include="$(realpath "$idxd_include")"
    nvidia_include="$(realpath "$nvidia_include")"
    nvidia_symvers="$(realpath "$nvidia_symvers")"
    cuda_root="$(realpath "$cuda_root")"
    [[ -f "$cuda_root/include/cccl/cuda/atomic" ]] ||
        [[ -f "$cuda_root/targets/x86_64-linux/include/cccl/cuda/atomic" ]] ||
        die 'CUDA CCCL cuda/atomic headers not found in CUDA_ROOT.'
    if (( install_swarmio )); then
        [[ "$EUID" == 0 ]] || die 'Use sudo env ... bash ... --install.'
    fi
    # Avoid replacing installed artifacts while a different image remains loaded.
    for module in swarmio libnvm; do
        [[ ! -d "/sys/module/$module" ]] || die "Unload $module normally before rebuilding this stack."
    done
    log_dir="${LOG_DIR:-results/build-stack/$(date +%Y%m%d-%H%M%S)}"
    mkdir -p "$log_dir"
    exec > >(tee -a "$log_dir/build.log") 2>&1
    trap 'printf "Build failed at line %s; see build.log.\n" "$LINENO" >&2' ERR
    uname -a
    git rev-parse HEAD
    git -C bam rev-parse HEAD
    "$cuda_root/bin/nvcc" --version
    "$CC" --version
    printf 'NVIDIA running driver: %s\n' "$(modinfo -F version nvidia)"
    printf 'IDXD_INCLUDE=%s\nNVIDIA=%s\nNVIDIA_SYMVERS=%s\n' \
        "$idxd_include" "$nvidia_include" "$nvidia_symvers"
fi

run() {
    printf '\n+'
    printf ' %q' "$@"
    printf '\n'
    if (( ! dry_run )); then "$@"; fi
}

# Same build section as both baseline DSA configs; device count is load-time only.
swarmio_flags=(
    "KERNELDIR=$kernel_dir" "IDXD_INCLUDE=$idxd_include" "CC=$CC"
    max_queues=256 max_fetch_sqes=1024 worker_queue_size=32768
    coalesce_sqe=y prefetch_sqe=n skip_io=n batch_worker_dma=y
    use_cont_qid=n assign_worker_rr=n use_committer=n profile_req=n
    use_agg_timing_update=y use_cas_timing_update=y
    use_disp_dma=y use_worker_dma=y
)
run make -j"$jobs" "${swarmio_flags[@]}"
run modinfo -F vermagic build/swarmio.ko

bam_build="$root_dir/bam/build-app-stack/$kernel_release-sm$cuda_arch"
# Pin both CMake CUDA and legacy FindCUDA paths to the same toolkit.
run cmake -S "$root_dir/bam" -B "$bam_build" \
    -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$root_dir/bam/Release" \
    -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
    -DCMAKE_CUDA_HOST_COMPILER="$CXX" \
    -DCUDA_HOST_COMPILER="$CXX" \
    -DCMAKE_CUDA_COMPILER="$cuda_root/bin/nvcc" \
    -DCUDA_NVCC_EXECUTABLE="$cuda_root/bin/nvcc" \
    -DCUDA_TOOLKIT_ROOT_DIR="$cuda_root" -DCMAKE_CUDA_ARCHITECTURES="$cuda_arch" \
    -DKERNEL="$kernel_dir" -DNVIDIA="$nvidia_include" \
    -Ddriver_include="$nvidia_include" -DNVIDIA_SYMVERS="$nvidia_symvers" \
    -Dno_module=OFF -Dno_cuda=OFF -Dno_smartio=ON -Dno_cc=OFF
run cmake --build "$bam_build" --parallel "$jobs" --target install
run modinfo -F vermagic bam/Release/module/libnvm.ko

if (( ! dry_run )); then
    # A successful module build without GPU pin support cannot serve BaM GPU I/O.
    modinfo -F depends bam/Release/module/libnvm.ko | tr ',' '\n' | \
        grep -qx nvidia || die 'libnvm.ko lacks the NVIDIA dependency; do not use this build for GPU I/O.'
    for module in build/swarmio.ko bam/Release/module/libnvm.ko; do
        vermagic="$(modinfo -F vermagic "$module")"
        [[ "${vermagic%% *}" == "$kernel_release" ]] || die "Kernel version mismatch: $module"
        readelf -n "$module"
    done
fi

if (( install_swarmio )); then
    run make install -j"$jobs" "${swarmio_flags[@]}"
    run modinfo -n swarmio
fi
if (( dry_run )); then
    printf '\nDry-run only: no files changed and no commands executed.\n'
else
    printf '\nBuilt one common single-/dual-DSA stack. No modules loaded; no benchmarks run.\n'
fi
printf 'SwarmIO: build/swarmio.ko\nBaM: bam/Release/module/libnvm.ko\n'
printf 'BaM benchmark: bam/Release/bin/nvm-block-bench\n'
if (( ! install_swarmio )); then
    printf 'SwarmIO was not installed. Use --install before scripts/load.sh.\n'
fi
