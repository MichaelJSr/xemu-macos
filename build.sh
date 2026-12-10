#!/usr/bin/env bash

set -e # exit if a command fails
set -o pipefail # Will return the exit status of make if it fails
set -o physical # Resolve symlinks when changing directory

MAKE_CMD=""
if command -v make >/dev/null 2>&1 && make --version 2>/dev/null | grep -q "GNU Make"; then
    MAKE_CMD="make"
elif command -v gmake >/dev/null 2>&1; then
    MAKE_CMD="gmake"
fi

project_source_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"

target_arch=$(uname -m)

package_windows() {
    rm -rf dist
    mkdir -p dist
    cp build/qemu-system-i386w.exe dist/xemu.exe
    python3 "${project_source_dir}/get_deps.py" dist/xemu.exe dist
}

package_wincross() {
    rm -rf dist
    mkdir -p dist
    cp build/qemu-system-i386w.exe dist/xemu.exe
    python3 ./scripts/gen-license.py --platform windows > dist/LICENSE.txt
}

# --- MoltenVK helpers (macOS) ---
# The Vulkan renderer is the default; volk dlopens libMoltenVK.dylib at
# runtime, so the build must (a) see Vulkan headers at configure time
# and (b) bundle a dylib at package time. ONE resolution rule serves
# both steps, in tier order: vendored macos-libs, /usr/local (Vulkan
# SDK / scripts/build-moltenvk.sh custom build), Homebrew.
#
# A dylib only counts if it contains the target arch: a single-arch
# system install (e.g. the custom arm64-only /usr/local build) must
# not short-circuit vendoring for a cross build — that silently
# disabled the whole Vulkan renderer for '-a x86_64' and broke the
# link via the UI's MetalFX references (hit 2026-07-05). The official
# release tar is universal, so the vendored copy satisfies any arch.
resolve_moltenvk() {
    local candidate
    for candidate in \
        "${PWD}/macos-libs/${target_arch}/opt/local/lib/libMoltenVK.dylib" \
        "/usr/local/lib/libMoltenVK.dylib" \
        "/opt/homebrew/lib/libMoltenVK.dylib"; do
        if [ -f "$candidate" ] && \
           lipo -archs "$candidate" 2>/dev/null | grep -qw "${target_arch}"; then
            echo "$candidate"
            return 0
        fi
    done
    return 1
}

# Download the pinned official MoltenVK release and vendor it into
# macos-libs. Always installs the headers (the release tar ships the
# full vulkan/ set, so no Homebrew vulkan-headers dependency); pass
# "dylib" to also install the dylib, or "headers" when a dylib exists
# in a headerless system location.
#
# The default below is the single home for the expected MoltenVK
# version: the macOS CI workflow reads it out of this file and asserts
# the packaged bundle's provenance line reports the same version, so a
# system dylib that shadows the vendored copy fails the job instead of
# shipping an untested driver.
vendor_moltenvk() {
    local what="$1"
    local ver="${XEMU_MOLTENVK_VERSION:-1.4.2}"
    local tmp
    tmp="$(mktemp -d)"
    echo "Vendoring MoltenVK v${ver} (${what}) into ${lib_prefix}..."
    curl -fsSL -o "${tmp}/MoltenVK-macos.tar" \
        "https://github.com/KhronosGroup/MoltenVK/releases/download/v${ver}/MoltenVK-macos.tar"
    tar -xf "${tmp}/MoltenVK-macos.tar" -C "${tmp}"
    mkdir -p "${lib_prefix}/include"
    cp -R "${tmp}/MoltenVK/MoltenVK/include/" "${lib_prefix}/include/"
    if [ "${what}" = "dylib" ]; then
        mkdir -p "${lib_prefix}/lib"
        cp "${tmp}/MoltenVK/MoltenVK/dynamic/dylib/macOS/libMoltenVK.dylib" \
           "${lib_prefix}/lib/libMoltenVK.dylib"
    fi
    rm -rf "${tmp}"
}

# KosmicKrisp pins: the Mesa tag, its commit, and the sha256 of the
# kosmickrisp-<tag>[-<respin>]-arm64.tar.xz asset that
# kosmickrisp-asset.yml publishes from them.
# scripts/build-kosmickrisp.sh reads the tag, sha and respin; arm64
# builds bundle the asset (resolve_kk). Bump them together in one
# commit (docs/RELEASING-macos.md).
kk_mesa_tag=mesa-26.3.1
kk_mesa_sha=fec8830e9c94b1d67f3d8469467d5529fb2978cd
kk_respin=
kk_asset_sha256=97458848468bb548c87787a74991b575ea3cf296359f1138ae634791c7196f07

# The KosmicKrisp dylib an arm64 bundle ships beside MoltenVK, into
# kk_dylib (kk_from: where it came from, for the provenance line):
# $XEMU_KK_PREFIX/lib (a dev build, e.g. ../kk/install-<tag>), else the
# pinned release asset, cached in macos-libs/arm64 and checked against
# kk_asset_sha256 on every build, downloaded when missing or different.
# Never a system copy.
resolve_kk() {
    if [ -n "${XEMU_KK_PREFIX}" ]; then
        kk_dylib="${XEMU_KK_PREFIX}/lib/libvulkan_kosmickrisp.dylib"
        kk_from="${kk_dylib}"
        if [ ! -f "${kk_dylib}" ]; then
            echo "Error: XEMU_KK_PREFIX has no lib/libvulkan_kosmickrisp.dylib" >&2
            exit 1
        fi
        return 0
    fi
    local release="kosmickrisp-${kk_mesa_tag}${kk_respin:+-${kk_respin}}"
    local dir="${PWD}/macos-libs/arm64"
    kk_from="${dir}/${release}-arm64.tar.xz"
    local sum
    sum=$(shasum -a 256 "${kk_from}" 2>/dev/null | awk '{ print $1 }' || true)
    if [ "${sum}" != "${kk_asset_sha256}" ]; then
        echo "Downloading ${release}-arm64.tar.xz..."
        curl -fsSL --retry 3 -o "${kk_from}.part" \
            "https://github.com/MichaelJSr/xemu-macos/releases/download/${release}/${release}-arm64.tar.xz"
        sum=$(shasum -a 256 "${kk_from}.part" | awk '{ print $1 }')
        if [ "${sum}" != "${kk_asset_sha256}" ]; then
            echo "Error: ${release}-arm64.tar.xz has sha256 ${sum}, not the pinned ${kk_asset_sha256}" >&2
            rm -f "${kk_from}.part"
            exit 1
        fi
        mv "${kk_from}.part" "${kk_from}"
    fi
    rm -rf "${dir}/${release}"
    mkdir -p "${dir}/${release}"
    tar -xJf "${kk_from}" -C "${dir}/${release}" lib/libvulkan_kosmickrisp.dylib \
        share/kosmickrisp/LICENSES
    kk_dylib="${dir}/${release}/lib/libvulkan_kosmickrisp.dylib"
    # LICENSE.txt's Mesa section is licenses/kosmickrisp (gen-license.py)
    if ! diff -r "${dir}/${release}/share/kosmickrisp/LICENSES" licenses/kosmickrisp >/dev/null; then
        echo "Error: licenses/kosmickrisp differs from ${release}'s share/kosmickrisp/LICENSES; copy the asset's over" >&2
        exit 1
    fi
}

