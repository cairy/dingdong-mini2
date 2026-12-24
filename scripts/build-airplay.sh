#!/usr/bin/env bash
# Cross-build Shairport Sync (AirPlay 2 and/or classic AirPlay) for the
# DingDong mini2 (MediaTek MT8516, Yocto Linux 4.4, device glibc 2.24, aarch64).
# The iFLYOS SDK sysroot uses glibc 2.26, so that glibc runtime is bundled into
# the release and launched through its own loader by 90-airplay.sh.
#
# Outputs a self-contained bundle under dist/:
#   dist/stage/dingdong-airplay/
#   dist/dingdong-mini2-airplay-<mode>-<version>.tar.gz
#
# Intended to run on Ubuntu 22.04 (GitHub Actions) or any modern Linux host.
# Required host tools (Ubuntu 22.04 package names):
#   7z (p7zip-full), curl, tar, xz-utils, gcc/make (build-essential), cmake,
#   python3, autoconf, automake, libtool, pkg-config, m4, flex, bison,
#   gettext/autopoint, autoconf-archive, xxd, plistutil (libplist-utils).
set -euo pipefail

# ---------------------------------------------------------------- settings --
MODE="${MODE:-airplay2}"                 # airplay2 | classic
SDK_DIR="${SDK_DIR:-$HOME/sdk}"
WORK_DIR="${WORK_DIR:-$PWD/build}"
DIST_DIR="${DIST_DIR:-$PWD/dist}"
CACHE_DIR="${CACHE_DIR:-$HOME/.cache/dingdong}"
JOBS="${JOBS:-$(nproc)}"
SCRIPT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_DIR="$(cd -- "$SCRIPT_DIR/.." && pwd)"

TOOLCHAIN_URL="${TOOLCHAIN_URL:-https://cdn.iflyos.cn/docs/yocto_toolchain_7.3.7z}"
SHAIRPORT_VERSION="${SHAIRPORT_VERSION:-5.8.2}"
NQTPP_VERSION="${NQTPP_VERSION:-1.2.9}"
POPT_VERSION="${POPT_VERSION:-1.19}"
LIBCONFIG_VERSION="${LIBCONFIG_VERSION:-1.7.3}"
SOXR_VERSION="${SOXR_VERSION:-0.1.3}"
LIBSODIUM_VERSION="${LIBSODIUM_VERSION:-1.0.20}"
LIBPLIST_VERSION="${LIBPLIST_VERSION:-2.6.0}"
LIBGPGERROR_VERSION="${LIBGPGERROR_VERSION:-1.47}"
LIBGCRYPT_VERSION="${LIBGCRYPT_VERSION:-1.10.3}"

PREFIX=/usr/local
# The device-side install path from deploy/airplay/install.sh; binaries get an RPATH here.
DEVICE_LIBDIR="${DEVICE_LIBDIR:-/data/opt/shairport/lib}"

log()  { printf '\n\033[1m=== %s ===\033[0m\n' "$*"; }
warn() { printf 'WARNING: %s\n' "$*" >&2; }
die()  { printf 'ERROR: %s\n' "$*" >&2; exit 1; }

case "$MODE" in
  airplay2|classic) ;;
  *) die "MODE must be 'airplay2' or 'classic' (got: $MODE)" ;;
esac

for tool in 7z curl tar python3 gcc make cmake autoconf automake libtoolize \
            pkg-config m4 flex bison xxd plistutil; do
  command -v "$tool" >/dev/null 2>&1 || die "missing host tool: $tool"
done

mkdir -p "$WORK_DIR" "$DIST_DIR" "$CACHE_DIR"

# Download (with cache) ------------------------------------------------
# fetch <url> <dest-file>
# Resumable download: the iFLYOS CDN occasionally drops long transfers, so
# retry from the partial file (Range requests are supported by the CDN).
fetch() {
  local url="$1" dest="$2"
  if [ -s "$dest" ]; then
    return 0
  fi
  mkdir -p "$(dirname "$dest")"
  echo "Downloading $url" >&2
  local attempt rc bytes resume
  for attempt in 1 2 3 4 5 6 7 8; do
    resume=()
    [ -s "$dest.part" ] && resume=(-C -)
    rc=0
    curl -fsSL --no-progress-meter --connect-timeout 20 -m 1200 \
      --speed-time 120 --speed-limit 1024 "${resume[@]}" -o "$dest.part" "$url" || rc=$?
    if [ "$rc" -eq 0 ]; then
      mv "$dest.part" "$dest"
      return 0
    fi
    if [ -f "$dest.part" ]; then bytes=$(wc -c < "$dest.part" | tr -d ' '); else bytes=0; fi
    echo "Download attempt $attempt/8 failed (curl exit $rc, $bytes bytes so far); retrying..." >&2
    sleep 5
  done
  echo "ERROR: failed to download $url after 8 attempts" >&2
  return 1
}

# Download + extract to $WORK_DIR/src/<name> (strips top-level directory).
# extract_src <name> <url> <archive-filename>
extract_src() {
  local name="$1" url="$2" archive="$CACHE_DIR/$3"
  local dir="$WORK_DIR/src/$name"
  fetch "$url" "$archive"
  if [ ! -f "$dir/.extracted" ]; then
    rm -rf "$dir"
    mkdir -p "$dir"
    tar -xf "$archive" -C "$dir" --strip-components=1
    touch "$dir/.extracted"
  fi
  echo "$dir"
}

# Install the iFLYOS Yocto SDK if it is not already present ------------
if [ ! -f "$SDK_DIR/environment-setup-aarch64-poky-linux" ]; then
  log "Installing iFLYOS Yocto toolchain into $SDK_DIR"
  TOOLCHAIN_7Z="$CACHE_DIR/yocto_toolchain_7.3.7z"
  fetch "$TOOLCHAIN_URL" "$TOOLCHAIN_7Z"
  tmpdir="$(mktemp -d)"
  trap 'rm -rf "$tmpdir"' EXIT
  7z x -y -o"$tmpdir" "$TOOLCHAIN_7Z" >/dev/null
  sdk_sh="$tmpdir/oecore-x86_64-aarch64-toolchain-nodistro.0.sh"
  [ -f "$sdk_sh" ] || die "SDK installer not found inside 7z archive"
  # 7z does not restore Unix permission bits; the installer re-execs itself
  # via /usr/bin/env, which requires the executable bit.
  chmod 755 "$sdk_sh"
  mkdir -p "$SDK_DIR"
  install_log="$WORK_DIR/sdk-install.log"
  if ! (cd "$tmpdir" && sh "$sdk_sh" -y -d "$SDK_DIR" >"$install_log" 2>&1); then
    tail -n 60 "$install_log" >&2 || true
    die "toolchain installation failed (see $install_log)"
  fi
  rm -rf "$tmpdir"
  trap - EXIT
fi

# Cross-compilation environment ----------------------------------------
# shellcheck disable=SC1091
unset LD_LIBRARY_PATH || true
set +u
. "$SDK_DIR/environment-setup-aarch64-poky-linux"
set -u

[ -n "${SDKTARGETSYSROOT:-}" ] || die "SDKTARGETSYSROOT not set by SDK environment"
SYSROOT="$SDKTARGETSYSROOT"
LOCAL="$SYSROOT$PREFIX"
TARGET_HOST="${TARGET_PREFIX%-}"

# The SDK prepends its own (old) autoconf/automake/pkg-config to PATH. Put the
# host tools first and keep the SDK native tools available at the end so the
# triplet-prefixed cross compiler and binutils are still found by name.
SDK_NATIVE="$SDK_DIR/sysroots/x86_64-oesdk-linux"
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin:$SDK_NATIVE/usr/bin:$SDK_NATIVE/usr/bin/aarch64-poky-linux"

CROSS_GCC="$(command -v "${TARGET_PREFIX}gcc" || true)"
CROSS_READELF="$(command -v "${TARGET_PREFIX}readelf" || true)"
CROSS_STRIP="$(command -v "${TARGET_PREFIX}strip" || true)"
[ -x "$CROSS_GCC" ] || die "cross gcc not found in PATH"
[ -x "$CROSS_READELF" ] || die "cross readelf not found in PATH"
[ -x "$CROSS_STRIP" ] || die "cross strip not found in PATH"

