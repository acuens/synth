#!/usr/bin/env bash
# Builds, tests, benchmarks and audits acuens/synth. Linux, macOS, Windows (MSYS2 or Git Bash
# with MinGW-w64). Runs under Bash 3.2 (macOS /bin/bash) to 5.x.
#
#   ./build.sh                  build, test, bench, audit
#   ./build.sh build            build/acuens-synth (the CLI) and build/acuens-synth-studio (the
#                               desk), stripped and hardened, linking system libraries only
#   ./build.sh test             test_dsp (FFT, convolution, BS.1770, PRNG, limiter, parser fuzz,
#                               all nine renders, sync, determinism, SFX, WAV, UTF-8 paths), the
#                               CLI end to end, the studio's --selftest, its concurrency stress
#                               run and --snapshot with an independent PNG check; on Linux also
#                               test_dsp and the studio's stress run under ASan + UBSan and the
#                               studio against a fake X11 server
#   ./build.sh bench            render speed of the nine tracks
#   ./build.sh snapshot [DIR]   the studio's three PNG screens (default build/snapshots)
#   ./build.sh audit [PART]     hard gates; PART: binaries, source, workflows, privacy or all
#   ./build.sh deps             fetch (if needed) and check the pinned dependency only
#   ./build.sh update-deps TAG  pin acuens/ui to its release TAG (vX.Y.Z): rewrites deps.lock
#
# The desk is drawn by acuens/ui, pinned in deps.lock: an immutable commit, its archive and
# each file used, by SHA-256. It comes, in this order, from ACUENS_UI_DIR (a source tree of
# your own: offline work, joint development), from build/_deps/acuens-ui-<version> (checked
# file by file on every use) or from the pinned URL (the archive and every file checked
# before anything is moved into place). Nothing follows a branch: only update-deps moves the
# pin. The CLI and the engine need no dependency at all.
#
# Environment (all optional):
#   CC             C compiler. Default: cc (gcc on Windows)
#   PYTHON         Python 3.8+. Default: .venv's python, then python3, then python
#   ACUENS_UI_DIR  an acuens/ui source tree used instead of build/_deps (build.sh audit still
#                  requires its files to match deps.lock)
#   SANITIZE=0     skip the ASan + UBSan tests on Linux
#   TSAN=1         also run the studio's stress test under ThreadSanitizer (Linux)
#   STRESS         seconds of the studio's stress run. Default: 8 (20 under the sanitizers)
#   FUZZ           parser and WAV mutations in test_dsp. Default: 3000
#   AUDIT_IDENTITY=0  audit privacy without checking commit authors
set -euo pipefail
cd "$(dirname "$0")"

CLI_MAX=180000      # bytes (180 KB, decimal: under either reading of KB); the target is 150 KB
STUDIO_MAX=450000   # bytes (450 KB); the target is 380 KB
SFX_MAX=12000       # bytes (12 KB): as_sfx.o
MACOS_MIN=12.0
GLIBC_MAX=2.34
WARN=(-std=c99 -O2 -Wall -Wextra -Werror -ffp-contract=off -Iinclude)
# the programs: sections for --gc-sections; no loop unrolling, GCC's -O2 default, also for Clang
# (the same speed here, several KB less code)
SECT=(-ffunction-sections -fdata-sections -fno-unroll-loops)
# the engine, with its thin platform layer (UTF-8 paths, threads, the clock)
CORE=(src/as_fft.c src/as_voice.c src/as_reverb.c src/as_master.c src/as_sfx.c src/as_score.c src/as_render.c src/as_wav.c src/as_os.c)
DEPS_LOCK=deps.lock
UI=          # the acuens/ui source tree, once resolved (deps_resolve sets UI_SRC and STUDIO_PLAT too)
# ASan + UBSan; float-cast-overflow named too (clang's "undefined" has it, gcc's does not)
SAN=(-O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined,float-cast-overflow -fno-sanitize-recover=all)

die() { echo "build.sh: $*" >&2; exit 1; }

