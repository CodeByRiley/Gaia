#!/usr/bin/env bash
# Rebuild the Linux-hosted, Gaia-targeting toolchain from patched sources.
# This is NOT the separate x86_64-elf kernel toolchain or the compiler
# executable that runs inside Gaia.
set -Eeuo pipefail

TARGET=x86_64-unknown-gaia
PREFIX="${PREFIX:-$HOME/opt/gaia}"
GCC_SRC="${GCC_SRC:-$HOME/gaia_toolchain-src/gcc}"
BINUTILS_SRC="${BINUTILS_SRC:-$HOME/gaia_toolchain-src/binutils}"
BUILD_ROOT="${BUILD_ROOT:-$HOME/projects/build-gaia-cross-linux}"
JOBS="${JOBS:-$(nproc)}"
GAIA_REPO="${GAIA_REPO:-}"
SYSROOT_SOURCE="${SYSROOT_SOURCE:-}"
BOOTSTRAP_ONLY=0

usage() {
    cat <<'HELP'
Usage: bash build-gaia-cross.sh [options]

  --gcc-src DIR       Patched GCC source (default: ~/projects/gcc)
  --binutils-src DIR  Patched binutils source (default: ~/projects/binutils-gdb)
  --prefix DIR        Install location (default: ~/opt/gaia)
  --build-dir DIR     Native Linux build workspace
  --sysroot-source DIR
                      Existing Gaia sysroot with usr/include and usr/lib
                      (e.g. from the previous WSL toolchain)
  --gaia-repo DIR     Seed the sysroot from Gaia's rootfs/system if needed
  --jobs N            Parallel jobs (default: nproc)
  --bootstrap-only    Build binutils and C compiler without target libc.
                      Not sufficient to build a hosted/native Gaia GCC.
  --help              Show usage

Equivalent environment variables: GCC_SRC, BINUTILS_SRC, PREFIX,
BUILD_ROOT, SYSROOT_SOURCE, GAIA_REPO, JOBS.

Use the original patched GCC and binutils sources. This script deliberately
does not download or modify the sources: upstream GCC does not know Gaia.
Build outputs are retained for incremental reruns. If configuration changes,
choose another --build-dir rather than deleting your existing build.
HELP
}

die() { printf 'error: %s\n' "$*" >&2; exit 1; }
log() { printf '\n==> %s\n' "$*"; }

while (($#)); do
    case "$1" in
        --help|-h) usage; exit 0 ;;
        --bootstrap-only) BOOTSTRAP_ONLY=1; shift ;;
        --gcc-src|--binutils-src|--prefix|--build-dir|--sysroot-source|--gaia-repo|--jobs)
            (($# >= 2)) || die "$1 requires a value"
            case "$1" in
                --gcc-src) GCC_SRC=$2 ;;
                --binutils-src) BINUTILS_SRC=$2 ;;
                --prefix) PREFIX=$2 ;;
                --build-dir) BUILD_ROOT=$2 ;;
                --sysroot-source) SYSROOT_SOURCE=$2 ;;
                --gaia-repo) GAIA_REPO=$2 ;;
                --jobs) JOBS=$2 ;;
            esac
            shift 2 ;;
        *) die "unknown option: $1 (see --help)" ;;
    esac
done

[[ $JOBS =~ ^[1-9][0-9]*$ ]] || die "invalid job count: $JOBS"
[[ $(uname -s) == Linux ]] || die "run this on Linux"
[[ $EUID -ne 0 ]] || die "run as your normal user, not root"

for tool in gcc g++ make bison flex makeinfo realpath; do
    command -v "$tool" >/dev/null || die "missing $tool; install the build dependencies first"
done

for src in "$GCC_SRC" "$BINUTILS_SRC"; do
    [[ -f "$src/configure" ]] || die "no configure script in $src; provide your patched checkout"
done

GCC_SRC=$(realpath "$GCC_SRC")
BINUTILS_SRC=$(realpath "$BINUTILS_SRC")
PREFIX=$(realpath -m "$PREFIX")
BUILD_ROOT=$(realpath -m "$BUILD_ROOT")
[[ "$PREFIX" != / && "$BUILD_ROOT" != / ]] || die "refusing a root-directory prefix or build directory"
[[ "$BUILD_ROOT" != "$GCC_SRC" && "$BUILD_ROOT" != "$BINUTILS_SRC" ]] ||
    die "use a separate out-of-tree build directory"