# CC/CXX/AR/RANLIB/STRIP from environment-setup already include
# --sysroot/$SYSROOT and the MT8516 cpu tuning. Rebuild the flags so every
# package links with the right search paths and a device-side RPATH.
export CC="$(command -v "${TARGET_PREFIX}gcc") -mcpu=cortex-a72.cortex-a53+crypto -mtune=cortex-a72.cortex-a53 --sysroot=$SYSROOT"
export CXX="$(command -v "${TARGET_PREFIX}g++") -mcpu=cortex-a72.cortex-a53+crypto -mtune=cortex-a72.cortex-a53 --sysroot=$SYSROOT"
export CC_FOR_BUILD=/usr/bin/gcc
export CFLAGS="-O2 -pipe"
export CXXFLAGS="-O2 -pipe"
export CPPFLAGS="-I$LOCAL/include"
export LDFLAGS="-Wl,-O1 -Wl,--hash-style=gnu -Wl,--as-needed -Wl,--disable-new-dtags -Wl,-rpath,$DEVICE_LIBDIR -Wl,-rpath-link,$LOCAL/lib -Wl,-rpath-link,$SYSROOT/usr/lib64 -Wl,-rpath-link,$SYSROOT/lib64 -L$LOCAL/lib -L$SYSROOT/usr/lib64 -L$SYSROOT/lib64 -L$SYSROOT/usr/lib -L$SYSROOT/lib"
export PKG_CONFIG_SYSROOT_DIR="$SYSROOT"
export PKG_CONFIG_LIBDIR="$LOCAL/lib/pkgconfig:$SYSROOT/usr/lib64/pkgconfig:$SYSROOT/usr/share/pkgconfig"
unset PKG_CONFIG_PATH || true

CROSS_CPU_FLAGS="-mcpu=cortex-a72.cortex-a53+crypto -mtune=cortex-a72.cortex-a53"

log "Build configuration"
echo "MODE=$MODE"
echo "SDK_DIR=$SDK_DIR"
echo "SYSROOT=$SYSROOT"
echo "TARGET_HOST=$TARGET_HOST"
echo "CROSS_GCC=$CROSS_GCC"
"$CROSS_GCC" --version | head -n 1
echo "JOBS=$JOBS"

mkdir -p "$WORK_DIR/src" "$WORK_DIR/build" "$WORK_DIR/logs"

# ------------------------------------------------------------------ deps --
# Install all libraries into $SYSROOT/usr/local (shared libraries, bundled
# into the final tarball; nothing is installed on the build host).

build_popt() {
  log "Building popt $POPT_VERSION"
  local dir; dir="$(extract_src popt \
    "https://github.com/rpm-software-management/popt/archive/refs/tags/popt-${POPT_VERSION}-release.tar.gz" \
    "popt-${POPT_VERSION}.tar.gz")"
  cd "$dir"
  [ -x configure ] || ./autogen.sh
  ./configure --host="$TARGET_HOST" --prefix="$PREFIX" --libdir="$PREFIX/lib" \
    --disable-static --disable-nls >"$WORK_DIR/logs/popt-config.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/popt-config.log"; die "popt configure failed"; }
  make -j"$JOBS" >"$WORK_DIR/logs/popt-build.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/popt-build.log"; die "popt build failed"; }
  make install DESTDIR="$SYSROOT" >/dev/null
}

build_libconfig() {
  log "Building libconfig $LIBCONFIG_VERSION"
  local dir; dir="$(extract_src libconfig \
    "https://github.com/hyperrealm/libconfig/archive/refs/tags/v${LIBCONFIG_VERSION}.tar.gz" \
    "libconfig-${LIBCONFIG_VERSION}.tar.gz")"
  cd "$dir"
  [ -x configure ] || autoreconf -fi >"$WORK_DIR/logs/libconfig-autoreconf.log" 2>&1
  ./configure --host="$TARGET_HOST" --prefix="$PREFIX" --libdir="$PREFIX/lib" \
    --disable-static --disable-cxx --disable-doc --disable-examples --disable-tests \
    >"$WORK_DIR/logs/libconfig-config.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/libconfig-config.log"; die "libconfig configure failed"; }
  make -j"$JOBS" >"$WORK_DIR/logs/libconfig-build.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/libconfig-build.log"; die "libconfig build failed"; }
  make install DESTDIR="$SYSROOT" >/dev/null
}

build_soxr() {
  log "Building libsoxr $SOXR_VERSION"
  local dir; dir="$(extract_src soxr \
    "https://github.com/chirlu/soxr/archive/refs/tags/${SOXR_VERSION}.tar.gz" \
    "soxr-${SOXR_VERSION}.tar.gz")"
  local bdir="$WORK_DIR/build/soxr"
  rm -rf "$bdir"
  cmake -S "$dir" -B "$bdir" \
    -DCMAKE_SYSTEM_NAME=Linux \
    -DCMAKE_SYSTEM_PROCESSOR=aarch64 \
    -DCMAKE_SYSROOT="$SYSROOT" \
    -DCMAKE_C_COMPILER="$CROSS_GCC" \
    -DCMAKE_C_FLAGS="-O2 $CROSS_CPU_FLAGS" \
    -DCMAKE_SHARED_LINKER_FLAGS="$LDFLAGS" \
    -DCMAKE_EXE_LINKER_FLAGS="$LDFLAGS" \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DCMAKE_INSTALL_LIBDIR=lib \
    -DBUILD_SHARED_LIBS=ON \
    -DBUILD_TESTS=OFF \
    -DBUILD_EXAMPLES=OFF \
    -DWITH_OPENMP=OFF \
    -DWITH_LSR_BINDINGS=OFF \
    >"$WORK_DIR/logs/soxr-config.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/soxr-config.log"; die "soxr cmake configure failed"; }
  cmake --build "$bdir" -j "$JOBS" >"$WORK_DIR/logs/soxr-build.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/soxr-build.log"; die "soxr build failed"; }
  DESTDIR="$SYSROOT" cmake --install "$bdir" >/dev/null
}

build_libsodium() {
  log "Building libsodium $LIBSODIUM_VERSION"
  local dir; dir="$(extract_src libsodium \
    "https://github.com/jedisct1/libsodium/releases/download/${LIBSODIUM_VERSION}-RELEASE/libsodium-${LIBSODIUM_VERSION}.tar.gz" \
    "libsodium-${LIBSODIUM_VERSION}.tar.gz")"
  cd "$dir"
  [ -x configure ] || ./configure
  ./configure --host="$TARGET_HOST" --prefix="$PREFIX" --libdir="$PREFIX/lib" \
    --disable-static >"$WORK_DIR/logs/libsodium-config.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/libsodium-config.log"; die "libsodium configure failed"; }
  make -j"$JOBS" >"$WORK_DIR/logs/libsodium-build.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/libsodium-build.log"; die "libsodium build failed"; }
  make install DESTDIR="$SYSROOT" >/dev/null
}

build_libplist() {
  log "Building libplist $LIBPLIST_VERSION"
  local dir; dir="$(extract_src libplist \
    "https://github.com/libimobiledevice/libplist/releases/download/${LIBPLIST_VERSION}/libplist-${LIBPLIST_VERSION}.tar.bz2" \
    "libplist-${LIBPLIST_VERSION}.tar.bz2")"
  cd "$dir"
  ./configure --host="$TARGET_HOST" --prefix="$PREFIX" --libdir="$PREFIX/lib" \
    --disable-static --without-cython --without-tests --without-fuzzers --without-sanitizers \
    >"$WORK_DIR/logs/libplist-config.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/libplist-config.log"; die "libplist configure failed"; }
  make -j"$JOBS" >"$WORK_DIR/logs/libplist-build.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/libplist-build.log"; die "libplist build failed"; }
  make install DESTDIR="$SYSROOT" >/dev/null
}

build_libgpg_error() {
  log "Building libgpg-error $LIBGPGERROR_VERSION"
  local dir; dir="$(extract_src libgpg-error \
    "https://gnupg.org/ftp/gcrypt/libgpg-error/libgpg-error-${LIBGPGERROR_VERSION}.tar.bz2" \
    "libgpg-error-${LIBGPGERROR_VERSION}.tar.bz2")"
  cd "$dir"
  ./configure --host="$TARGET_HOST" --prefix="$PREFIX" --libdir="$PREFIX/lib" \
    --disable-static --disable-doc --disable-languages --disable-nls --disable-tests \
    >"$WORK_DIR/logs/libgpg-error-config.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/libgpg-error-config.log"; die "libgpg-error configure failed"; }
  make -j"$JOBS" >"$WORK_DIR/logs/libgpg-error-build.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/libgpg-error-build.log"; die "libgpg-error build failed"; }
  make install DESTDIR="$SYSROOT" >/dev/null
}