# --- PGO (clang and GCC) ---
# Optional two-stage flow:
#   XEMU_PGO=generate ./build.sh   # build with -fprofile-generate
#   # run target games so profiles accumulate in the profile dir
#   XEMU_PGO=use ./build.sh        # rebuild with -fprofile-use
# Profile dir defaults to ${PWD}/pgo; override with XEMU_PGO_DIR.
#
# Two mechanisms, selected by the family of the compiler this build
# will actually use. They must never be mixed: each silently ignores
# the other's artifacts.
#   clang/LLVM: writes *.profraw, merged into default.profdata with
#     llvm-profdata (${profdata_prefix} is "xcrun " on Darwin, empty
#     elsewhere — expanded unquoted so the prefix word-splits).
#   GCC (stock MSYS2 MINGW64, distro Linux): writes *.gcda that
#     -fprofile-use reads straight out of the directory — no merge
#     step, no llvm-profdata. GCC mangles the .gcda name from the
#     object's absolute path, so the generate and use stages must
#     build in the same build/ dir (this script always does).
# The Windows arm never sets CC, so "cc" there is GCC on a stock
# MSYS2 install; before this probe existed, XEMU_PGO=use handed the
# committed macOS default.profdata to GCC, which found no matching
# .gcda and built with no profile at all while announcing success.
# LTO stays enabled wherever the platform arm enables it (Darwin
# and Linux), so profile guidance crosses translation units
# there; both Windows arms withhold LTO for the reasons in the
# release-flags case below, so a Windows PGO build is
# per-translation-unit only.
pgo_compiler_family() {
    # Ask the compiler itself. __clang__ is predefined only by clang,
    # while clang also predefines __GNUC__ — so a __GNUC__ test would
    # misclassify it. ${CC:-cc} is unquoted so a CC with flags (e.g.
    # "cc -m64") still works. Deliberately NOT piped into grep: under
    # 'set -o pipefail' a grep -q that exits on the first match can
    # SIGPIPE the compiler mid-output and turn a clang toolchain into
    # a "gcc" verdict (same class of trap as the xemu-history row
    # "build.sh shell traps (PGO merge-skip, set -e glob, pipefail)").
    local defs
    defs=$(${CC:-cc} -dM -E - </dev/null 2>/dev/null || true)
    case "${defs}" in
    *__clang__*) echo clang ;;
    *)           echo gcc ;;
    esac
}

# One key out of the profile's PROVENANCE (sdk, date, commit), which a
# Darwin XEMU_PGO=generate run records and the use build's merge of its
# profiles moves into place. The SDK's libc++ headers enter every C++
# function's CFG hash, so a profile trained on another SDK leaves
# glslang and the rest of the C++ unprofiled; C is unaffected.
pgo_provenance() {
    awk -F= -v key="${2}" '{ sub(/\r$/, "") } $1 == key { print $2; exit }' "${1}"
}