# Check the custom triplet before spending time compiling.
for src in "$GCC_SRC" "$BINUTILS_SRC"; do
    [[ -f "$src/config.sub" ]] || die "missing $src/config.sub"
    sh "$src/config.sub" "$TARGET" >/dev/null 2>&1 ||
        die "$src does not recognise $TARGET; recover your Gaia patches first"
done

[[ -f "$GCC_SRC/gcc/config.gcc" ]] || die "not a GCC source tree: $GCC_SRC"
grep -qi gaia "$GCC_SRC/gcc/config.gcc" ||
    die "GCC source is missing Gaia-specific target configuration"

SYSROOT="$PREFIX/$TARGET/sysroot"
export PATH="$PREFIX/bin:$PATH"
mkdir -p "$PREFIX" "$BUILD_ROOT"

# Build machine is Linux; host binaries are ordinary Linux ELF executables.
BUILD_TRIPLET=$(sh "$GCC_SRC/config.guess")

sysroot_ready() {
    local root=$1 f
    [[ -f "$root/usr/include/stdio.h" && -f "$root/usr/include/stdlib.h" &&
       -f "$root/usr/include/sys/types.h" ]] || return 1
    for f in crt1.o crti.o crtn.o libc.a libm.a libgaia.a gaia.ld; do
        [[ -f "$root/usr/lib/$f" ]] || return 1
    done
}

if (( ! BOOTSTRAP_ONLY )); then
    if [[ -n "$SYSROOT_SOURCE" ]]; then
        SYSROOT_SOURCE=$(realpath "$SYSROOT_SOURCE")
        sysroot_ready "$SYSROOT_SOURCE" ||
            die "incomplete Gaia sysroot: $SYSROOT_SOURCE (expected usr/include and usr/lib)"
        if [[ "$SYSROOT_SOURCE" != "$SYSROOT" ]]; then
            log "Copying the existing Gaia sysroot into $SYSROOT"
            mkdir -p "$SYSROOT"
            cp -a "$SYSROOT_SOURCE/." "$SYSROOT/"
        fi
    elif ! sysroot_ready "$SYSROOT"; then
        if [[ -z "$GAIA_REPO" && -d "$PWD/rootfs/system" ]]; then
            GAIA_REPO=$PWD
        fi
        [[ -n "$GAIA_REPO" ]] ||
            die "no complete sysroot; pass --sysroot-source or --gaia-repo, or use --bootstrap-only"
        native_root="$(realpath "$GAIA_REPO")/rootfs/system"
        [[ -f "$native_root/include/stdio.h" ]] ||
            die "no staged headers at $native_root/include"
        for f in crt1.o crti.o crtn.o libc.a libm.a libgaia.a gaia.ld; do
            [[ -f "$native_root/lib/$f" ]] || die "missing $native_root/lib/$f"
        done
        log "Seeding sysroot from Gaia's staged native runtime"
        mkdir -p "$SYSROOT/usr/include" "$SYSROOT/usr/lib"
        cp -a "$native_root/include/." "$SYSROOT/usr/include/"
        # Copy target archives, startup objects and linker scripts only, not
        # binaries or the native compiler's private lib/gcc directory.
        shopt -s nullglob
        for f in "$native_root/lib/"*.a "$native_root/lib/"*.o "$native_root/lib/"*.ld; do
            cp -a "$f" "$SYSROOT/usr/lib/"
        done
        shopt -u nullglob
    fi
    sysroot_ready "$SYSROOT" || die "sysroot is incomplete: $SYSROOT"
else
    mkdir -p "$SYSROOT"
fi

# Keep configuration and build outputs. Refuse to silently reuse a build
# configured for different sources, paths or flags.
configure_once() {
    local dir=$1 src=$2 signature recorded
    shift 2
    mkdir -p "$dir"
    signature=$(printf '%q\n' "$src/configure" "$@")
    if [[ -f "$dir/.gaia-config" && -f "$dir/Makefile" ]]; then
        recorded=$(cat "$dir/.gaia-config")
        [[ "$recorded" == "$signature" ]] ||
            die "configuration changed in $dir; choose a different --build-dir"
        log "Reusing configuration: $dir"
        return
    fi
    if [[ -f "$dir/Makefile" && ! -f "$dir/.gaia-config" ]]; then
        die "unmanaged existing build in $dir; choose a different --build-dir"
    fi
    log "Configuring $dir"
    (cd "$dir" && "$src/configure" "$@")
    printf '%s\n' "$signature" > "$dir/.gaia-config"
}