build_libgcrypt() {
  log "Building libgcrypt $LIBGCRYPT_VERSION"
  local dir; dir="$(extract_src libgcrypt \
    "https://gnupg.org/ftp/gcrypt/libgcrypt/libgcrypt-${LIBGCRYPT_VERSION}.tar.bz2" \
    "libgcrypt-${LIBGCRYPT_VERSION}.tar.bz2")"
  cd "$dir"
  # Make libgcrypt's AM_PATH_GPG_ERROR find the just-installed gpgrt-config
  # (gpg-error-config.in has non-relocatable /usr/local paths, gpgrt-config is
  # relocatable and honours PKG_CONFIG_SYSROOT_DIR).
  (
    export PATH="$LOCAL/bin:$PATH"
    export GPGRT_CONFIG="$LOCAL/bin/gpgrt-config"
    ./configure --host="$TARGET_HOST" --prefix="$PREFIX" --libdir="$PREFIX/lib" \
      --disable-static --disable-doc \
      >"$WORK_DIR/logs/libgcrypt-config.log" 2>&1 \
      || { tail -n 40 "$WORK_DIR/logs/libgcrypt-config.log"; die "libgcrypt configure failed"; }
    make -j"$JOBS" >"$WORK_DIR/logs/libgcrypt-build.log" 2>&1 \
      || { tail -n 40 "$WORK_DIR/logs/libgcrypt-build.log"; die "libgcrypt build failed"; }
    make install DESTDIR="$SYSROOT" >/dev/null
  )
}

build_nqptp() {
  log "Building NQPTP $NQTPP_VERSION"
  local dir; dir="$(extract_src nqptp \
    "https://github.com/mikebrady/nqptp/archive/refs/tags/${NQTPP_VERSION}.tar.gz" \
    "nqptp-${NQTPP_VERSION}.tar.gz")"
  cd "$dir"
  [ -x configure ] || autoreconf -fi >"$WORK_DIR/logs/nqptp-autoreconf.log" 2>&1
  ./configure --host="$TARGET_HOST" --prefix="$PREFIX" --libdir="$PREFIX/lib" \
    >"$WORK_DIR/logs/nqptp-config.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/nqptp-config.log"; die "nqptp configure failed"; }
  make -j"$JOBS" >"$WORK_DIR/logs/nqptp-build.log" 2>&1 \
    || { tail -n 40 "$WORK_DIR/logs/nqptp-build.log"; die "nqptp build failed"; }
  make install DESTDIR="$SYSROOT" >/dev/null
}

build_popt
build_libconfig
build_soxr

if [ "$MODE" = "airplay2" ]; then
  build_libsodium
  build_libplist
  build_libgpg_error
  build_libgcrypt
fi

# --------------------------------------------------------- shairport-sync --
log "Building Shairport Sync $SHAIRPORT_VERSION ($MODE)"
SRC_DIR="$(extract_src shairport-sync \
  "https://github.com/mikebrady/shairport-sync/archive/refs/tags/${SHAIRPORT_VERSION}.tar.gz" \
  "shairport-sync-${SHAIRPORT_VERSION}.tar.gz")"
cd "$SRC_DIR"

# Upstream tinysvcmdns encodes TXT strings with create_label(), which rejects
# anything longer than 63 bytes. AirPlay 2 advertises pk=<64 hex chars>
# (67-byte TXT string), leaving a NULL txt pointer and crashing the announcer.
# Use a TXT-specific encoder honoring the DNS 255-byte character-string limit.
python3 - "$SRC_DIR/mdns/tinysvcmdns/tinysvcmdns.c" <<'PY'
import sys
p = sys.argv[1]
s = open(p, encoding="utf-8").read()
if "SHAIRPORT_INTERNAL_TXT_CHARSTRING" not in s:
    old = '''void rr_add_txt(struct rr_entry *rr_txt, const char *txt) {
  struct rr_data_txt *txt_rec;
  assert(rr_txt->type == RR_TXT);

  txt_rec = &rr_txt->data.TXT;

  // is current data filled?
  if (txt_rec->txt == NULL) {
    txt_rec->txt = create_label(txt);
    return;
  }
'''
    new = '''// SHAIRPORT_INTERNAL_TXT_CHARSTRING: TXT strings may be up to 255 bytes
// (RFC 1035 character-string), unlike DNS labels limited to 63.
static uint8_t *create_txt_charstring(const char *txt) {
  size_t len = strlen(txt);
  if (len > 255)
    len = 255;
  uint8_t *s = malloc(len + 2);
  if (s == NULL)
    die("can not allocate memory for TXT string in tinysvcmdns");
  s[0] = (uint8_t)len;
  memcpy(s + 1, txt, len);
  s[len + 1] = '\\0';
  return s;
}

void rr_add_txt(struct rr_entry *rr_txt, const char *txt) {
  struct rr_data_txt *txt_rec;
  assert(rr_txt->type == RR_TXT);

  txt_rec = &rr_txt->data.TXT;

  // is current data filled?
  if (txt_rec->txt == NULL) {
    txt_rec->txt = create_txt_charstring(txt);
    return;
  }
'''
    assert old in s, "tinysvcmdns.c rr_add_txt layout changed"
    s = s.replace(old, new, 1)
    tail = '''  txt_rec = txt_rec->next;
  txt_rec->txt = create_label(txt);
  txt_rec->next = NULL;
}'''
    tail_new = '''  txt_rec = txt_rec->next;
  txt_rec->txt = create_txt_charstring(txt);
  txt_rec->next = NULL;
}'''
    assert tail in s, "tinysvcmdns.c rr_add_txt tail layout changed"
    s = s.replace(tail, tail_new, 1)
    open(p, "w", encoding="utf-8").write(s)
PY

# Device EQ + device-side volume, inside the float DSP stage.
#
# The stock "loudness" filter is a volume-tracking bell at 10 Hz, which barely
# does anything on this speaker. Measured loudspeaker response is roughly
# 10 dB down below 300 Hz, so replace it with a fixed +6 dB RBJ low-shelf at
# 250 Hz (with -3 dB make-up gain in loudness_process_blocks for headroom).
#
# The same stage also multiplies in a device-side volume from
# /data/opt/shairport/run/volume.level (0 = mute, 1..12 = -22..0 dB), written
# by ringvol when the physical volume keys are pressed.
python3 - "$SRC_DIR/loudness.c" <<'PY'
import re
import sys