case "$(uname -s)" in
    MINGW* | MSYS* | CYGWIN*) OS=windows EXE=.exe ;;
    Darwin) OS=macos EXE='' ;;
    Linux) OS=linux EXE='' ;;
    *) die "unsupported system $(uname -s)" ;;
esac
CLI=build/acuens-synth$EXE
STUDIO=build/acuens-synth-studio$EXE

case $OS in
    windows) STUDIO_LIBS=(-luser32 -lgdi32 -limm32 -lshell32 -ldwmapi -lwinmm) ;;
    macos) STUDIO_LIBS=(-framework Cocoa -framework AudioToolbox) ;;
    linux) STUDIO_LIBS=() ;;
esac

find_python() {
    local c
    for c in "${PYTHON:-}" .venv/bin/python .venv/Scripts/python.exe python3 python; do
        [ -n "$c" ] || continue
        if command -v "$c" >/dev/null 2>&1 && "$c" -c 'import sys; sys.exit(sys.version_info < (3, 8))' >/dev/null 2>&1; then
            echo "$c"
            return 0
        fi
    done
    return 1
}

# ---------------------------------------------------------------- the pinned dependency

# the value of a "key value" line of deps.lock
lock_get() {
    local k v rest
    while read -r k v rest; do
        if [ "$k" = "$1" ] && [ -n "$v" ]; then
            echo "$v"
            return 0
        fi
    done <"$DEPS_LOCK"
    return 1
}

# "sha256 path" for every file line of deps.lock
lock_files() {
    local k sha path rest
    while read -r k sha path rest; do
        if [ "$k" = file ]; then echo "$sha $path"; fi
    done <"$DEPS_LOCK"
}

sha256_of() {
    local py
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$1" | cut -d' ' -f1
    elif command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$1" | cut -d' ' -f1
    else
        py=$(find_python) || die "no sha256sum, shasum or Python to check $1"
        "$py" -c 'import hashlib, sys; print(hashlib.sha256(open(sys.argv[1], "rb").read()).hexdigest())' "$1"
    fi
}

download() {
    local py
    if command -v curl >/dev/null 2>&1; then
        curl -fsSL --retry 3 --retry-delay 2 -o "$2" "$1"
    else
        py=$(find_python) || die "no curl and no Python to download $1"
        "$py" -c 'import sys, urllib.request; urllib.request.urlretrieve(sys.argv[1], sys.argv[2])' "$1" "$2"
    fi
}

# 0 when every file of deps.lock is in directory $1 with its SHA-256; the differences on stderr
deps_check() {
    local dir=$1 sha path got n=0 bad=0
    while read -r sha path; do
        [ -n "$sha" ] || continue
        n=$((n + 1))
        if [ ! -f "$dir/$path" ]; then
            echo "[deps] $dir/$path: missing" >&2
            bad=1
            continue
        fi
        got=$(sha256_of "$dir/$path")
        if [ "$got" != "$sha" ]; then
            echo "[deps] $dir/$path: sha256 $got, deps.lock says $sha" >&2
            bad=1
        fi
    done <<EOF
$(lock_files)
EOF
    [ "$n" -gt 0 ] && [ "$bad" = 0 ]
}

# the pin itself: a commit (40 hex digits) in a URL of that commit, never a branch
lock_sane() {
    local commit url tsha re40='^[0-9a-f]{40}$' re64='^[0-9a-f]{64}$'
    [ -f "$DEPS_LOCK" ] || die "$DEPS_LOCK is missing"
    commit=$(lock_get commit) || die "$DEPS_LOCK: no commit"
    url=$(lock_get url) || die "$DEPS_LOCK: no url"
    tsha=$(lock_get tarball_sha256) || die "$DEPS_LOCK: no tarball_sha256"
    lock_get version >/dev/null || die "$DEPS_LOCK: no version"
    [[ $commit =~ $re40 ]] || die "$DEPS_LOCK: commit $commit is not 40 hex digits"
    [[ $tsha =~ $re64 ]] || die "$DEPS_LOCK: tarball_sha256 $tsha is not 64 hex digits"
    case $url in
        https://*/"$commit".tar.gz) ;;
        *) die "$DEPS_LOCK: url $url is not the archive of commit $commit" ;;
    esac
    [ -n "$(lock_files)" ] || die "$DEPS_LOCK: no file lines"
}