BINUTILS_BUILD="$BUILD_ROOT/binutils"
configure_once "$BINUTILS_BUILD" "$BINUTILS_SRC" \
    --build="$BUILD_TRIPLET" --host="$BUILD_TRIPLET" --target="$TARGET" \
    --prefix="$PREFIX" --with-sysroot="$SYSROOT" \
    --disable-nls --disable-werror --disable-gdb --disable-sim --disable-multilib
log "Building and installing Binutils"
make -C "$BINUTILS_BUILD" -j"$JOBS" all-binutils all-gas all-ld
make -C "$BINUTILS_BUILD" install-binutils install-gas install-ld

GCC_ARGS=(
    --build="$BUILD_TRIPLET" --host="$BUILD_TRIPLET" --target="$TARGET"
    --prefix="$PREFIX" --with-sysroot="$SYSROOT"
    --with-as="$PREFIX/bin/$TARGET-as" --with-ld="$PREFIX/bin/$TARGET-ld"
    --disable-bootstrap --disable-multilib --disable-nls
    --disable-threads --disable-shared
)
if (( BOOTSTRAP_ONLY )); then
    GCC_BUILD="$BUILD_ROOT/gcc-bootstrap"
    GCC_ARGS+=(--enable-languages=c --without-headers)
else
    GCC_BUILD="$BUILD_ROOT/gcc-hosted"
    GCC_ARGS+=(--enable-languages=c,c++ --disable-libstdcxx-pch)
fi
configure_once "$GCC_BUILD" "$GCC_SRC" "${GCC_ARGS[@]}"

log "Building and installing the Linux-hosted GCC"
make -C "$GCC_BUILD" -j"$JOBS" all-gcc
make -C "$GCC_BUILD" install-gcc

if (( ! BOOTSTRAP_ONLY )); then
    log "Building target libgcc and static libstdc++"
    make -C "$GCC_BUILD" -j"$JOBS" all-target-libgcc
    make -C "$GCC_BUILD" install-target-libgcc
    make -C "$GCC_BUILD" -j"$JOBS" all-target-libstdc++-v3
    make -C "$GCC_BUILD" install-target-libstdc++-v3
fi

log "Verifying the cross toolchain"
CC="$PREFIX/bin/$TARGET-gcc"
CXX="$PREFIX/bin/$TARGET-g++"
[[ "$("$CC" -dumpmachine)" == "$TARGET" ]] || die "incorrect compiler target"
"$CC" --version
"$PREFIX/bin/$TARGET-ld" --version
smoke="$BUILD_ROOT/smoke"
mkdir -p "$smoke"
printf 'int main(void) { return 0; }\n' > "$smoke/main.c"
if (( BOOTSTRAP_ONLY )); then
    "$CC" -ffreestanding -c "$smoke/main.c" -o "$smoke/main.o"
    "$PREFIX/bin/$TARGET-readelf" -h "$smoke/main.o"
    log "Bootstrap complete. A hosted sysroot and target runtimes are still needed."
else
    # The project's SDK smoke test likewise passes gaia.ld explicitly.
    ldscript="$SYSROOT/usr/lib/gaia.ld"
    "$CC" -static -fno-pie -no-pie -Wl,-T,"$ldscript" "$smoke/main.c" -o "$smoke/main.elf"
    printf '#include <iostream>\nint main() { std::cout << "Gaia\\n"; return 0; }\n' > "$smoke/main.cpp"
    "$CXX" -static -fno-pie -no-pie -Wl,-T,"$ldscript" "$smoke/main.cpp" -o "$smoke/main-cxx.elf"
    "$PREFIX/bin/$TARGET-readelf" -h "$smoke/main.elf"
    "$PREFIX/bin/$TARGET-readelf" -h "$smoke/main-cxx.elf"
    log "Cross-compiled C and C++ ELF smoke tests. Boot testing in Gaia is separate."
fi

printf '\nToolchain: %s/bin\n' "$PREFIX"
printf 'Add to your Bash PATH:\n  export PATH="%s/bin:$PATH"\n' "$PREFIX"
printf 'Or for Fish:\n  fish_add_path "%s/bin"\n' "$PREFIX"