p = sys.argv[1]
s = open(p, encoding="utf-8").read()
if "DINGDONG_EQ_DEVICE_VOLUME" not in s:
    inc_old = "#include <math.h>\n"
    inc_new = "#include <math.h>\n#include <stdio.h>\n#include <fcntl.h>\n#include <string.h>\n#include <time.h>\n#include <unistd.h>\n"
    if inc_new not in s:
        assert inc_old in s, "loudness.c includes layout changed"
        s = s.replace(inc_old, inc_new, 1)

    new_fn = """void _loudness_set_volume(loudness_processor_static *p, float volume,
                          unsigned int sample_rate) {
  // DINGDONG_EQ_DEVICE_VOLUME: fixed +6 dB low shelf below 250 Hz for the
  // small mono speaker (measured response is ~10 dB down below 300 Hz).
  // RBJ Audio EQ Cookbook low-shelf biquad, Q = 0.707.
  (void)volume;
  const float gain_db = 6.0f;
  const float Fc = 250.0f;
  const float Q = 0.7071f;
  float Fs = (float)sample_rate;
  float A, w0, cos_w0, sin_w0, alpha, sqrt_A2alpha;
  float b0, b1, b2, a0, a1, a2;

  if (sample_rate == 0) {
    p->a0 = 1.0f;
    p->a1 = 0.0f;
    p->a2 = 0.0f;
    p->b1 = 0.0f;
    p->b2 = 0.0f;
    return;
  }

  A = powf(10.0f, gain_db / 40.0f);
  w0 = 2.0f * (float)M_PI * Fc / Fs;
  cos_w0 = cosf(w0);
  sin_w0 = sinf(w0);
  alpha = sin_w0 / (2.0f * Q);
  sqrt_A2alpha = 2.0f * sqrtf(A) * alpha;

  b0 = A * ((A + 1.0f) - (A - 1.0f) * cos_w0 + sqrt_A2alpha);
  b1 = 2.0f * A * ((A - 1.0f) - (A + 1.0f) * cos_w0);
  b2 = A * ((A + 1.0f) - (A - 1.0f) * cos_w0 - sqrt_A2alpha);
  a0 = (A + 1.0f) + (A - 1.0f) * cos_w0 + sqrt_A2alpha;
  a1 = -2.0f * ((A - 1.0f) + (A + 1.0f) * cos_w0);
  a2 = (A + 1.0f) + (A - 1.0f) * cos_w0 - sqrt_A2alpha;

  p->a0 = b0 / a0;
  p->a1 = b1 / a0;
  p->a2 = b2 / a0;
  p->b1 = a1 / a0;
  p->b2 = a2 / a0;
  debug(2, "DINGDONG low shelf %.1f dB @ %.0f Hz (Fs %u)", gain_db, Fc, sample_rate);
}
"""
    fn_re = re.compile(
        r"void _loudness_set_volume\(loudness_processor_static \*p, float volume, unsigned int sample_rate\) \{.*?\n\}\n",
        re.S,
    )
    m = fn_re.search(s)
    assert m, "loudness.c set_volume function layout changed"
    s = s[: m.start()] + new_fn + s[m.end() :]

    anchor = "static loudness_processor_static lps = {0.0, 0.0, 0.0, 0.0, 0.0};\n"
    helper = anchor + """
// DINGDONG_EQ_DEVICE_VOLUME: level file written by ringvol.
#define DINGDONG_VOLUME_FILE "/data/opt/shairport/run/volume.level"
#define DINGDONG_VOLUME_MAX 12

// 0 = mute, 1..12 = -22..0 dB in 2 dB steps.
static float ddingdong_device_volume_gain(void) {
  static uint64_t last_check_ns = 0;
  static float cached_gain = 1.0f;
  uint64_t now_ns = get_absolute_time_in_ns();

  if ((now_ns - last_check_ns) >= 80000000ULL) {
    int level = DINGDONG_VOLUME_MAX;
    FILE *f;
    last_check_ns = now_ns;
    f = fopen(DINGDONG_VOLUME_FILE, "r");
    if (f != NULL) {
      if (fscanf(f, "%d", &level) != 1)
        level = DINGDONG_VOLUME_MAX;
      fclose(f);
    }
    if (level <= 0) {
      cached_gain = 0.0f;
    } else {
      if (level > DINGDONG_VOLUME_MAX)
        level = DINGDONG_VOLUME_MAX;
      cached_gain = powf(10.0f, -2.0f * (float)(DINGDONG_VOLUME_MAX - level) / 20.0f);
    }
  }
  return cached_gain;
}

// DINGDONG_AUDIO_METER: 3-band audio energy for the ring's music-reactive
// mode. Written to tmpfs at ~20 Hz as 8 bytes: bass, mid, high (0..100),
// pad, then little-endian uint32 realtime milliseconds for freshness.
#define DINGDONG_METER_FILE "/tmp/dingdong.audio.meter"
#define DINGDONG_METER_PERIOD_NS 50000000ULL

static int dd_meter_fd = -1;
static uint64_t dd_meter_last_ns = 0;
static double dd_meter_e[3];
static uint32_t dd_meter_samples = 0;
static float dd_meter_lp_bass = 0.0f;
static float dd_meter_lp_mid = 0.0f;

static void dd_meter_update(const float *fbufs, unsigned int frames) {
  unsigned int i;
  float a_bass = 1.0f - expf(-2.0f * (float)M_PI * 180.0f / 44100.0f);
  float a_mid = 1.0f - expf(-2.0f * (float)M_PI * 1200.0f / 44100.0f);
  uint64_t now_ns = get_absolute_time_in_ns();
  // Meter the unattenuated DSP input: if the AirPlay or device volume is
  // turned down, post-volume energy collapses and the ring stops moving.
  const float scale = 1.0f / 2147483648.0f;

  if (dd_meter_last_ns == 0)
    dd_meter_last_ns = now_ns;
  for (i = 0; i < frames; i++) {
    float x = fbufs[i] * scale;
    float bass, mid, high;
    if (x > 4.0f)
      x = 4.0f;
    if (x < -4.0f)
      x = -4.0f;
    dd_meter_lp_bass += a_bass * (x - dd_meter_lp_bass);
    dd_meter_lp_mid += a_mid * (x - dd_meter_lp_mid);
    bass = dd_meter_lp_bass;
    mid = dd_meter_lp_mid - dd_meter_lp_bass;
    high = x - dd_meter_lp_mid;
    dd_meter_e[0] += (double)bass * bass;
    dd_meter_e[1] += (double)mid * mid;
    dd_meter_e[2] += (double)high * high;
    dd_meter_samples++;
  }
  if (now_ns - dd_meter_last_ns >= DINGDONG_METER_PERIOD_NS &&
      dd_meter_samples > 0) {
    unsigned char out[8];
    static const double boost[3] = { 1.6, 1.2, 2.0 };
    struct timespec rt;
    uint32_t ms;
    int b;
    for (b = 0; b < 3; b++) {
      double rms = sqrt(dd_meter_e[b] / (double)dd_meter_samples) * boost[b];
      double db = 20.0 * log10(rms + 1e-9);
      double pct = (db + 50.0) / 42.0 * 100.0;
      if (pct < 0.0)
        pct = 0.0;
      if (pct > 100.0)
        pct = 100.0;
      out[b] = (unsigned char)(pct + 0.5);
    }
    out[3] = 0;
    clock_gettime(CLOCK_REALTIME, &rt);
    ms = (uint32_t)((uint64_t)rt.tv_sec * 1000ULL +
                    (uint64_t)rt.tv_nsec / 1000000ULL);
    memcpy(out + 4, &ms, 4);
    if (dd_meter_fd < 0)
      dd_meter_fd = open(DINGDONG_METER_FILE, O_WRONLY | O_CREAT, 0644);
    if (dd_meter_fd >= 0)
      (void)pwrite(dd_meter_fd, out, sizeof(out), 0);
    dd_meter_e[0] = dd_meter_e[1] = dd_meter_e[2] = 0.0;
    dd_meter_samples = 0;
    dd_meter_last_ns = now_ns;
  }
}
"""
    if "DINGDONG_VOLUME_FILE" not in s:
        assert anchor in s, "loudness.c lps declaration layout changed"
        s = s.replace(anchor, helper, 1)

    ret_old = """  p->i2 = p->i1;
  p->i1 = i0;

  return o0;
}"""
    ret_new = """  p->i2 = p->i1;
  p->i1 = i0;

  // Avoid wrap-around on loud peaks with the +6 dB shelf.
  if (o0 > 2147483000.0f)
    o0 = 2147483000.0f;
  if (o0 < -2147483000.0f)
    o0 = -2147483000.0f;
  return o0;
}"""
    assert ret_old in s, "loudness.c process tail layout changed"
    s = s.replace(ret_old, ret_new, 1)

    blocks_old = """void loudness_process_blocks(float *fbufs, unsigned int channel_length,
                             unsigned int number_of_channels, float gain) {
  unsigned int channel_number, sample_index;
  float *sample_pointer = fbufs;
  for (channel_number = 0; channel_number < number_of_channels; channel_number++) {
    for (sample_index = 0; sample_index < channel_length; sample_index++) {
      *sample_pointer = loudness_process(&loudness_filters[channel_number], *sample_pointer * gain);
      sample_pointer++;
    }
  }
}"""
    blocks_new = """void loudness_process_blocks(float *fbufs, unsigned int channel_length,
                             unsigned int number_of_channels, float gain) {
  unsigned int channel_number, sample_index;
  float *sample_pointer = fbufs;
  // -3 dB make-up keeps the +6 dB low shelf from clipping; device volume
  // from ringvol multiplies in on top of the AirPlay volume (gain).
  float total_gain = gain * ddingdong_device_volume_gain() * 0.7079458f;
  // fbufs is planar here, so the first channel holds all frames contiguously.
  dd_meter_update(fbufs, channel_length);
  for (channel_number = 0; channel_number < number_of_channels; channel_number++) {
    for (sample_index = 0; sample_index < channel_length; sample_index++) {
      *sample_pointer = loudness_process(&loudness_filters[channel_number],
                                         *sample_pointer * total_gain);
      sample_pointer++;
    }
  }
}"""
    assert blocks_old in s, "loudness.c process_blocks layout changed"
    s = s.replace(blocks_old, blocks_new, 1)

    open(p, "w", encoding="utf-8").write(s)
PY

# DINGDONG_SOFT_FADE / DINGDONG_AP2_PAUSE_FLUSH: two fixes for AirPlay 2
# pause/resume on this speaker:
#  1. The AirPlay 2 buffered-audio thread blocks reading the next network
#     block while paused, so its own "Play stopped" reset never runs and up
#     to ~0.85 s of decoded audio keeps playing. Flush the player/backend
#     directly from the RTSP pause handler so pause takes effect immediately.
#  2. Dropping a running ALSA stream mid-waveform (pause, close, underrun)
#     gives an audible "pop"; starting it again gives another. In audio_alsa.c
#     rewrite the unplayed tail of the ALSA ring with a short ramp to zero
#     before dropping, and ramp the first frames after a flush/open up from
#     zero. Only the tail is rewritten (one period is kept queued) so the
#     PCM can never underrun while rewinding; the ramp then plays at the end
#     of that period, and the drop happens once the output is already silent.
python3 - "$SRC_DIR/audio_alsa.c" "$SRC_DIR/rtsp.c" <<'PY'
import sys

alsa_p = sys.argv[1]
rtsp_p = sys.argv[2]