# downloads the pinned archive, checks it and every file, keeps the files of deps.lock only
# and moves them into place in one rename
deps_fetch() {
    local dir=$1 ver url want got tmp sha path n
    ver=$(lock_get version)
    url=$(lock_get url)
    want=$(lock_get tarball_sha256)
    mkdir -p build/_deps
    tmp=build/_deps/.tmp-$$
    rm -rf "$tmp"
    mkdir -p "$tmp/tree" "$tmp/ui"
    echo "[deps] fetching acuens/ui $ver: $url" >&2
    if ! download "$url" "$tmp/archive.tar.gz"; then
        rm -rf "$tmp"
        die "[deps] cannot download $url (offline? set ACUENS_UI_DIR to an acuens/ui $ver source tree)"
    fi
    got=$(sha256_of "$tmp/archive.tar.gz")
    if [ "$got" != "$want" ]; then
        rm -rf "$tmp"
        die "[deps] $url: sha256 $got, deps.lock says $want: refused, nothing kept"
    fi
    if ! tar -xzf "$tmp/archive.tar.gz" -C "$tmp/tree" --strip-components=1; then
        rm -rf "$tmp"
        die "[deps] cannot unpack $url"
    fi
    if ! deps_check "$tmp/tree"; then
        rm -rf "$tmp"
        die "[deps] the files of $url do not match deps.lock: refused, nothing kept"
    fi
    if ! grep -q "#define AUI_VERSION \"$ver\"" "$tmp/tree/include/acuens_ui.h"; then
        rm -rf "$tmp"
        die "[deps] include/acuens_ui.h is not AUI_VERSION $ver"
    fi
    n=0
    while read -r sha path; do
        mkdir -p "$tmp/ui/$(dirname "$path")"
        cp "$tmp/tree/$path" "$tmp/ui/$path"
        n=$((n + 1))
    done <<EOF
$(lock_files)
EOF
    echo "$url $want" >"$tmp/ui/.verified"
    rm -rf "$dir"
    mv "$tmp/ui" "$dir"
    rm -rf "$tmp"
    echo "[deps] acuens/ui $ver: archive and $n files match deps.lock -> $dir" >&2
}

# sets UI to the acuens/ui source tree: ACUENS_UI_DIR, the checked cache, or a download
deps_resolve() {
    local ver dir
    [ -z "$UI" ] || return 0
    lock_sane
    ver=$(lock_get version)
    if [ -n "${ACUENS_UI_DIR:-}" ]; then
        [ -f "$ACUENS_UI_DIR/include/acuens_ui.h" ] || die "ACUENS_UI_DIR=$ACUENS_UI_DIR has no include/acuens_ui.h"
        UI=$ACUENS_UI_DIR
        if deps_check "$UI" 2>/dev/null; then
            echo "[deps] using ACUENS_UI_DIR=$UI (matches deps.lock)" >&2
        else
            echo "[deps] using ACUENS_UI_DIR=$UI (differs from deps.lock: for development only; build.sh audit refuses it)" >&2
        fi
    else
        dir=build/_deps/acuens-ui-$ver
        if [ -f "$dir/.verified" ] && [ -f "$dir/include/acuens_ui.h" ] && deps_check "$dir"; then
            echo "[deps] acuens/ui $ver: $dir, every file checked against deps.lock (no download)" >&2
        else
            if [ -d "$dir" ]; then echo "[deps] $dir does not match deps.lock: fetched again" >&2; fi
            deps_fetch "$dir"
        fi
        UI=$dir
    fi
    UI_SRC=("$UI/src/aui_ttf.c" "$UI/src/aui_cmd.c" "$UI/src/aui_rast.c" "$UI/src/aui_ui.c" "$UI/src/aui_svg.c" "$UI/src/aui_cursor.c")
    case $OS in
        windows) STUDIO_PLAT=("$UI/src/aui_plat_win.c" src/as_audio_win.c) ;;
        macos) STUDIO_PLAT=("$UI/src/aui_plat_mac.m" src/as_audio_mac.m) ;;
        linux) STUDIO_PLAT=("$UI/src/aui_plat_x11.c" src/as_audio_linux.c) ;;
    esac
}