setup_pgo() {
    [ -n "${XEMU_PGO}" ] || return 0
    local pgo_dir="${XEMU_PGO_DIR:-${PWD}/pgo}"
    local family
    family="$(pgo_compiler_family)"
    mkdir -p "${pgo_dir}"
    case "${XEMU_PGO}" in
    generate)
        local gen_flags="-fprofile-generate=${pgo_dir}"
        if [ "${family}" = "gcc" ]; then
            # xemu is heavily multithreaded (vCPU, PFIFO, audio,
            # vblank threads), and GCC's default counter update is
            # non-atomic: concurrent increments are lost and the
            # profile degrades into noise. clang's IR-PGO counters
            # need no such flag.
            gen_flags="${gen_flags} -fprofile-update=atomic"
        fi
        sys_cflags="${sys_cflags} ${gen_flags}"
        sys_ldflags="${sys_ldflags:-} ${gen_flags}"
        echo "PGO: profile-generate build (${family}); profiles will land in ${pgo_dir}"
        # The record stays pending until a use build merges this run's
        # profiles, so an abandoned retrain leaves PROVENANCE describing
        # the profile actually in default.profdata. macos_sdk_ver is set
        # by the Darwin arm only: Linux and Windows runs write nothing.
        if [ "${family}" = "clang" ] && [ -n "${macos_sdk_ver:-}" ]; then
            printf 'sdk=%s\ndate=%s\ncommit=%s\n' "${macos_sdk_ver}" \
                "$(date +%Y-%m-%d)" \
                "$(git -C "${project_source_dir}" describe --always --dirty 2>/dev/null || echo unknown)" \
                > "${pgo_dir}/PROVENANCE.pending"
            echo "PGO: wrote ${pgo_dir}/PROVENANCE.pending (SDK ${macos_sdk_ver}); the use build's merge moves it to PROVENANCE"
        fi
        ;;
    use)
        if [ "${family}" = "gcc" ]; then
            local have_gcda
            have_gcda=$(find "${pgo_dir}" -name '*.gcda' \
                        -print -quit 2>/dev/null || true)
            if [ -z "${have_gcda}" ]; then
                echo "PGO: no GCC profiles (*.gcda) in ${pgo_dir}; run XEMU_PGO=generate with this toolchain first."
                if [ -f "${pgo_dir}/default.profdata" ]; then
                    # The committed profile is a clang IR profile from
                    # the macOS training run. GCC cannot read it, so
                    # say so rather than building unprofiled and
                    # calling it a PGO build.
                    echo "PGO: ignoring ${pgo_dir}/default.profdata — that is a clang/LLVM profile and GCC cannot read it."
                fi
                exit 1
            fi
            # -fprofile-correction tolerates the counter races that
            # survive a threaded run; -fprofile-partial-training keeps
            # never-executed functions optimized for speed instead of
            # size (a game-run profile only covers part of the tree);
            # the two -Wno- flags make sources that moved since the
            # training run degrade to unprofiled the way clang does
            # (coverage-mismatch is an error by default in GCC).
            local use_flags="-fprofile-use=${pgo_dir} -fprofile-correction"
            use_flags="${use_flags} -fprofile-partial-training"
            use_flags="${use_flags} -Wno-missing-profile -Wno-coverage-mismatch"
            sys_cflags="${sys_cflags} ${use_flags}"
            sys_ldflags="${sys_ldflags:-} -fprofile-use=${pgo_dir}"
            echo "PGO: profile-use build (gcc) reading *.gcda from ${pgo_dir}"
            return 0
        fi
        # Re-merge when any .profraw is newer than the existing
        # profdata — otherwise a retrain silently loses to a stale
        # committed default.profdata (bit us 2026-07-04: the first
        # use-build after retraining ran on the old profile because
        # this only merged when profdata was absent).
        local newest_raw
        newest_raw=$(ls -t "${pgo_dir}"/*.profraw 2>/dev/null | head -1 || true)
        if [ -n "${newest_raw}" ] && \
           { [ ! -f "${pgo_dir}/default.profdata" ] || \
             [ "${newest_raw}" -nt "${pgo_dir}/default.profdata" ]; }; then
            ${profdata_prefix}llvm-profdata merge \
                -output="${pgo_dir}/default.profdata" "${pgo_dir}"/*.profraw
            # Merged (set -e stops on a failed merge): the generate
            # run's record now describes default.profdata.
            if [ -n "${macos_sdk_ver:-}" ] && \
               [ -f "${pgo_dir}/PROVENANCE.pending" ]; then
                mv -f "${pgo_dir}/PROVENANCE.pending" "${pgo_dir}/PROVENANCE"
                echo "PGO: ${pgo_dir}/PROVENANCE updated for the merged profile"
            fi
        fi
        if [ ! -f "${pgo_dir}/default.profdata" ]; then
            echo "PGO: no clang profiles found in ${pgo_dir}"
            local gcda
            gcda=$(find "${pgo_dir}" -name '*.gcda' \
                   -print -quit 2>/dev/null || true)
            if [ -n "${gcda}" ]; then
                # Wrong family, not an empty dir: the profile in there
                # was produced by a GCC build and clang cannot read it.
                echo "PGO: ${pgo_dir} holds GCC *.gcda profiles; re-run XEMU_PGO=generate with this clang toolchain."
            fi
            exit 1
        fi
        sys_cflags="${sys_cflags} -fprofile-use=${pgo_dir}/default.profdata"
        sys_ldflags="${sys_ldflags:-} -fprofile-use=${pgo_dir}/default.profdata"
        echo "PGO: profile-use build using ${pgo_dir}/default.profdata"
        local prof_sdk=""
        if [ -n "${macos_sdk_ver:-}" ] && [ -f "${pgo_dir}/PROVENANCE" ]; then
            prof_sdk="$(pgo_provenance "${pgo_dir}/PROVENANCE" sdk)"
        fi
        if [ -n "${prof_sdk}" ] && [ "${prof_sdk}" != "${macos_sdk_ver}" ]; then
            local msg="PGO: profile trained on SDK ${prof_sdk}, building with ${macos_sdk_ver}: C++ (glslang, ui/xui, toml++, VMA) loses its profile; build with SDKROOT set to a MacOSX${prof_sdk}.sdk, or retrain on this SDK"
            echo "*** ${msg}"
            # A runner-image SDK bump shows on the CI run page
            [ -z "${GITHUB_ACTIONS:-}" ] || echo "::warning::${msg}"
        fi
        ;;
    *)
        echo "PGO: unknown XEMU_PGO value '${XEMU_PGO}' (want 'generate' or 'use')"
        exit 1
        ;;
    esac
}

# Post-build profile-staleness report (XEMU_PGO=use only). A profile
# that no longer matches the source degrades silently: clang drops
# guidance per function and the build stays green. A bare "any hash
# mismatch" grep is not a detector — straight-line edits leave the
# IR-PGO CFG hash unchanged, so small-but-real drift reads as zero —
# so weight the diagnostics against the hot-function set and pair them
# with a commits-since-retrain age on the hot paths. Warning only: the
# profile drifts with every hot-path commit, so a fatal gate would fail
# every build between retrains.
#
# awk reads build.log directly and carries every counter to END: no
# pipe and no early-exit reader, so pipefail has nothing to misreport
# (the trap that reddened CI twice — see the xemu-history row
# "build.sh shell traps (PGO merge-skip, set -e glob, pipefail)").
check_pgo_staleness() {
    [ "${XEMU_PGO:-}" = "use" ] || return 0
    [ -f build.log ] || return 0

    # The diagnostics matched below are clang's wording. GCC reports
    # drift as "profile count data file not found" / "the control flow
    # of function ... does not match its profile data", so this parser
    # would score a GCC build 0/0 and that zero would read as a clean
    # profile. Say what it is instead of reporting a number that is
    # not measured.
    if [ "$(pgo_compiler_family)" = "gcc" ]; then
        echo "PGO staleness: GCC profile — report not implemented (clang diagnostics only); check the build log for -Wcoverage-mismatch / -Wmissing-profile."
        return 0
    fi

    local summary mism hotmism unpro hotunpro hotnames
    summary=$(awk '
        {
            name = ""; kind = ""
            i = index($0, "(hash mismatch) ")
            if (i > 0) {
                split(substr($0, i + 16), a, " "); name = a[1]; kind = "mismatch"
            } else {
                i = index($0, "no profile data available for function ")
                if (i > 0) {
                    split(substr($0, i + 39), a, " ")
                    name = a[1]; kind = "unprofiled"
                }
            }
            if (name == "") { next }
            gsub(/[^A-Za-z0-9_].*$/, "", name)
            if (name == "") { next }
            if (seen[kind "|" name]++) { next }
            hot = (name ~ /^(cpu_exec|helper_|tlb_|tcg_|pgraph_)/)
            if (kind == "mismatch") {
                mism++
                if (hot) {
                    hotmism++
                    if (length(hotlist) < 300) { hotlist = hotlist " " name }
                }
            } else {
                unpro++
                if (hot) { hotunpro++ }
            }
        }
        END { printf "%d %d %d %d%s\n", mism+0, hotmism+0, unpro+0, hotunpro+0, hotlist }
    ' build.log)
    read -r mism hotmism unpro hotunpro hotnames <<<"${summary}"

    # Retrain point: the commit that last touched the committed profile
    # (the profile itself: a commit to pgo/PROVENANCE alone is no retrain).
    local retrain_ref="" retrain_desc="unknown" commits="n/a"
    if git -C "${project_source_dir}" rev-parse --git-dir >/dev/null 2>&1; then
        retrain_ref=$(git -C "${project_source_dir}" log -1 --format=%H \
                      -- pgo/default.profdata 2>/dev/null || true)
    fi
    # No git (CI builds from a source tarball): the merged profile's record.
    local prov="${XEMU_PGO_DIR:-${PWD}/pgo}/PROVENANCE"
    if [ -z "${retrain_ref}" ] && [ -f "${prov}" ]; then
        retrain_desc="$(pgo_provenance "${prov}" commit) $(pgo_provenance "${prov}" date)"
    fi
    if [ -n "${retrain_ref}" ]; then
        retrain_desc=$(git -C "${project_source_dir}" log -1 \
                       --format='%h %ad' --date=short "${retrain_ref}" \
                       2>/dev/null || true)
        # Only claim a count when the ref actually resolved: `git log |
        # wc -l` prints 0 even when git errored out, which would read as
        # "freshly retrained" on a tree git can't inspect.
        if [ -n "${retrain_desc}" ]; then
            commits=$(git -C "${project_source_dir}" log --oneline \
                      "${retrain_ref}..HEAD" -- accel/tcg tcg target/i386 \
                      hw/xbox 2>/dev/null | wc -l | tr -d ' ' || true)
        fi
    fi
    [ -n "${retrain_desc}" ] || retrain_desc="unknown"

    echo "PGO staleness: retrained at ${retrain_desc}, ${commits} commits since on hot paths (accel/tcg tcg target/i386 hw/xbox); ${mism} CFG-hash mismatches (${hotmism} hot), ${unpro} unprofiled functions (${hotunpro} hot)"
    if [ "${hotmism:-0}" -gt 0 ]; then
        echo "*** PGO WARNING: hot-path functions lost their profile to a CFG-hash mismatch:${hotnames}"
        echo "*** Retrain before shipping: XEMU_PGO=generate ./build.sh, run the corpus, XEMU_PGO=use ./build.sh"
    fi
}

# Read one key out of a wrap file's [wrap-git] section (section-aware so
# a [provide]/[update] key of the same name cannot win; tolerates CRLF).
wrap_field() {
    awk -v key="${2}" '
        { sub(/\r$/, "") }
        /^[[:space:]]*\[/ { in_git = ($0 ~ /^[[:space:]]*\[wrap-git\][[:space:]]*$/); next }
        in_git && $0 ~ ("^[[:space:]]*" key "[[:space:]]*=") {
            sub(/^[^=]*=[[:space:]]*/, "")
            sub(/[[:space:]]+$/, "")
            print
            exit
        }
    ' "${1}"
}