s = open(alsa_p, encoding="utf-8").read()
if "DINGDONG_SOFT_FADE" not in s:
    if "#include <time.h>" not in s:
        inc_anchor = "#include <stdio.h>\n"
        assert inc_anchor in s, "audio_alsa.c includes layout changed"
        s = s.replace(inc_anchor, inc_anchor + "#include <time.h>\n", 1)
    helper_anchor = "static int do_play(void *buf, int samples) {\n"
    helper = r'''// DINGDONG_SOFT_FADE: ramp to/from silence so cutting a running waveform
// (pause, close, underrun) does not produce an audible pop.
#define DD_FADE_HIST_FRAMES 32768
#define DD_FADE_MS 18
// DINGDONG_AMP_SEQ: the external speaker amp is enabled through the accdet
// switch node. The codec's DAPM output stage powers up/down on every PCM
// start/stop and makes an audible "pop" if the amp is on at that moment.
// Keep the amp muted while the codec powers up, unmute it once the stream is
// running and the codec transient (~20 ms, measured) has decayed, and mute it
// again on silence before dropping the PCM.
#define DD_AMP_SWITCH "/sys/class/accdet/accdet/switch_attrs/switch_control"
#define DD_AMP_SETTLE_MS 35
// DINGDONG_MUTE_RAMP: local mute from the moon key via a flag file. Fade the
// output to zero, switch the amp off after the queued audio has drained, and
// fade back in when the flag disappears.
#define DD_MUTE_FILE "/data/opt/shairport/run/muted"
#define DD_MUTE_RAMP_MS 25
static int dd_mute_target = 1; // 1 audible, 0 muted
static int dd_mute_gain_q16 = 65536;
static uint64_t dd_mute_next_check_ms = 0;
static uint64_t dd_mute_amp_off_at_ms = 0;
static int dd_mute_amp_off_pending = 0;
static int dd_amp_is_on = -1;
static int dd_amp_pending_on = 0;
static int dd_amp_stream_started = 0;
static uint64_t dd_amp_not_before_ms = 0;

static uint64_t dd_amp_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void dd_amp_set(int on) {
  FILE *f = fopen(DD_AMP_SWITCH, "w");
  if (f != NULL) {
    fputs(on ? "1" : "0", f);
    fclose(f);
    dd_amp_is_on = on;
    debug(1, "alsa: dingdong amp: %s.", on ? "on" : "off");
  } else {
    dd_amp_is_on = -1;
    debug(1, "alsa: dingdong amp: cannot open %s for %s.", DD_AMP_SWITCH,
          on ? "on" : "off");
  }
}

static void dd_amp_force_off(void) {
  dd_amp_pending_on = 0;
  dd_amp_stream_started = 0;
  dd_mute_amp_off_pending = 0;
  if (dd_amp_is_on != 0)
    dd_amp_set(0);
}

static void dd_amp_mute_before_drop(void) {
  int was_on = (dd_amp_is_on != 0);
  dd_amp_pending_on = 0;
  dd_amp_stream_started = 0;
  dd_mute_amp_off_pending = 0;
  if (was_on) {
    dd_amp_set(0);
    usleep(20000); // let the amp shut down before DAPM powers the codec down
  }
}

static void dd_amp_maybe_enable(void) {
  if (dd_amp_pending_on != 0) {
    if (dd_amp_now_ms() >= dd_amp_not_before_ms) {
      dd_amp_pending_on = 0;
      dd_amp_set(1);
    }
  }
}

static void dd_amp_note_written(void) {
  if (dd_mute_target == 0)
    return;
  if ((dd_amp_stream_started == 0) && (alsa_handle != NULL) &&
      (snd_pcm_state(alsa_handle) == SND_PCM_STATE_RUNNING)) {
    dd_amp_stream_started = 1;
    dd_amp_pending_on = 1;
    dd_amp_not_before_ms = dd_amp_now_ms() + DD_AMP_SETTLE_MS;
    debug(1, "alsa: dingdong amp: stream running, enabling amp in %d ms.",
          DD_AMP_SETTLE_MS);
  }
}

static void dd_mute_reset(void) {
  dd_mute_target = 1;
  dd_mute_gain_q16 = 65536;
  dd_mute_amp_off_pending = 0;
  dd_mute_next_check_ms = 0;
}

static int16_t dd_fade_hist[DD_FADE_HIST_FRAMES * 2]; // S16_LE stereo frames
static uint64_t dd_fade_written = 0;
static int dd_fade_hist_frames = 0;
static int dd_fade_in_remaining = 0;

static int dd_fade_format_ok(void) {
  return (current_encoded_output_format != 0) &&
         (FORMAT_FROM_ENCODED_FORMAT(current_encoded_output_format) == SPS_FORMAT_S16_LE) &&
         (CHANNELS_FROM_ENCODED_FORMAT(current_encoded_output_format) == 2);
}

static int dd_fade_total_in(void) {
  unsigned int rate = RATE_FROM_ENCODED_FORMAT(current_encoded_output_format);
  int total = (int)(((uint64_t)rate * DD_FADE_MS) / 1000);
  if (total < 16)
    total = 16;
  return total;
}

static void dd_fade_reset_history(void) {
  dd_fade_written = 0;
  dd_fade_hist_frames = 0;
}

static void dd_fade_arm_in(void) {
  if (dd_fade_format_ok()) {
    dd_fade_in_remaining = dd_fade_total_in();
    debug(1, "alsa: dingdong fade: fade-in armed (%d frames).", dd_fade_in_remaining);
  } else {
    debug(1, "alsa: dingdong fade: fade-in not armed (unsupported format).");
  }
}

static void dd_fade_record(const void *buf, int frames) {
  const int16_t *src = (const int16_t *)buf;
  int i;
  if (!dd_fade_format_ok() || (frames <= 0))
    return;
  if (frames > DD_FADE_HIST_FRAMES) {
    src += (frames - DD_FADE_HIST_FRAMES) * 2;
    dd_fade_written += (uint64_t)(frames - DD_FADE_HIST_FRAMES);
    frames = DD_FADE_HIST_FRAMES;
  }
  for (i = 0; i < frames; i++) {
    uint64_t pos = (dd_fade_written + (uint64_t)i) % DD_FADE_HIST_FRAMES;
    dd_fade_hist[pos * 2] = src[i * 2];
    dd_fade_hist[pos * 2 + 1] = src[i * 2 + 1];
  }
  dd_fade_written += (uint64_t)frames;
  dd_fade_hist_frames += frames;
  if (dd_fade_hist_frames > DD_FADE_HIST_FRAMES)
    dd_fade_hist_frames = DD_FADE_HIST_FRAMES;
}

static void dd_fade_apply_in(void *buf, int frames) {
  int16_t *p = (int16_t *)buf;
  int i, total;
  if ((dd_fade_in_remaining <= 0) || !dd_fade_format_ok() || (frames <= 0))
    return;
  total = dd_fade_total_in();
  for (i = 0; i < frames; i++) {
    int done;
    int64_t gain, l, r;
    if ((p[i * 2] > -5) && (p[i * 2] < 5) && (p[i * 2 + 1] > -5) && (p[i * 2 + 1] < 5))
      continue; // leave leading silence out of the fade-in budget
    done = total - dd_fade_in_remaining;
    gain = (((int64_t)(done + 1)) << 16) / total;
    if (gain > 65536)
      gain = 65536;
    l = ((int64_t)p[i * 2] * gain) >> 16;
    r = ((int64_t)p[i * 2 + 1] * gain) >> 16;
    p[i * 2] = (int16_t)l;
    p[i * 2 + 1] = (int16_t)r;
    dd_fade_in_remaining--;
    if (dd_fade_in_remaining <= 0) {
      debug(1, "alsa: dingdong fade: fade-in complete.");
      break;
    }
  }
}

static void dd_mute_apply(void *buf, int samples) {
  int16_t *p = (int16_t *)buf;
  int i, total, step;
  uint64_t now;
  if (!dd_fade_format_ok() || (samples <= 0))
    return;
  now = dd_amp_now_ms();
  if (now >= dd_mute_next_check_ms) {
    int muted = (access(DD_MUTE_FILE, F_OK) == 0);
    dd_mute_next_check_ms = now + 20;
    if (muted && (dd_mute_target != 0)) {
      dd_mute_target = 0;
      dd_mute_amp_off_pending = 0;
      dd_amp_pending_on = 0;
      debug(1, "alsa: dingdong mute: fading out.");
    } else if (!muted && (dd_mute_target != 1)) {
      dd_mute_target = 1;
      dd_mute_amp_off_pending = 0;
      if (dd_amp_is_on != 1)
        dd_amp_set(1);
      dd_amp_stream_started = 1;
      dd_amp_pending_on = 0;
      debug(1, "alsa: dingdong mute: fading in.");
    }
  }
  if (dd_mute_amp_off_pending && (dd_mute_target == 0) &&
      (dd_mute_gain_q16 == 0) && (now >= dd_mute_amp_off_at_ms)) {
    dd_mute_amp_off_pending = 0;
    dd_amp_set(0);
    dd_amp_pending_on = 0;
    dd_amp_stream_started = 0;
    debug(1, "alsa: dingdong mute: amp off.");
  }
  if ((dd_mute_target == 1) && (dd_mute_gain_q16 == 65536))
    return;
  total = (int)(((uint64_t)RATE_FROM_ENCODED_FORMAT(current_encoded_output_format) *
                 DD_MUTE_RAMP_MS) / 1000);
  if (total < 16)
    total = 16;
  step = 65536 / total;
  if (step < 1)
    step = 1;
  for (i = 0; i < samples; i++) {
    if (dd_mute_target == 0) {
      if (dd_mute_gain_q16 > 0) {
        dd_mute_gain_q16 -= step;
        if (dd_mute_gain_q16 < 0)
          dd_mute_gain_q16 = 0;
      }
    } else if (dd_mute_gain_q16 < 65536) {
      dd_mute_gain_q16 += step;
      if (dd_mute_gain_q16 > 65536)
        dd_mute_gain_q16 = 65536;
    }
    if (dd_mute_gain_q16 != 65536) {
      int64_t gm = dd_mute_gain_q16;
      p[i * 2] = (int16_t)(((int64_t)p[i * 2] * gm) >> 16);
      p[i * 2 + 1] = (int16_t)(((int64_t)p[i * 2 + 1] * gm) >> 16);
    }
  }
  if ((dd_mute_target == 0) && (dd_mute_gain_q16 == 0) &&
      !dd_mute_amp_off_pending && (dd_amp_is_on == 1)) {
    snd_pcm_sframes_t delay_frames = 0;
    unsigned int rate = RATE_FROM_ENCODED_FORMAT(current_encoded_output_format);
    if ((rate == 0) || (snd_pcm_delay(alsa_handle, &delay_frames) != 0) ||
        (delay_frames < 0))
      delay_frames = 0;
    dd_mute_amp_off_at_ms = dd_amp_now_ms() +
        (uint64_t)((((uint64_t)delay_frames + (uint64_t)samples) * 1000ULL) /
                   (rate ? rate : 44100)) + 25;
    dd_mute_amp_off_pending = 1;
  }
}

static void dd_fade_out_before_drop(void) {
  // caller holds alsa_mutex
  if ((alsa_handle == NULL) || !dd_fade_format_ok()) {
    debug(1, "alsa: dingdong fade: skipped (no handle or unsupported format).");
    return;
  }
  if (snd_pcm_state(alsa_handle) != SND_PCM_STATE_RUNNING) {
    debug(1, "alsa: dingdong fade: skipped (state %s).",
          snd_pcm_state_name(snd_pcm_state(alsa_handle)));
    return;
  }
  snd_pcm_sframes_t delay_frames = 0;
  if ((snd_pcm_delay(alsa_handle, &delay_frames) != 0) || (delay_frames <= 0)) {
    debug(1, "alsa: dingdong fade: skipped (delay %ld).", (long)delay_frames);
    return;
  }
  if ((delay_frames > dd_fade_hist_frames) || (delay_frames > DD_FADE_HIST_FRAMES)) {
    debug(1, "alsa: dingdong fade: history %d frames too short for delay %ld.",
          dd_fade_hist_frames, (long)delay_frames);
    return;
  }
  snd_pcm_uframes_t period_frames = 0, buffer_frames = 0;
  if (snd_pcm_get_params(alsa_handle, &buffer_frames, &period_frames) != 0)
    period_frames = 0;
  int keep = (int)period_frames;
  if (keep < 64)
    keep = 64;
  int total = (int)delay_frames;
  int rewritable = total - keep;
  int fade = dd_fade_total_in();
  if (rewritable < 16) {
    debug(1, "alsa: dingdong fade: delay %d too small (period %d).", total, keep);
    return;
  }
  if (fade > rewritable)
    fade = rewritable;
  // Rewind just the tail of the queued audio; the head (about one period)
  // stays queued so the running PCM cannot underrun during the rewrite.
  snd_pcm_sframes_t rewound = snd_pcm_rewind(alsa_handle, (snd_pcm_uframes_t)rewritable);
  if (rewound <= 0) {
    debug(1, "alsa: dingdong fade: rewind returned %ld of %d frames, skipping.",
          (long)rewound, rewritable);
    return;
  }
  int frames = (int)rewound;
  if (fade > frames)
    fade = frames;
  int16_t *fade_buf = (int16_t *)malloc((size_t)frames * 4);
  if (fade_buf == NULL)
    return;
  uint64_t base = dd_fade_written - (uint64_t)frames;
  int i;
  for (i = 0; i < frames; i++) {
    if (i < fade) {
      uint64_t h = (base + (uint64_t)i) % DD_FADE_HIST_FRAMES;
      int64_t g = (((int64_t)(fade - i)) << 16) / fade; // 1.0 -> ~0
      fade_buf[i * 2] = (int16_t)(((int64_t)dd_fade_hist[h * 2] * g) >> 16);
      fade_buf[i * 2 + 1] = (int16_t)(((int64_t)dd_fade_hist[h * 2 + 1] * g) >> 16);
    } else {
      fade_buf[i * 2] = 0;
      fade_buf[i * 2 + 1] = 0;
    }
  }
  snd_pcm_sframes_t pos = 0;
  snd_pcm_sframes_t werr = 0;
  while (pos < frames) {
    snd_pcm_sframes_t w = alsa_pcm_write(alsa_handle, fade_buf + pos * 2,
                                         (snd_pcm_uframes_t)(frames - pos));
    if (w <= 0) {
      werr = w;
      break;
    }
    pos += w;
  }
  free(fade_buf);
  if (pos < frames) {
    debug(1, "alsa: dingdong fade: fade write failed (%ld) after %ld of %d frames: %s.",
          (long)werr, (long)pos, frames,
          werr < 0 ? snd_strerror((int)-werr) : "short write");
    if (pos <= 0)
      return;
  }
  // Wait for the kept head and the ramp to play out, plus a small margin so
  // the drop happens on silence.
  unsigned int rate = RATE_FROM_ENCODED_FORMAT(current_encoded_output_format);
  unsigned int wait_ms = (unsigned int)(((uint64_t)(total - frames + fade) * 1000) / rate) + 15;
  usleep(wait_ms * 1000);
  debug(1, "alsa: dingdong fade-out: kept %d, rewrote %d of %d frames, ramp %d, waited %u ms.",
        total - frames, frames, total, fade, wait_ms);
  dd_fade_reset_history();
  dd_fade_arm_in();
}

static int do_play(void *buf, int samples) {
'''
    assert helper_anchor in s, "audio_alsa.c do_play layout changed"
    s = s.replace(helper_anchor, helper, 1)

    old = '''      snd_pcm_state_t prior_state = state; // keep this for afterwards....
      debug(4, "alsa: write %d frames.", samples);
      ret = alsa_pcm_write(alsa_handle, buf, samples);'''
    new = '''      snd_pcm_state_t prior_state = state; // keep this for afterwards....
      if ((prior_state == SND_PCM_STATE_XRUN) || (prior_state == SND_PCM_STATE_SETUP) ||
          (prior_state == SND_PCM_STATE_SUSPENDED)) {
        dd_fade_reset_history();
        dd_fade_arm_in();
      }
      dd_fade_apply_in(buf, samples);
      dd_mute_apply(buf, samples);
      debug(4, "alsa: write %d frames.", samples);
      ret = alsa_pcm_write(alsa_handle, buf, samples);'''
    assert old in s, "audio_alsa.c do_play write layout changed"
    s = s.replace(old, new, 1)

    old = '''      if (ret == samples) {
        stall_monitor_new_frame_count += samples;
      } else {
        frames_sent_break_occurred = 1; // note than an output error has occurred'''
    new = '''      if (ret == samples) {
        stall_monitor_new_frame_count += samples;
        dd_fade_record(buf, ret);
      } else {
        frames_sent_break_occurred = 1; // note than an output error has occurred
        dd_fade_reset_history();'''
    assert old in s, "audio_alsa.c do_play result layout changed"
    s = s.replace(old, new, 1)

    old = '''      frames_sent_for_playing = 0;
      debug(3, "alsa: do_open() -- alsa_backend_state => abm_connected");'''
    new = '''      frames_sent_for_playing = 0;
      dd_mute_reset();
      dd_fade_reset_history();
      dd_fade_arm_in();
      debug(3, "alsa: do_open() -- alsa_backend_state => abm_connected");'''
    assert old in s, "audio_alsa.c do_open layout changed"
    s = s.replace(old, new, 1)

    old = '''    debug(3, "alsa: do_close() -- closing the output device");
    if ((derr = snd_pcm_drop(alsa_handle)))'''
    new = '''    debug(3, "alsa: do_close() -- closing the output device");
    dd_fade_out_before_drop();
    if ((derr = snd_pcm_drop(alsa_handle)))'''
    assert old in s, "audio_alsa.c do_close layout changed"
    s = s.replace(old, new, 1)

    old = '''    alsa_handle = NULL;
    alsa_handle_status = -ENODEV; // no device open'''
    new = '''    alsa_handle = NULL;
    dd_mute_reset();
    dd_fade_reset_history();
    alsa_handle_status = -ENODEV; // no device open'''
    assert old in s, "audio_alsa.c do_close tail layout changed"
    s = s.replace(old, new, 1)

    old = '''    debug(3, "alsa: do_flush() -- flushing the output device");
    frames_sent_break_occurred = 1;
    if ((derr = snd_pcm_drop(alsa_handle)))'''
    new = '''    debug(3, "alsa: do_flush() -- flushing the output device");
    frames_sent_break_occurred = 1;
    dd_fade_out_before_drop();
    if ((derr = snd_pcm_drop(alsa_handle)))'''
    assert old in s, "audio_alsa.c sub_flush layout changed"
    s = s.replace(old, new, 1)

    old = '''    if ((derr = snd_pcm_prepare(alsa_handle)))
      debug(1, "Error %d (\\"%s\\") preparing output device after flush.", derr, snd_strerror(derr));
    stall_monitor_new_frame_count = 0;'''
    new = '''    if ((derr = snd_pcm_prepare(alsa_handle)))
      debug(1, "Error %d (\\"%s\\") preparing output device after flush.", derr, snd_strerror(derr));
    dd_fade_reset_history();
    dd_fade_arm_in();
    stall_monitor_new_frame_count = 0;'''
    assert old in s, "audio_alsa.c sub_flush tail layout changed"
    s = s.replace(old, new, 1)

    old = '''    snd_pcm_state_t state;
    snd_pcm_sframes_t my_delay;
    ret = delay_and_status(&state, &my_delay, NULL);'''
    new = '''    dd_amp_maybe_enable();
    snd_pcm_state_t state;
    snd_pcm_sframes_t my_delay;
    ret = delay_and_status(&state, &my_delay, NULL);'''
    assert old in s, "audio_alsa.c do_play state layout changed"
    s = s.replace(old, new, 1)

    old = '''      if ((prior_state == SND_PCM_STATE_XRUN) || (prior_state == SND_PCM_STATE_SETUP) ||
          (prior_state == SND_PCM_STATE_SUSPENDED)) {
        dd_fade_reset_history();
        dd_fade_arm_in();
      }'''
    new = '''      if ((prior_state == SND_PCM_STATE_XRUN) || (prior_state == SND_PCM_STATE_SETUP) ||
          (prior_state == SND_PCM_STATE_SUSPENDED)) {
        dd_amp_force_off();
        dd_fade_reset_history();
        dd_fade_arm_in();
      }'''
    assert old in s, "audio_alsa.c do_play recovery layout changed"
    s = s.replace(old, new, 1)

    old = '''      if (ret == samples) {
        stall_monitor_new_frame_count += samples;
        dd_fade_record(buf, ret);
      } else {'''
    new = '''      if (ret == samples) {
        stall_monitor_new_frame_count += samples;
        dd_fade_record(buf, ret);
        dd_amp_note_written();
      } else {'''
    assert old in s, "audio_alsa.c do_play success layout changed"
    s = s.replace(old, new, 1)

    old = '''  if (alsa_handle == NULL) {
    debug(3, "alsa: do_open() -- opening the output device");
    ret = open_alsa_device();'''
    new = '''  if (alsa_handle == NULL) {
    debug(3, "alsa: do_open() -- opening the output device");
    dd_amp_force_off();
    dd_mute_reset();
    ret = open_alsa_device();'''
    assert old in s, "audio_alsa.c do_open head layout changed"
    s = s.replace(old, new, 1)

    old = '''    debug(3, "alsa: do_close() -- closing the output device");
    dd_fade_out_before_drop();
    if ((derr = snd_pcm_drop(alsa_handle)))'''
    new = '''    debug(3, "alsa: do_close() -- closing the output device");
    dd_fade_out_before_drop();
    dd_amp_mute_before_drop();
    if ((derr = snd_pcm_drop(alsa_handle)))'''
    assert old in s, "audio_alsa.c do_close layout changed"
    s = s.replace(old, new, 1)

    old = '''    debug(3, "alsa: do_flush() -- flushing the output device");
    frames_sent_break_occurred = 1;
    dd_fade_out_before_drop();
    if ((derr = snd_pcm_drop(alsa_handle)))'''
    new = '''    debug(3, "alsa: do_flush() -- flushing the output device");
    frames_sent_break_occurred = 1;
    dd_fade_out_before_drop();
    dd_amp_mute_before_drop();
    if ((derr = snd_pcm_drop(alsa_handle)))'''
    assert old in s, "audio_alsa.c sub_flush layout changed"
    s = s.replace(old, new, 1)

    open(alsa_p, "w", encoding="utf-8").write(s)