# the commit a release tag points at (an annotated tag's target)
tag_commit() {
    local repo=$1 tag=$2 out sha ref plain='' peeled='' py
    if command -v git >/dev/null 2>&1; then
        out=$(git ls-remote --tags "https://github.com/$repo.git" "refs/tags/$tag" "refs/tags/$tag^{}") || return 1
        while read -r sha ref; do
            case $ref in
                "refs/tags/$tag^{}") peeled=$sha ;;
                "refs/tags/$tag") plain=$sha ;;
            esac
        done <<EOF
$out
EOF
        if [ -n "$peeled" ]; then echo "$peeled"; else echo "$plain"; fi
    else
        py=$(find_python) || return 1
        "$py" - "$repo" "$tag" <<'PY'
import json, sys, urllib.request
repo, tag = sys.argv[1], sys.argv[2]
def get(url):
    req = urllib.request.Request(url, headers={"Accept": "application/vnd.github+json", "User-Agent": "acuens-synth-build"})
    with urllib.request.urlopen(req) as r:
        return json.load(r)
o = get("https://api.github.com/repos/%s/git/ref/tags/%s" % (repo, tag))["object"]
while o["type"] == "tag":
    o = get(o["url"])["object"]
print(o["sha"])
PY
    fi
}

# by hand only: pins acuens/ui to a release tag, its archive and the files deps.lock lists
update_deps() {
    local tag=${1:-} ver repo commit url tmp sha path re40='^[0-9a-f]{40}$'
    [ -n "$tag" ] || die "update-deps: name a release tag, e.g. ./build.sh update-deps v1.0.0"
    case $tag in
        v[0-9]*.[0-9]*.[0-9]*) ;;
        *) die "update-deps: '$tag' is not a release tag vMAJOR.MINOR.PATCH (branches are never pinned)" ;;
    esac
    ver=${tag#v}
    repo=$(lock_get repo) || die "$DEPS_LOCK: no repo"
    commit=$(tag_commit "$repo" "$tag") || die "update-deps: cannot look up $tag in $repo"
    [[ $commit =~ $re40 ]] || die "update-deps: $repo has no tag $tag"
    url=https://github.com/$repo/archive/$commit.tar.gz
    mkdir -p build/_deps
    tmp=build/_deps/.tmp-$$
    rm -rf "$tmp"
    mkdir -p "$tmp/tree"
    download "$url" "$tmp/archive.tar.gz" || { rm -rf "$tmp"; die "update-deps: cannot download $url"; }
    sha=$(sha256_of "$tmp/archive.tar.gz")
    tar -xzf "$tmp/archive.tar.gz" -C "$tmp/tree" --strip-components=1 || { rm -rf "$tmp"; die "update-deps: cannot unpack $url"; }
    if ! grep -q "#define AUI_VERSION \"$ver\"" "$tmp/tree/include/acuens_ui.h"; then
        rm -rf "$tmp"
        die "update-deps: $tag's include/acuens_ui.h is not AUI_VERSION $ver"
    fi
    {
        grep '^#' "$DEPS_LOCK" || true
        echo "repo $repo"
        echo "version $ver"
        echo "tag $tag"
        echo "commit $commit"
        echo "url $url"
        echo "tarball_sha256 $sha"
    } >"$tmp/deps.lock"
    while read -r sha path; do
        [ -n "$path" ] || continue
        [ -f "$tmp/tree/$path" ] || { rm -rf "$tmp"; die "update-deps: $tag has no $path"; }
        echo "file $(sha256_of "$tmp/tree/$path") $path" >>"$tmp/deps.lock"
    done <<EOF
$(lock_files)
EOF
    if cmp -s "$tmp/deps.lock" "$DEPS_LOCK"; then
        echo "update-deps: $repo $tag ($commit): deps.lock unchanged"
    else
        diff "$DEPS_LOCK" "$tmp/deps.lock" || true
        mv "$tmp/deps.lock" "$DEPS_LOCK"
        echo "update-deps: $repo $tag ($commit) pinned in deps.lock; review and commit it"
    fi
    rm -rf "$tmp"
}