# Configure-time wrap-drift check. A bumped .wrap does not re-checkout
# an existing subprojects/<name>: meson keeps building whatever is on
# disk, so a local build silently stops being the one CI ships (hit
# 2026-09 with glslang — the wrap said 16.5.0, the checkout was still
# 16.2.0, and the SPIR-V cache key went with the checkout). Read-only,
# a warning only, and never fatal.
check_wrap_drift() {
    command -v git >/dev/null 2>&1 || return 0
    [ -d "${project_source_dir}/subprojects" ] || return 0

    for wrap in "${project_source_dir}"/subprojects/*.wrap; do
        [ -f "${wrap}" ] || continue
        grep -q '^[[:space:]]*\[wrap-git\]' "${wrap}" || continue

        wrap_name="$(basename "${wrap}" .wrap)"
        wrap_rev="$(wrap_field "${wrap}" revision)"
        wrap_dir="$(wrap_field "${wrap}" directory)"
        [ -n "${wrap_rev}" ] || continue
        [ "${wrap_rev}" != "head" ] || continue
        [ -n "${wrap_dir}" ] || wrap_dir="${wrap_name}"

        # Only an actual checkout can drift; a missing or non-git
        # directory means the subproject was never cloned.
        wrap_path="${project_source_dir}/subprojects/${wrap_dir}"
        [ -e "${wrap_path}/.git" ] || continue

        head_sha="$(git -C "${wrap_path}" rev-parse HEAD 2>/dev/null || true)"
        [ -n "${head_sha}" ] || continue

        # The wrap revision is a full sha, a short sha or a tag.
        case "${head_sha}" in
            "${wrap_rev}"*) continue ;;
        esac
        want_sha="$(git -C "${wrap_path}" rev-parse --verify --quiet "${wrap_rev}^{commit}" 2>/dev/null || true)"
        if [ "${want_sha}" = "${head_sha}" ]; then
            continue
        fi

        echo "*** Warning: subproject '${wrap_name}' checkout is ${head_sha}, ${wrap_name}.wrap pins ${wrap_rev}; run: build/pyvenv/bin/meson subprojects update --reset ${wrap_name}" >&2
    done
    return 0
}

package_macos() {
    rm -rf dist

    # Copy in executable
    mkdir -p dist/xemu.app/Contents/MacOS/
    exe_path=dist/xemu.app/Contents/MacOS/xemu
    lib_path=dist/xemu.app/Contents/Libraries/${target_arch}
    lib_rpath=../Libraries/${target_arch}
    cp build/qemu-system-i386 ${exe_path}

    # Copy in in executable dylib dependencies
    dylibbundler -cd -of -b -x dist/xemu.app/Contents/MacOS/xemu \
        -d ${lib_path}/ \
        -p "@executable_path/${lib_rpath}/" \
        -s ${PWD}/macos-libs/${target_arch}/opt/local/lib/ \
        -s /usr/local/lib/ \
        -s /opt/homebrew/lib/

    # Fixup some paths dylibbundler missed
    for dep in $(otool -L "$exe_path" | grep -e '/opt/local/' | cut -d' ' -f1); do
      dep_basename="$(basename $dep)"
      new_path="@executable_path/${lib_rpath}/${dep_basename}"
      echo "Fixing $exe_path dependency $dep_basename -> $new_path"
      install_name_tool -change "$dep" "$new_path" "$exe_path"
    done

    # (loop variable deliberately distinct from lib_path — shadowing it
    # left the variable pointing at the last dylib after the loop)
    for dylib in "${lib_path}"/*.dylib; do
      for dep in $(otool -L "$dylib" | grep -e '/opt/local/' | cut -d' ' -f1); do
        dep_basename="$(basename $dep)"
        new_path="@rpath/${dep_basename}"
        echo "Fixing $dylib dependency $dep_basename -> $new_path"
        install_name_tool -change "$dep" "$new_path" "$dylib"
        codesign -s - -f "${dylib}"
      done
    done

    # Strip duplicate/stale rpaths left by dylibbundler; macOS 26+ dyld
    # rejects binaries with duplicate LC_RPATH entries.
    for rpath in $(otool -l "$exe_path" | awk '/cmd LC_RPATH/{getline;getline;print $2}'); do
      install_name_tool -delete_rpath "$rpath" "$exe_path" 2>/dev/null || true
    done
    install_name_tool -add_rpath "@executable_path/${lib_rpath}/" "$exe_path"

    # Bundle MoltenVK for Vulkan support (loaded at runtime by Volk via dlopen).
    # The binary's LC_RPATH already points to the Libraries directory, so
    # dlopen("libMoltenVK.dylib") will find it there. Same tier walk +
    # arch rule as the configure-time resolution (resolve_moltenvk),
    # re-run here because the two can drift between configure and
    # package on a changed system.
    moltenvk_src="$(resolve_moltenvk || true)"
    if [ -n "$moltenvk_src" ]; then
      moltenvk_dst="${lib_path}/libMoltenVK.dylib"
      # Provenance: which MoltenVK is being shipped matters — a local
      # /usr/local install (custom build) can silently shadow the
      # vendored copy, and driver-version drift between the tested
      # binary and the released binary is exactly how the prefill
      # pink-tile class of bug escapes testing. Log version + UUID.
      # awk reads all input (no early pipe close): grep -m1 here made
      # strings exit on SIGPIPE, which pipefail turned into a failed
      # pipeline, so the old `|| echo unknown` fired even on a match.
      moltenvk_bundled_ver=$(strings "$moltenvk_src" | \
          awk '/^[0-9]+\.[0-9]+\.[0-9]+$/ && !v {v=$0} END {print (v ? v : "unknown")}')
      # Same no-early-exit rule as the version line above: grep -m1
      # closes the pipe early, dwarfdump dies with SIGPIPE, and pipefail
      # fails the substitution under set -e.
      moltenvk_uuid=$(dwarfdump --uuid "$moltenvk_src" 2>/dev/null | \
          awk -v arch="($target_arch)" 'index($0, arch) && !u {u=$2} END {print u}')
      echo "Bundling MoltenVK from $moltenvk_src (version ${moltenvk_bundled_ver}, ${target_arch} UUID ${moltenvk_uuid:-n/a})"
      cp "$moltenvk_src" "$moltenvk_dst"
      install_name_tool -id "@rpath/libMoltenVK.dylib" "$moltenvk_dst"
      codesign -s - -f "$moltenvk_dst"
    else
      # The Vulkan renderer is the default (and the MetalFX / Metal
      # presentation paths depend on it); an app bundle without
      # MoltenVK is broken for this fork. The compile step should
      # have vendored it — treat absence as a build error rather
      # than shipping a silently degraded bundle.
      echo "Error: libMoltenVK.dylib not found; cannot bundle Vulkan support." >&2
      echo "Re-run ./build.sh (it auto-downloads MoltenVK), or install it to /usr/local/lib or via 'brew install molten-vk'." >&2
      exit 1
    fi

    # KosmicKrisp, arm64 only (resolve_kk). The asset's install name is
    # @rpath already; a dev install's is absolute.
    if [ "$target_arch" == "arm64" ]; then
      kk_dst="${lib_path}/libvulkan_kosmickrisp.dylib"
      kk_ver=$(strings "$kk_dylib" | \
          awk '/^Mesa [0-9]/ && !v {v=$0} END {print (v ? v : "unknown")}')
      echo "Bundling KosmicKrisp from ${kk_from} (${kk_ver})"
      cp "$kk_dylib" "$kk_dst"
      if [ "$(otool -D "$kk_dst" | tail -n 1)" != "@rpath/libvulkan_kosmickrisp.dylib" ]; then
        install_name_tool -id "@rpath/libvulkan_kosmickrisp.dylib" "$kk_dst"
      fi
      codesign -s - -f "$kk_dst"
    fi

    # Copy in runtime resources
    mkdir -p dist/xemu.app/Contents/Resources

    # Generate icon file
    mkdir -p xemu.iconset
    for r in 16 32 128 256 512; do cp "${project_source_dir}/ui/icons/xemu_${r}x${r}.png" "xemu.iconset/icon_${r}x${r}.png"; done
    iconutil --convert icns --output dist/xemu.app/Contents/Resources/xemu.icns xemu.iconset

    cp Info.plist dist/xemu.app/Contents/

    if [[ -e "${project_source_dir}/XEMU_VERSION" ]]; then
      xemu_version="$(cat ${project_source_dir}/XEMU_VERSION | cut -f1 -d-)"
    elif git -C "${project_source_dir}" rev-parse --git-dir >/dev/null 2>&1; then
      # Git checkout (worktrees too, where .git is a file) without a release
      # tarball: mirror scripts/xemu-version.sh so the bundle reports the tag
      # it was built from instead of 0.0.0.
      xemu_version="$(git -C "${project_source_dir}" describe --tags --match 'v*' 2>/dev/null | cut -c 2- | cut -f1 -d- || true)"
      [[ -n "${xemu_version}" ]] || xemu_version="0.0.0"
    else
      xemu_version="0.0.0"
    fi

    plutil -replace CFBundleShortVersionString -string "${xemu_version}" dist/xemu.app/Contents/Info.plist
    plutil -replace CFBundleVersion            -string "${xemu_version}" dist/xemu.app/Contents/Info.plist

    # Ad-hoc signing for local builds. MAP_JIT / TCG works under ad-hoc
    # without hardened runtime, so we don't need to apply the
    # `allow-jit` entitlement here. `--deep` re-signs all bundled
    # dylibs (SDL3, MoltenVK, etc.) with the same ad-hoc identity as
    # the main binary so dyld's same-team-ID check is satisfied.
    # `--preserve-metadata=entitlements,...` is a no-op on a fresh
    # build and preserves anything upstream may have embedded.
    #
    # For notarized/distributable builds, use `scripts/sign-macos-
    # release.sh`, which enables the hardened runtime and applies
    # `xemu.entitlements` (allow-jit + allow-unsigned-executable-memory)
    # consistently across every binary in the bundle.
    #
    # Opt-in via XEMU_CODESIGN_ENTITLEMENTS=1 if you specifically need
    # hardened-runtime behavior locally (rare).
    if [[ "${XEMU_CODESIGN_ENTITLEMENTS:-0}" == "1" \
          && -f "${project_source_dir}/xemu.entitlements" ]]; then
      # Re-sign every bundled dylib with hardened runtime + entitlements
      # first so they have a matching signing policy to the main exe.
      # Without this, dyld rejects the main binary with
      # "mapping process and mapped file have different Team IDs".
      find dist/xemu.app/Contents/Libraries -name '*.dylib' -print0 | \
        while IFS= read -r -d '' dyl; do
          codesign --force --sign - \
                   --entitlements "${project_source_dir}/xemu.entitlements" \
                   --options runtime "${dyl}"
        done
      codesign --force --deep --sign - \
               --entitlements "${project_source_dir}/xemu.entitlements" \
               --options runtime "${exe_path}"
    else
      codesign --force --deep \
               --preserve-metadata=entitlements,requirements,flags,runtime \
               --sign - "${exe_path}"
    fi
    { cat "macos-libs/${target_arch}/INSTALLED"
      echo "MoltenVK=${moltenvk_bundled_ver}"
      [ "$target_arch" != "arm64" ] || echo "KosmicKrisp=${kk_ver#Mesa }"
    } > build/license-versions.txt
    python3 ./scripts/gen-license.py --version-file=build/license-versions.txt > dist/LICENSE.txt
}

package_linux() {
    rm -rf dist
    mkdir -p dist
    cp build/qemu-system-i386 dist/xemu
    if test -e "${project_source_dir}/XEMU_LICENSE"; then
      cp "${project_source_dir}/XEMU_LICENSE" dist/LICENSE.txt
    else
      python3 ./scripts/gen-license.py > dist/LICENSE.txt
    fi
}

postbuild=''
build_cflags=''
default_job_count='12'
sys_ldflags=''

get_job_count () {
	if command -v 'nproc' >/dev/null
	then
		nproc
	else
		case "$(uname -s)" in
			'Linux')
				egrep "^processor" /proc/cpuinfo | wc -l
				;;
			'FreeBSD')
				sysctl -n hw.ncpu
				;;
			'Darwin')
				sysctl -n hw.logicalcpu 2>/dev/null \
				|| sysctl -n hw.ncpu
				;;
			'MSYS_NT-'*|'CYGWIN_NT-'*|'MINGW'*'_NT-'*)
				if command -v 'wmic' >/dev/null
				then
					wmic cpu get NumberOfLogicalProcessors/Format:List \
						| grep -m1 '=' | cut -f2 -d'='
				else
					echo "${NUMBER_OF_PROCESSORS:-${default_job_count}}"
				fi
				;;
			*)
				echo "${default_job_count}"
				;;
		esac
	fi
}

job_count="$(get_job_count)" 2>/dev/null
job_count="${job_count:-${default_job_count}}"
debug=""
opts=""
platform="$(uname -s)"

while [ ! -z "${1}" ]
do
    case "${1}" in
    '-j'*)
        job_count="${1:2}"
        shift
        ;;
    '--debug')
        debug="y"
        shift
        ;;
    '-p'*)
        platform="${2}"
        shift 2
        ;;
    '-a'*)
        target_arch="${2}"
        shift 2
        ;;
    *)
        break
        ;;
    esac
done

target="qemu-system-i386"
if test ! -z "$debug"; then
    build_cflags='-DXEMU_DEBUG_BUILD=1'
    opts="--enable-debug --enable-trace-backends=log"
else
    case "$platform" in
    win64*|MINGW*|MSYS*)
        # Don't force LTO on Windows targets. The CI workflows own
        # the per-toolchain LTO strategy there: x86_64 uses GCC
        # (b_lto_mode=thin is a meson setup error on GCC; the
        # workflow passes -flto-incremental itself) and arm64
        # llvm-mingw ThinLTO breaks the qemu_build_not_reached_always
        # elision (see the FIXME in build-windows.yml) — with LTO
        # forced here, the arm64 release link failed exactly that
        # way. The LTO-independent knobs are kept.
        opts="$opts -Dqom_cast_debug=false -Dtrace_backends=nop"
        # x86_64 builds take the Darwin/Linux -O3 and no stack
        # protector, native and cross. The 2026-09 "6-10 s after
        # launch" crash once blamed on this flip was SDL's
        # WIN_OpenClipboard race (subprojects/packagefiles); the plan's
        # 7.3 protocol was clean on both -O2 and -O3 (6 launches each,
        # 2026-10-18). arm64 (llvm-mingw, untested on hardware here)
        # stays at -O2.
        case "$platform" in
        win64-cross) win_arch="${CROSSPREFIX%%-*}" ;;
        # MSYS2's own runtime is x86_64 even in a CLANGARM64 shell
        *) win_arch="${MSYSTEM_CARCH:-$(uname -m)}" ;;
        esac
        if [ "$win_arch" = "x86_64" ]; then
            opts="$opts -Doptimization=3 -Dstack_protector=disabled"
        fi
        ;;
    *)
        opts="$opts -Db_lto=true -Db_lto_mode=thin -Db_thinlto_cache=true -Db_thinlto_cache_dir=.lto-cache"
        opts="$opts -Doptimization=3 -Dqom_cast_debug=false"
        opts="$opts -Dtrace_backends=nop -Dstack_protector=disabled"
        ;;
    esac
fi

most_recent_macosx_sdk_ver () {
  local min_ver="${1}"
  # The active toolchain's own SDK first: a newer one beside it (the
  # macos-26 runner image ships a beta Command Line Tools SDK 27) can
  # hold .tbd files its linker can't read ("tapi error: malformed file").
  local xc_path xc_ver
  xc_path="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null)"
  xc_ver="$(xcrun --sdk macosx --show-sdk-version 2>/dev/null)"
  if [ -n "${xc_ver}" ] && test -d "${xc_path}" && \
     LC_ALL=C awk 'BEGIN {exit ('${xc_ver}' < '${min_ver}')}'; then
    echo "${xc_path}"
    return
  fi
  local macos_sdk_base=/Library/Developer/CommandLineTools/SDKs
  local sdks=("${macos_sdk_base}"/MacOSX[0-9]*.[0-9]*.sdk)
  for i in "${!sdks[@]}"; do
    local newval="${sdks[i]##${macos_sdk_base}/MacOSX}"
    sdks[$i]="${newval%%.sdk}"
  done

  IFS=$'\n' sdks=($(sort -nr <<<"${sdks[*]}"))
  unset IFS

  local newest_sdk_ver="${sdks[0]}"

  local sdk_path="${macos_sdk_base}/MacOSX${newest_sdk_ver}.sdk"
  if ! test -d "${sdk_path}"; then
    echo ""
    return
  fi

  if ! LC_ALL=C awk 'BEGIN {exit ('${newest_sdk_ver}' < '${min_ver}')}'; then
    echo ""
    return
  fi
  echo "${sdk_path}"
}

case "$platform" in # Adjust compilation options based on platform
    Linux)
        echo 'Compiling for Linux...'
        sys_cflags='-Wno-error=redundant-decls'
        opts="$opts --disable-werror"
        profdata_prefix=""
        setup_pgo
        postbuild='package_linux'
        ;;
    FreeBSD)
        echo 'Compiling for FreeBSD...'
        sys_cflags='-Wno-error=redundant-decls'
        opts="$opts --disable-werror"
        postbuild='package_linux'
        ;;
    Darwin)
        echo "Compiling for MacOS for $target_arch..."
        # A pre-existing build/ configured for a different arch is
        # silently reused by configure (no wipe outside its marker
        # window), and its stale config-meson.cross -arch wins over
        # the exported flags — an '-a x86_64' run then "succeeds"
        # with a pure arm64 binary (hit 2026-07-05). Force a clean
        # configure on arch change.
        if [ -f build/config-meson.cross ] && \
           ! grep -q "'${target_arch}'" build/config-meson.cross; then
            echo "build/ was configured for a different arch; cleaning for ${target_arch}"
            rm -rf build
        fi
        if [ "$target_arch" == "arm64" ]; then
            macos_min_ver=14.0
        elif [ "$target_arch" == "x86_64" ]; then
            macos_min_ver=12.7.5
        else
            echo "Unsupported arch $target_arch"
            exit 1
        fi

        # SDKROOT (Apple's own variable) wins when it names an SDK: a PGO
        # retrain sets it to CI's SDK so the C++ profile hashes match.
        sdk_from=""
        if [ -n "${SDKROOT:-}" ] && [ -f "${SDKROOT}/SDKSettings.plist" ]; then
          sdk="${SDKROOT}"
          sdk_from=" (from SDKROOT)"
        else
          [ -z "${SDKROOT:-}" ] || echo "Ignoring SDKROOT=${SDKROOT}: no SDKSettings.plist there"
          sdk="$(most_recent_macosx_sdk_ver ${macos_min_ver})"
        fi
        if [[ -z "${sdk}" ]]; then
          echo "SDK >= ${macos_min_ver} not found. Install Xcode Command Line Tools"
          exit 1
        fi
        # plutil, not xcrun: xcrun --show-sdk-version can't look up a
        # Command Line Tools SDK by path.
        macos_sdk_ver="$(plutil -extract Version raw "${sdk}/SDKSettings.plist" 2>/dev/null || true)"
        echo "macOS SDK ${macos_sdk_ver:-unknown}: ${sdk}${sdk_from}"
        if [ -n "${sdk_from}" ] && [ -n "${macos_sdk_ver}" ] && \
           ! LC_ALL=C awk 'BEGIN {exit ('${macos_sdk_ver}' < '${macos_min_ver}')}'; then
          echo "SDKROOT's SDK ${macos_sdk_ver} is older than ${macos_min_ver}"
          exit 1
        fi
        if [ -n "${macos_sdk_ver}" ] && [ "${macos_sdk_ver%%.*}" -lt 26 ] 2>/dev/null; then
          echo "*** Warning: SDK ${macos_sdk_ver} predates macOS 26: MetalFX frame interpolation is compiled out"
        fi

        python3 ./scripts/download-macos-libs.py ${target_arch}
        lib_prefix=${PWD}/macos-libs/${target_arch}/opt/local

        # Vulkan (MoltenVK): the renderer defaults to Vulkan, so a
        # usable libMoltenVK.dylib is required. Prefer deliberate
        # system installs (tier walk + arch rule in resolve_moltenvk
        # at the top of this script); when none exists, vendor the
        # pinned official release into macos-libs so a fresh clone
        # works out of the box.
        if ! resolve_moltenvk >/dev/null; then
            vendor_moltenvk dylib
        fi
        # Headers can still be missing when the dylib came from a
        # system location without development headers (e.g. bare
        # /usr/local install). Vendor just the headers in that case.
        if [ ! -f "${lib_prefix}/include/vulkan/vulkan.h" ] && \
           [ ! -f /opt/homebrew/include/vulkan/vulkan.h ] && \
           [ ! -f /usr/local/include/vulkan/vulkan.h ]; then
            vendor_moltenvk headers
        fi
        # Before the compile, so a bad pin or download fails fast.
        if [ "$target_arch" == "arm64" ]; then
            resolve_kk
        fi
        export CFLAGS="${CFLAGS} \
                       -arch ${target_arch} \
                       -target ${target_arch}-apple-macos${macos_min_ver} \
                       -isysroot ${sdk} \
                       -I${lib_prefix}/include \
                       -I/opt/homebrew/include \
                       -mmacosx-version-min=$macos_min_ver"
        # C++ and ObjC need the same target selection. Without
        # CXXFLAGS, cross-arch builds (x86_64 on an arm64 runner)
        # compile C++ objects for the host arch but link with
        # -arch from LDFLAGS — the CMake subprojects' (glslang)
        # try-compile fails with an architecture mismatch.
        export CXXFLAGS="${CXXFLAGS} \
                       -arch ${target_arch} \
                       -target ${target_arch}-apple-macos${macos_min_ver} \
                       -isysroot ${sdk} \
                       -mmacosx-version-min=$macos_min_ver"
        export OBJCFLAGS="${OBJCFLAGS} \
                       -arch ${target_arch} \
                       -target ${target_arch}-apple-macos${macos_min_ver} \
                       -isysroot ${sdk} \
                       -mmacosx-version-min=$macos_min_ver"
        export LDFLAGS="${LDFLAGS} \
                        -arch ${target_arch} \
                        -isysroot ${sdk} \
                        -mmacosx-version-min=$macos_min_ver"
        if [ "$target_arch" == "arm64" ]; then
            # ARM64 -mcpu selection:
            #   - XEMU_ARM_CPU overrides everything (e.g. `apple-m4`).
            #   - Otherwise, auto-detect the host chip via sysctl and pick
            #     the matching `-mcpu=apple-mN`. This produces a binary
            #     tuned for the build host, which is almost always what a
            #     personal build wants.
            #   - If clang doesn't recognize the newest chip yet
            #     (e.g. sysctl reports "Apple M6" but the bundled clang
            #     tops out at apple-m4), walk down the list to the
            #     nearest known-good CPU rather than dropping all the
            #     way to apple-m1 — preserves most of the tuning win.
            #
            # `-mcpu=native` is avoided because clang's "native" on
            # Apple Silicon bakes in implementation quirks and isn't
            # guaranteed stable across toolchain versions.

            # Verify a -mcpu= argument is accepted by the toolchain.
            probe_mcpu() {
              echo 'int main(void){return 0;}' | \
                "${CC:-clang}" -x c - -mcpu="$1" \
                -o /dev/null -target arm64-apple-macos >/dev/null 2>&1
            }

            if [ -n "${XEMU_ARM_CPU}" ]; then
              arm_cpu="${XEMU_ARM_CPU}"
              if ! probe_mcpu "${arm_cpu}"; then
                echo "Warning: clang doesn't recognize -mcpu=${arm_cpu} " \
                     "(from XEMU_ARM_CPU); falling back to apple-m1."
                arm_cpu='apple-m1'
              fi
              echo "ARM64 -mcpu=${arm_cpu} (from XEMU_ARM_CPU)"
            else
              brand="$(sysctl -n machdep.cpu.brand_string 2>/dev/null || true)"
              # Extract the M-number; default to 1 on non-Apple-Silicon
              # hosts (cross-compile, Rosetta etc.).
              m_num="$(echo "${brand}" | \
                       sed -n 's/.*Apple M\([0-9][0-9]*\).*/\1/p')"
              if [ -z "${m_num}" ]; then
                m_num=1
              fi
              # Try apple-mN, then apple-m(N-1), ... down to apple-m1.
              arm_cpu=''
              candidate_n="${m_num}"
              while [ "${candidate_n}" -ge 1 ]; do
                cand="apple-m${candidate_n}"
                if probe_mcpu "${cand}"; then
                  arm_cpu="${cand}"
                  break
                fi
                candidate_n=$((candidate_n - 1))
              done
              if [ -z "${arm_cpu}" ]; then
                # Shouldn't happen — every modern clang knows apple-m1 —
                # but guard against it anyway.
                arm_cpu='apple-m1'
                echo "Warning: clang rejected every apple-mN candidate; " \
                     "forcing apple-m1."
              elif [ "${candidate_n}" -lt "${m_num}" ]; then
                echo "Note: clang tops out below Apple M${m_num}; " \
                     "using -mcpu=${arm_cpu}."
              fi
              echo "ARM64 -mcpu=${arm_cpu} (auto-detected from '${brand}')"
              if [ "${arm_cpu}" != "apple-m1" ]; then
                # Auto-detect follows the build host, so a newer machine
                # silently raises the shipped ISA baseline above the M1
                # floor the README advertises — SIGILL-on-launch with no
                # CI signal. Fine for a personal build; the release legs
                # pin XEMU_ARM_CPU=apple-m1 so they can never drift.
                echo "*** Warning: -mcpu=${arm_cpu} raises the ISA baseline above" \
                     "the advertised apple-m1 floor."
                echo "*** Set XEMU_ARM_CPU=apple-m1 for anything you redistribute."
              fi
            fi
            sys_cflags="-mcpu=${arm_cpu} -ffp-contract=fast-honor-pragmas"
        fi

        profdata_prefix="xcrun "
        setup_pgo

        sys_ldflags="${sys_ldflags:-}${sys_ldflags:+ }-headerpad_max_install_names"
        export PKG_CONFIG_LIBDIR="${lib_prefix}/lib/pkgconfig"
        opts="$opts --disable-cocoa --cross-prefix="
        postbuild='package_macos'
        ;;
    CYGWIN*|MINGW*|MSYS*)
        echo 'Compiling for Windows...'
        sys_cflags='-Wno-error'
        CFLAGS="${CFLAGS} -lIphlpapi -lCrypt32" # workaround for linking libs on mingw
        # Match the CI release configuration: x86-64-v3 (AVX2 / BMI2 /
        # FMA) on release builds unless the user already passed an
        # x86_version. meson's default is v1 (baseline x86-64), which
        # leaves measurable performance on the table on any CPU from
        # the last decade. Override with: ./build.sh -- -Dx86_version=1
        if [ -z "$debug" ] && ! echo "$@" | grep -q 'x86_version'; then
          opts="$opts -Dx86_version=3"
        fi
        # Python >= 3.13 changed ntpath.isabs(): a single leading slash
        # ("/qemu", the configs/meson/windows.txt default) is no longer an
        # absolute path, so `meson setup` under MSYS2's mingw python fails
        # with "prefix value '/qemu' must be an absolute path". Pass the
        # same prefix spelled Windows-absolute (C:/msys64/qemu). Runtime
        # path relocation (util/cutils.c get_relocated_path) only compares
        # CONFIG_PREFIX against CONFIG_BINDIR, so behaviour is unchanged.
        if ! echo "$@" | grep -q -- '--prefix' && command -v cygpath >/dev/null 2>&1; then
          opts="$opts --prefix=$(cygpath -m /qemu)"
        fi
        # Static SDL3 from the wrap, as in CI: it carries the fork's SDL
        # patches (subprojects/packagefiles), which MSYS2's SDL3.dll lacks.
        if ! echo "$@" | grep -q 'force_fallback_for'; then
          opts="$opts -Dforce_fallback_for=sdl3"
        fi
        # PGO: same two-stage flow as Darwin/Linux. This arm does not
        # set CC, so the family is whatever "cc" resolves to in the
        # MSYS2 shell — GCC on a stock MINGW64 install, clang if the
        # user put one first on PATH. setup_pgo probes that and picks
        # the matching mechanism (.gcda vs llvm-profdata-merged
        # .profraw); profdata_prefix is only consulted on the clang
        # arm, and needs no xcrun here.
        #
        # The profile directory has to be spelled Windows-absolute for
        # the same reason --prefix does above: cc/gcc here are native
        # Windows binaries, so -fprofile-generate=/c/Users/... is baked
        # into libgcov verbatim and the running xemu.exe writes its
        # *.gcda under <current drive>:\c\Users\..., while setup_pgo's
        # discovery (and -fprofile-use) look in the real directory and
        # find nothing — so an XEMU_PGO=use build dies on setup_pgo's
        # "no profiles" check even though the training run really did
        # write them. cygpath -m is purely textual, so it works before
        # the directory exists, and the clang arm (whose *.profraw
        # land the same way) accepts the same spelling.
        if command -v cygpath >/dev/null 2>&1; then
            XEMU_PGO_DIR="$(cygpath -m "${XEMU_PGO_DIR:-${PWD}/pgo}")"
        fi
        profdata_prefix=""
        setup_pgo
        postbuild='package_windows' # set the above function to be called after build
        target="qemu-system-i386w.exe"
        ;;
    win64-cross)
        echo 'Cross-compiling for Windows...'
        export AR=${AR:-$CROSSAR}
        sys_cflags='-Wno-error'
        opts="$opts --cross-prefix=$CROSSPREFIX --static"
        postbuild='package_wincross' # set the above function to be called after build
        target="qemu-system-i386w.exe"
        ;;
    *)
        echo "Unsupported platform $platform, aborting" >&2
        exit 1
        ;;
esac

# Warn (never fail) if a subproject checkout has drifted from its wrap.
check_wrap_drift || true

# find absolute path (and resolve symlinks) to build out of tree
configure="${project_source_dir}/configure"

set -x # Print commands from now on

"${configure}" \
    --extra-cflags="-DXBOX=1 ${build_cflags} ${sys_cflags} ${CFLAGS}" \
    --extra-ldflags="${sys_ldflags}" \
    --target-list=i386-softmmu \
    ${opts} \
    "$@"

time "${MAKE_CMD}" -j"${job_count}" ${target} 2>&1 | tee build.log

check_pgo_staleness

"${postbuild}" # call post build functions