s = open(rtsp_p, encoding="utf-8").read()
if "DINGDONG_AP2_PAUSE_FLUSH" not in s:
    old = '''      debug(3, "anchor rate 0x%016" PRIx64 ".", rate);
      pthread_mutex_lock_and_cleanup_push(&conn->flush_mutex);
      conn->ap2_rate = rate;'''
    new = '''      debug(3, "anchor rate 0x%016" PRIx64 ".", rate);
      int reset_on_pause = 0;
      pthread_mutex_lock_and_cleanup_push(&conn->flush_mutex);
      conn->ap2_rate = rate;'''
    assert old in s, "rtsp.c rate handler layout changed"
    s = s.replace(old, new, 1)

    old = '''        debug(2, "Connection %d: SETRATEANCHORI Pause playing.", conn->connection_number);
        conn->ap2_play_enabled = 0;'''
    new = '''        debug(2, "Connection %d: SETRATEANCHORI Pause playing.", conn->connection_number);
        conn->ap2_play_enabled = 0;
        reset_on_pause = 1;'''
    assert old in s, "rtsp.c pause branch layout changed"
    s = s.replace(old, new, 1)

    old = '''      }
      pthread_cleanup_pop(1); // unlock the conn->flush_mutex
    }
    pthread_cleanup_pop(1); // plist_free the messagePlist;'''
    new = '''      }
      pthread_cleanup_pop(1); // unlock the conn->flush_mutex
      if (reset_on_pause != 0) {
        // DINGDONG_AP2_PAUSE_FLUSH: flush queued audio right now; the buffered
        // audio thread may be blocked waiting for the next network block.
        reset_buffer(conn);
      }
    }
    pthread_cleanup_pop(1); // plist_free the messagePlist;'''
    assert old in s, "rtsp.c pause tail layout changed"
    s = s.replace(old, new, 1)

    open(rtsp_p, "w", encoding="utf-8").write(s)