# ---------------------------------------------------------------- building

compiler() {
    local cc=${CC:-cc}
    if [ "$OS" = windows ]; then
        cc=${CC:-gcc}
        "$cc" -dumpmachine 2>/dev/null | grep -Eq 'mingw|windows-gnu' ||
            die "on Windows, CC must be a MinGW-w64 gcc or clang (got $("$cc" -dumpmachine 2>&1))"
    fi
    echo "$cc"
}

is_clang() {
    local defs
    # read whole before matching (pipefail); the empty input from the shell, not /dev/null
    defs=$("$1" -dM -E -x c - </dev/null 2>/dev/null || true)
    case $defs in *__clang__*) return 0 ;; *) return 1 ;; esac
}

# the hardening of each system; $1: cli or studio
link_flags() {
    local cc=$2
    case $OS in
        linux)
            # No _GNU_SOURCE anywhere: glibc 2.38+ would redirect symbols past GLIBC_2.34.
            echo -fPIE -pie -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 \
                "-Wl,--gc-sections" "-Wl,-z,relro" "-Wl,-z,now" "-Wl,-z,noexecstack" -s ;;
        macos)
            echo "-mmacosx-version-min=$MACOS_MIN" -fstack-protector-strong -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2 "-Wl,-dead_strip" ;;
        windows)
            # static runtime pieces (no libgcc / libwinpthread DLLs), ASLR and DEP; the CLI takes
            # UTF-8 arguments through wmain, the studio is a GUI program. GCC assumes 32-byte
            # aligned stacks for AVX spills (the UI's AVX2 raster), Windows gives 16: unaligned
            # moves. Clang realigns the stack itself.
            local f="-static -s -Wl,--gc-sections -Wl,--dynamicbase -Wl,--nxcompat -Wl,--high-entropy-va"
            if [ "$1" = cli ]; then f="$f -municode"; else f="$f -mwindows"; fi
            if [ "$1" = studio ] && ! is_clang "$cc"; then f="$f -Wa,-muse-unaligned-vector-move"; fi
            echo "$f" ;;
    esac
}

sign_macos() {
    if [ "$OS" = macos ]; then
        strip "$1"
        codesign --force --sign - "$1" # strip invalidates the ad-hoc signature
    fi
}

build_cli() {
    local cc
    cc=$(compiler)
    mkdir -p build
    # shellcheck disable=SC2046
    "$cc" "${WARN[@]}" "${SECT[@]}" $(link_flags cli "$cc") -o "$CLI" src/as_cli.c "${CORE[@]}" -lm
    sign_macos "$CLI"
    echo "cli: $CLI $(wc -c < "$CLI" | tr -d ' ') bytes ($("$CLI" --version))"
}

# $1: output; $2: hardened (the release flags) or plain (a sanitizer build); the rest: more flags
compile_studio() {
    local cc out=$1 kind=$2 extra=() flags=''
    shift 2
    cc=$(compiler)
    deps_resolve
    mkdir -p build
    if [ "$OS" = macos ]; then extra=(-fobjc-arc); fi
    if [ "$kind" = hardened ]; then flags=$(link_flags studio "$cc"); fi
    # shellcheck disable=SC2086
    "$cc" "${WARN[@]}" -I"$UI/include" -I"$UI/src" "${SECT[@]}" ${extra[@]+"${extra[@]}"} $flags ${1+"$@"} \
        -o "$out" src/as_studio.c "${CORE[@]}" "${UI_SRC[@]}" "${STUDIO_PLAT[@]}" ${STUDIO_LIBS[@]+"${STUDIO_LIBS[@]}"} -lm
}