PY

[ -x configure ] || autoreconf -fi >"$WORK_DIR/logs/shairport-autoreconf.log" 2>&1

# The SDK's util-linux 2.30 libuuid has no uuid_generate_sha1(), which AirPlay 2
# uses to derive the HomeKit device UUID. Provide an OpenSSL-based fallback
# (same RFC 4122 v5 derivation) when the sysroot header lacks it.
if [ "$MODE" = "airplay2" ] && ! grep -q 'uuid_generate_sha1' "$SYSROOT/usr/include/uuid/uuid.h"; then
  python3 - "$SRC_DIR/utilities/generate_device_uuid.c" <<'PY'
import sys
p = sys.argv[1]
s = open(p, encoding="utf-8").read()
if "SHAIRPORT_INTERNAL_UUID_SHA1" not in s:
    marker = "#ifdef __APPLE__\n"
    assert marker in s, "generate_device_uuid.c layout changed"
    s = s.replace(marker, "#if defined(__APPLE__)\n", 1)
    fallback = r'''
#elif defined(SHAIRPORT_INTERNAL_UUID_SHA1)
#include <openssl/evp.h>

// Older util-linux libuuid has no uuid_generate_sha1(), so derive the
// name-based (version 5) UUID as in RFC 4122 section 4.3, matching util-linux.
static void uuid_generate_sha1(uuid_t out, const uuid_t ns, const char *name, size_t len) {
  unsigned char digest[EVP_MAX_MD_SIZE];
  unsigned int digest_len = 0;
  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  if (ctx == NULL)
    return;
  EVP_DigestInit_ex(ctx, EVP_sha1(), NULL);
  EVP_DigestUpdate(ctx, ns, sizeof(uuid_t));
  EVP_DigestUpdate(ctx, name, len);
  EVP_DigestFinal_ex(ctx, digest, &digest_len);
  EVP_MD_CTX_free(ctx);
  memcpy(out, digest, sizeof(uuid_t));
  out[6] = (out[6] & 0x0F) | 0x50; // version 5
  out[8] = (out[8] & 0x3F) | 0x80; // RFC 4122 variant
}
'''
    # Insert before the matching #endif that closes the __APPLE__ block.
    apple_start = s.index("#if defined(__APPLE__)\n")
    endif = s.index("\n#endif\n", apple_start)
    s = s[:endif] + "\n" + fallback + s[endif:]
    open(p, "w", encoding="utf-8").write(s)