build_studio() {
    compile_studio "$STUDIO" hardened
    sign_macos "$STUDIO"
    echo "studio: $STUDIO $(wc -c < "$STUDIO" | tr -d ' ') bytes ($("$STUDIO" --version))"
}

build_sfx_object() {
    local cc extra=()
    cc=$(compiler)
    mkdir -p build
    # The object to embed: C called from audio callbacks, which no C++ exception crosses. On
    # ELF and Mach-O it carries no asynchronous unwind tables (0.6 KB; a -g build has its DWARF
    # frame information); Windows x64 keeps the SEH tables its ABI requires. Everywhere: no
    # compiler banner (.comment) and no jump tables (a switch of six cases: compares, without a
    # table of relocated offsets).
    extra=(-fno-ident -fno-jump-tables)
    if [ "$OS" != windows ]; then extra=(-fno-ident -fno-jump-tables -fno-asynchronous-unwind-tables); fi
    "$cc" "${WARN[@]}" ${extra[@]+"${extra[@]}"} -c -o build/as_sfx.o src/as_sfx.c
}

build_all() {
    build_cli
    build_studio
    build_sfx_object
    echo "sfx: build/as_sfx.o $(wc -c < build/as_sfx.o | tr -d ' ') bytes (src/as_sfx.c alone: no other source, no allocation)"
}

build_test() {
    local cc out=$1 extra=()
    shift
    cc=$(compiler)
    if [ $# -gt 0 ]; then extra=("$@"); fi
    "$cc" "${WARN[@]}" -Isrc ${extra[@]+"${extra[@]}"} -o "$out" test/test_dsp.c "${CORE[@]}" -lm
}

# $1: a -fsanitize= list
sanitizers_work() {
    local cc
    cc=$(compiler)
    mkdir -p build
    echo 'int main(void){return 0;}' > build/san_probe.c
    "$cc" "-fsanitize=$1" -o build/san_probe build/san_probe.c >/dev/null 2>&1 && ./build/san_probe
}

# ---------------------------------------------------------------- the commands

run_tests() {
    local py fuzz=${FUZZ:-3000} stress=${STRESS:-8}
    py=$(find_python) || die "test: needs Python 3.8+ (set PYTHON)"
    mkdir -p build
    build_test "build/test_dsp$EXE"
    "./build/test_dsp$EXE" --fuzz "$fuzz"
    if [ "$OS" = linux ] && [ "${SANITIZE:-1}" != 0 ]; then
        sanitizers_work address,undefined || die "test: the compiler cannot build with -fsanitize=address,undefined (SANITIZE=0 to skip)"
        build_test build/test_dsp_asan "${SAN[@]}"
        echo "test_dsp under ASan + UBSan:"
        ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1 ./build/test_dsp_asan --fuzz "$fuzz"
    fi
    build_all # never test a stale program
    "$py" -I test/cli_test.py "$CLI"
    ACUENS_SYNTH_NO_AUDIO=1 "$STUDIO" --selftest presets/custom_demo.asynth
    # the desk's threads at full tilt: the same source with its stress test compiled in
    compile_studio "build/acuens-synth-studio-stress$EXE" hardened -DAS_STUDIO_STRESS
    echo "studio stress, the hardened build:"
    ACUENS_SYNTH_NO_AUDIO=1 "./build/acuens-synth-studio-stress$EXE" --stress "$stress" presets/custom_demo.asynth
    rm -rf build/test-snapshots
    "$STUDIO" --snapshot build/test-snapshots --scale 1.5
    "$py" -I test/audit.py --png build/test-snapshots
    if [ "$OS" = linux ]; then
        if [ "${SANITIZE:-1}" != 0 ]; then
            # the desk's threads (worker, executor, a simulated audio device, the frames) under ASan + UBSan
            compile_studio build/acuens-synth-studio-asan plain -DAS_STUDIO_STRESS "${SAN[@]}"
            echo "studio stress under ASan + UBSan:"
            ACUENS_SYNTH_NO_AUDIO=1 ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1 \
                ./build/acuens-synth-studio-asan --stress "${STRESS:-20}" presets/custom_demo.asynth
        fi
        if [ "${TSAN:-0}" = 1 ]; then
            sanitizers_work thread || die "test: the compiler cannot build with -fsanitize=thread"
            compile_studio build/acuens-synth-studio-tsan plain -DAS_STUDIO_STRESS -O1 -g -fno-omit-frame-pointer -fsanitize=thread
            echo "studio stress under ThreadSanitizer:"
            ACUENS_SYNTH_NO_AUDIO=1 TSAN_OPTIONS=halt_on_error=1 ./build/acuens-synth-studio-tsan --stress "${STRESS:-20}" presets/custom_demo.asynth
        fi
        "$py" -I test/x11_mock_test.py "$STUDIO"
    fi
}

snapshot() {
    local dir=${1:-build/snapshots} py
    [ -x "$STUDIO" ] || build_studio
    "$STUDIO" --snapshot "$dir" --scale "${SCALE:-1.5}"
    if py=$(find_python); then "$py" -I test/audit.py --png "$dir"; fi
}

bench() {
    [ -x "$CLI" ] || build_cli
    "$CLI" bench
}

# the programs: size, libraries, hardening, self-tests
audit_binaries() {
    local py
    py=$(find_python) || die "audit: needs Python 3.8+"
    [ -x "$CLI" ] && [ -x "$STUDIO" ] && [ -f build/as_sfx.o ] || die "audit binaries: build first (./build.sh build)"
    "$py" -I test/audit.py --binaries build --os "$OS" --cli-max "$CLI_MAX" --studio-max "$STUDIO_MAX" --sfx-max "$SFX_MAX" \
        --glibc-max "$GLIBC_MAX" --macos-min "$MACOS_MIN"
    "$CLI" render A1 -o build/audit-a1.wav --verify-sync >/dev/null 2>&1 || die "audit binaries: the CLI's sync verification failed"
    ACUENS_SYNTH_NO_AUDIO=1 "$STUDIO" --selftest presets/custom_demo.asynth >/dev/null || die "audit binaries: the studio's --selftest failed"
    echo "audit binaries: sync verification and studio self-test PASS"
}

audit() {
    local py
    py=$(find_python) || die "audit: needs Python 3.8+"
    case ${1:-all} in
        binaries) audit_binaries ;;
        source)
            deps_resolve
            "$py" -I test/audit.py --source . --deps "$UI" ;;
        workflows) "$py" -I test/audit.py --workflows .github/workflows ;;
        privacy)
            if [ "${AUDIT_IDENTITY:-1}" = 0 ]; then "$py" -I test/audit.py --privacy . --any-author
            else "$py" -I test/audit.py --privacy .; fi ;;
        all)
            audit_binaries
            deps_resolve
            "$py" -I test/audit.py --source . --deps "$UI" --workflows .github/workflows
            audit privacy
            echo "audit: all gates PASS" ;;
        *) die "audit: unknown part $1 (binaries, source, workflows, privacy, all)" ;;
    esac
}

case ${1:-all} in
    build) build_all ;;
    test) run_tests ;;
    bench) bench ;;
    snapshot) snapshot "${2:-}" ;;
    audit) audit "${2:-all}" ;;
    deps) deps_resolve ;;
    update-deps) update_deps "${2:-}" ;;
    all) build_all; run_tests; bench; audit all ;;
    *) die "unknown command $1 (build, test, bench, snapshot, audit, deps, update-deps)" ;;
esac