PY
  CPPFLAGS="$CPPFLAGS -DSHAIRPORT_INTERNAL_UUID_SHA1"
  export CPPFLAGS
fi

# Use the SDK's OpenSSL 1.1.1d: shairport-sync 5.8.2's AirPlay 2 code calls the
# OpenSSL EVP API unconditionally, so an mbedTLS-only build fails to compile.
SHAIRPORT_ARGS=(
  --host="$TARGET_HOST"
  --prefix="$PREFIX"
  --libdir="$PREFIX/lib"
  --sysconfdir=/etc
  --with-alsa
  --with-soxr
  --with-ssl=openssl
  --with-tinysvcmdns
  --with-ffmpeg
)
if [ "$MODE" = "airplay2" ]; then
  SHAIRPORT_ARGS+=(--with-airplay-2)
fi

./configure "${SHAIRPORT_ARGS[@]}" >"$WORK_DIR/logs/shairport-config.log" 2>&1 \
  || { tail -n 80 "$WORK_DIR/logs/shairport-config.log"; die "shairport-sync configure failed"; }
make -j"$JOBS" >"$WORK_DIR/logs/shairport-build.log" 2>&1 \
  || { tail -n 80 "$WORK_DIR/logs/shairport-build.log"; die "shairport-sync build failed"; }
make install DESTDIR="$SYSROOT" >/dev/null

if [ "$MODE" = "airplay2" ]; then
  build_nqptp
fi

# --------------------------------------------------------------- bundle ----
log "Assembling deployment bundle"
STAGE="$DIST_DIR/stage"
BUNDLE="$STAGE/dingdong-airplay"
rm -rf "$STAGE"
mkdir -p "$BUNDLE"/bin "$BUNDLE"/lib "$BUNDLE"/share "$BUNDLE"/etc "$BUNDLE"/boot.d

install -m 755 "$LOCAL/bin/shairport-sync" "$BUNDLE/bin/shairport-sync"
if [ "$MODE" = "airplay2" ]; then
  install -m 755 "$LOCAL/bin/nqptp" "$BUNDLE/bin/nqptp"
fi

log "Building ringvol volume-key/LED daemon"
"$CROSS_GCC" $CROSS_CPU_FLAGS --sysroot="$SYSROOT" -O2 -Wall -Wextra \
  -o "$BUNDLE/bin/ringvol" "$REPO_DIR/deploy/airplay/src/ringvol.c" \
  || die "ringvol build failed"
log "Building webctl HTTP settings daemon"
"$CROSS_GCC" $CROSS_CPU_FLAGS --sysroot="$SYSROOT" -O2 -Wall -Wextra \
  -o "$BUNDLE/bin/webctl" "$REPO_DIR/deploy/airplay/src/webctl.c" \
  || die "webctl build failed"
"$CROSS_STRIP" --strip-unneeded "$BUNDLE/bin/"*

# ALSA configuration (needed if the device rootfs lacks /usr/share/alsa)
if [ -d "$SYSROOT/usr/share/alsa" ]; then
  cp -a "$SYSROOT/usr/share/alsa" "$BUNDLE/share/alsa"
fi

cp "$REPO_DIR/deploy/airplay/shairport-sync.conf" "$BUNDLE/etc/shairport-sync.conf"
cp "$REPO_DIR/deploy/airplay/ringvol.conf" "$BUNDLE/etc/ringvol.conf"
cp "$REPO_DIR/deploy/airplay/lighting.conf" "$BUNDLE/etc/lighting.conf"
mkdir -p "$BUNDLE/share/web"
cp "$REPO_DIR/deploy/airplay/web/index.html" "$BUNDLE/share/web/index.html"
cp "$REPO_DIR/deploy/airplay/install.sh" "$BUNDLE/install.sh"
cp "$REPO_DIR/deploy/airplay/90-airplay.sh" "$BUNDLE/boot.d/90-airplay.sh"
cp "$REPO_DIR/deploy/airplay/10-time-sync.sh" "$BUNDLE/boot.d/10-time-sync.sh"
chmod 755 "$BUNDLE/install.sh" "$BUNDLE/boot.d/"*.sh

# Collect every non-glibc shared library the binaries need.
python3 "$SCRIPT_DIR/collect-libs.py" \
  --readelf "$CROSS_READELF" \
  --sysroot "$SYSROOT" \
  --local-lib "$LOCAL/lib" \
  --out "$BUNDLE/lib" \
  "$BUNDLE/bin/shairport-sync" "$BUNDLE/bin/ringvol" "$BUNDLE/bin/webctl" $([ "$MODE" = "airplay2" ] && echo "$BUNDLE/bin/nqptp")

# Strip bundled libraries (they are regular files, not symlinks).
find "$BUNDLE/lib" -type f -name '*.so*' -exec "$CROSS_STRIP" --strip-unneeded {} + 2>/dev/null || true

# Bundle the SDK's glibc 2.26 runtime. The device rootfs only has glibc 2.24,
# which cannot satisfy the GLIBC_2.25 symbols used by libuuid/libgcrypt/etc.
log "Bundling glibc 2.26 runtime from SDK sysroot"
GLIBC_DIR="$SYSROOT/lib64"
[ -f "$GLIBC_DIR/libc-2.26.so" ] || GLIBC_DIR="$SYSROOT/lib"
for pair in \
  ld-2.26.so:ld-2.26.so \
  libc-2.26.so:libc.so.6 \
  libm-2.26.so:libm.so.6 \
  libpthread-2.26.so:libpthread.so.0 \
  libdl-2.26.so:libdl.so.2 \
  librt-2.26.so:librt.so.1 \
  libresolv-2.26.so:libresolv.so.2 \
  libutil-2.26.so:libutil.so.1 \
  libanl-2.26.so:libanl.so.1 \
  libnsl-2.26.so:libnsl.so.1 \
  libnss_files-2.26.so:libnss_files.so.2 \
  libnss_dns-2.26.so:libnss_dns.so.2; do
  src="$GLIBC_DIR/${pair%%:*}"
  dst="$BUNDLE/lib/${pair#*:}"
  [ -f "$src" ] || die "missing SDK glibc file: $src"
  install -m 755 "$src" "$dst"
done

# Verify the interpreter path and record build info.
INTERP="$("$CROSS_READELF" -l "$BUNDLE/bin/shairport-sync" | awk '/Requesting program interpreter/ {print $NF}' | tr -d ']')"
echo "ELF interpreter: $INTERP"
[ "$INTERP" = "/lib/ld-linux-aarch64.so.1" ] || warn "unexpected ELF interpreter: $INTERP"

cat > "$BUNDLE/BUILD-INFO.txt" <<EOF
mode=$MODE
shairport_sync=$SHAIRPORT_VERSION
nqptp=$([ "$MODE" = airplay2 ] && echo "$NQTPP_VERSION" || echo "not included")
popt=$POPT_VERSION
libconfig=$LIBCONFIG_VERSION
libsoxr=$SOXR_VERSION
libsodium=$([ "$MODE" = airplay2 ] && echo "$LIBSODIUM_VERSION" || echo "not included")
libplist=$([ "$MODE" = airplay2 ] && echo "$LIBPLIST_VERSION" || echo "not included")
libgpg_error=$([ "$MODE" = airplay2 ] && echo "$LIBGPGERROR_VERSION" || echo "not included")
libgcrypt=$([ "$MODE" = airplay2 ] && echo "$LIBGCRYPT_VERSION" || echo "not included")
web_settings=http-80
glibc=2.26-bundled (device rootfs 2.24)
sdk=$TOOLCHAIN_URL
EOF

# -------------------------------------------------------------- package ---
NAME="dingdong-mini2-airplay-${MODE}-${SHAIRPORT_VERSION}"
log "Packaging $NAME.tar.gz"
tar -C "$STAGE" -czf "$DIST_DIR/$NAME.tar.gz" dingdong-airplay
( cd "$DIST_DIR" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256" )

log "Done"
du -sh "$BUNDLE" "$DIST_DIR/$NAME.tar.gz"
echo "Bundle: $BUNDLE"
echo "Archive: $DIST_DIR/$NAME.tar.gz"
