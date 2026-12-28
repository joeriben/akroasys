#!/bin/bash
set -euo pipefail

# ── akroasys macOS .pkg Installer Builder ──────────────────────────────
# Usage: build_pkg.sh --app <path>
#                     --version <ver> --output <pkg>
#                     [--vst3 <akroasys.vst3>] [--au <akroasys.component>]
#                     [--clap <akroasys.clap>]
#                     [--sign-app-identity <identity>]
#                     [--sign-pkg-identity <identity>]
#                     [--notary-keychain-profile <profile>]
#                     [--notary-apple-id <apple-id> --notary-password <password> --notary-team-id <team-id>]
#                     [--notary-api-key-path <p8> --notary-api-key-id <id> --notary-api-issuer <issuer>]
#
# VST3, AU and CLAP components are optional — when omitted, the installer is
# Standalone-only (legacy behaviour). When provided, they install to
# /Library/Audio/Plug-Ins/{VST3,Components,CLAP} and piggy-back on the
# Standalone's bundled Python backend (see MainPanel::startBackend).

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"

# ── Parse arguments ──────────────────────────────────────────────────
APP="" VERSION="0.3.0" OUTPUT="akroasys-macOS-Installer.pkg"
VST3="" AU="" CLAP=""
APP_SIGN_IDENTITY="${MACOS_APP_SIGN_IDENTITY:-}"
PKG_SIGN_IDENTITY="${MACOS_PKG_SIGN_IDENTITY:-${MACOS_INSTALLER_SIGN_IDENTITY:-}}"
NOTARY_KEYCHAIN_PROFILE="${MACOS_NOTARY_KEYCHAIN_PROFILE:-}"
NOTARY_APPLE_ID="${MACOS_NOTARY_APPLE_ID:-}"
NOTARY_PASSWORD="${MACOS_NOTARY_PASSWORD:-}"
NOTARY_TEAM_ID="${MACOS_NOTARY_TEAM_ID:-}"
NOTARY_API_KEY_PATH="${MACOS_NOTARY_API_KEY_PATH:-}"
NOTARY_API_KEY_ID="${MACOS_NOTARY_API_KEY_ID:-}"
NOTARY_API_ISSUER="${MACOS_NOTARY_API_ISSUER:-}"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --app)     APP="$2";     shift 2 ;;
        --vst3)    VST3="$2";    shift 2 ;;
        --au)      AU="$2";      shift 2 ;;
        --clap)    CLAP="$2";    shift 2 ;;
        --version) VERSION="$2"; shift 2 ;;
        --output)  OUTPUT="$2";  shift 2 ;;
        --sign-app-identity) APP_SIGN_IDENTITY="$2"; shift 2 ;;
        --sign-pkg-identity) PKG_SIGN_IDENTITY="$2"; shift 2 ;;
        --notary-keychain-profile) NOTARY_KEYCHAIN_PROFILE="$2"; shift 2 ;;
        --notary-apple-id) NOTARY_APPLE_ID="$2"; shift 2 ;;
        --notary-password) NOTARY_PASSWORD="$2"; shift 2 ;;
        --notary-team-id) NOTARY_TEAM_ID="$2"; shift 2 ;;
        --notary-api-key-path) NOTARY_API_KEY_PATH="$2"; shift 2 ;;
        --notary-api-key-id) NOTARY_API_KEY_ID="$2"; shift 2 ;;
        --notary-api-issuer) NOTARY_API_ISSUER="$2"; shift 2 ;;
        *) echo "Unknown option: $1"; exit 1 ;;
    esac
done

die() {
    echo "Error: $*" >&2
    exit 1
}

NOTARY_ARGS=()

build_notary_args() {
    NOTARY_ARGS=()

    if [[ -n "$NOTARY_KEYCHAIN_PROFILE" ]]; then
        NOTARY_ARGS=(--keychain-profile "$NOTARY_KEYCHAIN_PROFILE")
        return 0
    fi

    if [[ -n "$NOTARY_APPLE_ID" || -n "$NOTARY_PASSWORD" || -n "$NOTARY_TEAM_ID" ]]; then
        [[ -n "$NOTARY_APPLE_ID" ]] || die "notary Apple ID auth requires --notary-apple-id"
        [[ -n "$NOTARY_PASSWORD" ]] || die "notary Apple ID auth requires --notary-password"
        [[ -n "$NOTARY_TEAM_ID" ]] || die "notary Apple ID auth requires --notary-team-id"
        NOTARY_ARGS=(--apple-id "$NOTARY_APPLE_ID" --password "$NOTARY_PASSWORD" --team-id "$NOTARY_TEAM_ID")
        return 0
    fi

    if [[ -n "$NOTARY_API_KEY_PATH" || -n "$NOTARY_API_KEY_ID" || -n "$NOTARY_API_ISSUER" ]]; then
        [[ -n "$NOTARY_API_KEY_PATH" ]] || die "notary API auth requires --notary-api-key-path"
        [[ -f "$NOTARY_API_KEY_PATH" ]] || die "notary API key file not found: $NOTARY_API_KEY_PATH"
        [[ -n "$NOTARY_API_KEY_ID" ]] || die "notary API auth requires --notary-api-key-id"
        [[ -n "$NOTARY_API_ISSUER" ]] || die "notary API auth requires --notary-api-issuer"
        NOTARY_ARGS=(--key "$NOTARY_API_KEY_PATH" --key-id "$NOTARY_API_KEY_ID" --issuer "$NOTARY_API_ISSUER")
        return 0
    fi

    return 1
}

# Strip leading 'v' from version tag (e.g. v1.1.0 -> 1.1.0)
VERSION="${VERSION#v}"

# pkgbuild/productbuild expect a dotted numeric version, and macOS receipts
# compare that version for reinstall / upgrade decisions. Keep the user-facing
# tag semantics, but translate prereleases into a monotonically increasing
# fourth numeric component:
#   0.3.0-alpha.2 -> 0.3.0.102
#   0.3.0-beta.1  -> 0.3.0.201
#   0.3.0-rc.3    -> 0.3.0.303
#   0.3.0         -> 0.3.0.400
CORE_VERSION="${VERSION%%-*}"
PACKAGE_VERSION=""

if [[ "$VERSION" =~ ^([0-9]+)\.([0-9]+)\.([0-9]+)$ ]]; then
    PACKAGE_VERSION="${BASH_REMATCH[1]}.${BASH_REMATCH[2]}.${BASH_REMATCH[3]}.400"
elif [[ "$VERSION" =~ ^([0-9]+)\.([0-9]+)\.([0-9]+)-(alpha|beta|rc)\.([0-9]+)$ ]]; then
    case "${BASH_REMATCH[4]}" in
        alpha) PACKAGE_STAGE_BASE=100 ;;
        beta)  PACKAGE_STAGE_BASE=200 ;;
        rc)    PACKAGE_STAGE_BASE=300 ;;
    esac

    PACKAGE_STAGE_NUMBER=$((PACKAGE_STAGE_BASE + BASH_REMATCH[5]))
    PACKAGE_VERSION="${BASH_REMATCH[1]}.${BASH_REMATCH[2]}.${BASH_REMATCH[3]}.${PACKAGE_STAGE_NUMBER}"
else
    echo "Error: unsupported version format '$VERSION'"
    echo "Expected X.Y.Z or X.Y.Z-alpha.N / -beta.N / -rc.N"
    exit 1
fi

if [[ -z "$APP" ]]; then
    echo "Error: --app is required"
    exit 1
fi

[[ -d "$APP" ]] || die "app bundle not found: $APP"
if [[ -n "$VST3" ]]; then
    [[ -d "$VST3" ]] || die "VST3 plugin not found: $VST3"
    [[ "$(basename "$VST3")" == *.vst3 ]] || die "VST3 path must be a .vst3 bundle: $VST3"
fi
if [[ -n "$AU" ]]; then
    [[ -d "$AU" ]] || die "AU plugin not found: $AU"
    [[ "$(basename "$AU")" == *.component ]] || die "AU path must be a .component bundle: $AU"
fi
if [[ -n "$CLAP" ]]; then
    # -d, not -f: on macOS a .clap is a bundle directory, which is the whole
    # reason this format is macOS-only here (CMakeLists, T5YNTH_CLAP_FORMAT).
    [[ -d "$CLAP" ]] || die "CLAP plugin not found: $CLAP"
    [[ "$(basename "$CLAP")" == *.clap ]] || die "CLAP path must be a .clap bundle: $CLAP"
fi

# ── Signing the code nested inside a bundle ──────────────────────────
# `codesign --deep` does NOT sign loose Mach-O files inside a bundle: measured,
# `codesign --force --deep --sign <id> akroasys.app` leaves
# Contents/libs/libogg.0.8.6.dylib and everything under Contents/Resources/backend
# with whatever signature they arrived with, and `codesign --verify --deep
# --strict` then still returns 0, because those directories are sealed as
# resources — the bytes are checked, the nested signatures are not. Two things
# refuse the result later: under `--options runtime` dyld enforces library
# validation, so a dylib not signed by the same team kills the process that loads
# it; and Apple's notary service rejects an upload in which any executable file
# lacks a Developer ID signature.
#
# Hence every Mach-O outside Contents/MacOS is signed BY NAME, before the bundle
# that contains it. The search covers all of Contents rather than a list of
# directories, so that code added somewhere new cannot be missed in silence.
# No -perm filter: dylibbundler writes its copies 0644.
sign_nested_code() {
    local bundle="$1" identity="$2" f
    local code=()
    while IFS= read -r -d '' f; do
        case "$(file -b "$f" 2>/dev/null)" in
            *Mach-O*) code+=("$f") ;;
        esac
    done < <(find "$bundle/Contents" -path "$bundle/Contents/MacOS" -prune \
                  -o -type f -print0)
    [[ ${#code[@]} -gt 0 ]] || return 0
    # Several at a time: the files do not depend on each other, and each signature
    # waits for Apple's timestamp server.
    printf '%s\0' "${code[@]}" \
        | xargs -0 -n 8 -P 8 codesign --force --timestamp --options runtime --sign "$identity" \
        || die "could not sign the code nested in $bundle"
    printf '%s\0' "${code[@]}" | xargs -0 codesign --verify \
        || die "a signature did not stick in $bundle"
    echo "    signed ${#code[@]} nested code files in $(basename "$bundle")"
}

# ── Temp workspace ───────────────────────────────────────────────────
WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

echo "==> Building akroasys installer ${VERSION} (pkg version ${PACKAGE_VERSION})"

# ── Stage: Standalone ────────────────────────────────────────────────
echo "  Staging Standalone..."
STAGE_APP="$WORK/stage-standalone"
mkdir -p "$STAGE_APP"
cp -R "$APP" "$STAGE_APP/"
STAGED_APP="$STAGE_APP/$(basename "$APP")"

if [[ -n "$APP_SIGN_IDENTITY" ]]; then
    echo "  Signing app bundle with Developer ID..."
    sign_nested_code "$STAGED_APP" "$APP_SIGN_IDENTITY"
    # The entitlement is what lets the hardened runtime open an audio input at all
    # (Resynth captures one in the Standalone); the usage text in Info.plist alone
    # is not enough. The plug-ins carry none: there the host's own apply.
    codesign \
        --force \
        --deep \
        --timestamp \
        --options runtime \
        --entitlements "$SCRIPT_DIR/akroasys.entitlements" \
        --sign "$APP_SIGN_IDENTITY" \
        "$STAGED_APP"
    codesign --verify --deep --strict "$STAGED_APP"

    # LAUNCH the signed copy. `--options runtime` turns on library validation,
    # and that is a runtime verdict no verify command reproduces: a bundled dylib
    # whose signature does not carry the SAME Team ID as the app is refused by
    # dyld, and the app dies before main() with "different Team IDs". Since
    # Contents/libs/CsoundLib64 arrived by copy (tools/bundle_csound_macos.sh)
    # and is signed by name just above (--deep would NOT reach it), this is the
    # one place that can catch a signing order that leaves it behind — measured:
    # the same app signed `--options runtime --sign -` (ad-hoc, hence no Team ID
    # at all) does not start. Everything upstream of this step is green in that
    # case, so without this check a release could ship an app that cannot launch.
    # The VST3 and AU are signed by the same command and cannot be launched
    # standalone; a DAW disables library validation to load third-party plugins,
    # which is why the .app is the exposed one.
    echo "  Launching the signed app to prove dyld accepts the bundled libraries..."
    APP_EXEC="$STAGED_APP/Contents/MacOS/$(/usr/libexec/PlistBuddy -c \
        'Print :CFBundleExecutable' "$STAGED_APP/Contents/Info.plist")"
    LAUNCH_LOG="$WORK/signed-launch.log"
    # A home of its own: on a developer's machine the app would otherwise open
    # that person's session. JUCE asks NSHomeDirectory, which $HOME alone does not
    # move.
    LAUNCH_HOME="$WORK/launch-home"
    mkdir -p "$LAUNCH_HOME"
    HOME="$LAUNCH_HOME" CFFIXED_USER_HOME="$LAUNCH_HOME" T5YNTH_ALLOW_NO_MODELS=1 \
        "$APP_EXEC" > "$LAUNCH_LOG" 2>&1 &
    LAUNCH_PID=$!
    sleep 10
    if kill -0 "$LAUNCH_PID" 2>/dev/null; then
        kill "$LAUNCH_PID" 2>/dev/null || true
        wait "$LAUNCH_PID" 2>/dev/null || true
        echo "  Signed app launched and stayed up."
    else
        wait "$LAUNCH_PID" 2>/dev/null || true
        echo "Error: the Developer ID-signed app does not launch:" >&2
        cat "$LAUNCH_LOG" >&2
        exit 1
    fi

    # The backend is a second process with its own hardened runtime and some
    # hundreds of libraries of its own, and the app above stays up whether or not
    # it starts — or is there at all. Same check as CI's "Verify bundled binary
    # starts", on the signed copy. The empty model directory keeps it from loading
    # whatever model this machine has installed.
    BACKEND_EXEC="$STAGED_APP/Contents/Resources/backend/pipe_inference"
    [[ -f "$BACKEND_EXEC" ]] || die "no Python backend in $APP (Contents/Resources/backend)"
    echo "  Starting the signed backend to prove dyld accepts its libraries..."
    BACKEND_LOG="$WORK/signed-backend.log"
    mkdir -p "$LAUNCH_HOME/no-models"
    HOME="$LAUNCH_HOME" CFFIXED_USER_HOME="$LAUNCH_HOME" \
        T5YNTH_MODEL_DIR="$LAUNCH_HOME/no-models" T5YNTH_ALLOW_NO_MODELS=1 \
        "$BACKEND_EXEC" < /dev/null > "$BACKEND_LOG" 2>&1 &
    BACKEND_PID=$!
    for _ in $(seq 60); do
        kill -0 "$BACKEND_PID" 2>/dev/null || break
        sleep 1
    done
    kill "$BACKEND_PID" 2>/dev/null || true
    wait "$BACKEND_PID" 2>/dev/null || true
    # The ready frame itself (docs/IPC_PROTOCOL.md): JSON behind binary bytes.
    if ! grep -aq '"devices"' "$BACKEND_LOG"; then
        echo "Error: the Developer ID-signed backend does not start:" >&2
        cat "$BACKEND_LOG" >&2
        exit 1
    fi
    echo "  Signed backend started."
fi

# Prevent Installer from "following" an existing akroasys.app with the same
# bundle identifier into a dev/build path. We always want the packaged app to
# land at /Applications on the selected volume.
COMPONENT_PLIST="$WORK/standalone-components.plist"
pkgbuild --analyze --root "$STAGE_APP" "$COMPONENT_PLIST" >/dev/null
# plutil -replace also creates the key: pkgbuild on macOS 27 no longer writes
# BundleIsRelocatable into the analysis, and PlistBuddy's Set fails on a missing
# entry.
plutil -replace 0.BundleIsRelocatable -bool NO "$COMPONENT_PLIST"
plutil -replace 0.BundleIsVersionChecked -bool NO "$COMPONENT_PLIST"

pkgbuild \
    --root "$STAGE_APP" \
    --component-plist "$COMPONENT_PLIST" \
    --identifier org.ai4artsed.akroasys.standalone \
    --version "$PACKAGE_VERSION" \
    --install-location /Applications \
    --scripts "$SCRIPT_DIR/scripts-standalone" \
    "$WORK/standalone.pkg"

# ── Stage: Support data (empty models dir + docs + license) ─────────
# Presets are no longer shipped via the installer — the bundled .t5p files
# are embedded into the binary (juce_add_binary_data) and seeded into the
# user-writable "UCDCAE AI Lab" bank on first launch. The Update Library
# button keeps that bank in sync with GitHub.
echo "  Staging support data..."
STAGE_SUPPORT="$WORK/stage-support"
mkdir -p "$STAGE_SUPPORT/models"
mkdir -p "$STAGE_SUPPORT/docs"

# Copy license
if [[ -f "$SCRIPT_DIR/../../LICENSE.txt" ]]; then
    cp "$SCRIPT_DIR/../../LICENSE.txt" "$STAGE_SUPPORT/"
fi

# Copy install guides if they exist.
for guide in \
    "$SCRIPT_DIR/../../docs/releases/T5ynth-macOS-Installation-DE.pdf" \
    "$SCRIPT_DIR/../../docs/releases/T5ynth-macOS-Installation-EN.pdf"
do
    if [[ -f "$guide" ]]; then
        cp "$guide" "$STAGE_SUPPORT/docs/"
    fi
done

pkgbuild \
    --root "$STAGE_SUPPORT" \
    --identifier org.ai4artsed.akroasys.support-data \
    --version "$PACKAGE_VERSION" \
    --install-location "/Library/Application Support/T5ynth" \
    --scripts "$SCRIPT_DIR/scripts" \
    "$WORK/support-data.pkg"

# ── Stage: VST3 plugin (optional) ────────────────────────────────────
if [[ -n "$VST3" ]]; then
    echo "  Staging VST3 plugin..."
    STAGE_VST3="$WORK/stage-vst3"
    mkdir -p "$STAGE_VST3"
    cp -R "$VST3" "$STAGE_VST3/"
    STAGED_VST3="$STAGE_VST3/$(basename "$VST3")"

    if [[ -n "$APP_SIGN_IDENTITY" ]]; then
        echo "  Signing VST3 plugin with Developer ID..."
        sign_nested_code "$STAGED_VST3" "$APP_SIGN_IDENTITY"
        codesign \
            --force \
            --deep \
            --timestamp \
            --options runtime \
            --sign "$APP_SIGN_IDENTITY" \
            "$STAGED_VST3"
        codesign --verify --deep --strict "$STAGED_VST3"
    fi

    pkgbuild \
        --root "$STAGE_VST3" \
        --identifier org.ai4artsed.akroasys.vst3 \
        --version "$PACKAGE_VERSION" \
        --install-location "/Library/Audio/Plug-Ins/VST3" \
        "$WORK/vst3.pkg"
fi

# ── Stage: Audio Unit plugin (optional) ──────────────────────────────
if [[ -n "$AU" ]]; then
    echo "  Staging AU plugin..."
    STAGE_AU="$WORK/stage-au"
    mkdir -p "$STAGE_AU"
    cp -R "$AU" "$STAGE_AU/"
    STAGED_AU="$STAGE_AU/$(basename "$AU")"

    if [[ -n "$APP_SIGN_IDENTITY" ]]; then
        echo "  Signing AU plugin with Developer ID..."
        sign_nested_code "$STAGED_AU" "$APP_SIGN_IDENTITY"
        codesign \
            --force \
            --deep \
            --timestamp \
            --options runtime \
            --sign "$APP_SIGN_IDENTITY" \
            "$STAGED_AU"
        codesign --verify --deep --strict "$STAGED_AU"
    fi

    pkgbuild \
        --root "$STAGE_AU" \
        --identifier org.ai4artsed.akroasys.au \
        --version "$PACKAGE_VERSION" \
        --install-location "/Library/Audio/Plug-Ins/Components" \
        "$WORK/au.pkg"
fi

# ── Stage: CLAP plugin (optional) ────────────────────────────────────
if [[ -n "$CLAP" ]]; then
    echo "  Staging CLAP plugin..."
    STAGE_CLAP="$WORK/stage-clap"
    mkdir -p "$STAGE_CLAP"
    cp -R "$CLAP" "$STAGE_CLAP/"
    STAGED_CLAP="$STAGE_CLAP/$(basename "$CLAP")"

    if [[ -n "$APP_SIGN_IDENTITY" ]]; then
        echo "  Signing CLAP plugin with Developer ID..."
        sign_nested_code "$STAGED_CLAP" "$APP_SIGN_IDENTITY"
        codesign \
            --force \
            --deep \
            --timestamp \
            --options runtime \
            --sign "$APP_SIGN_IDENTITY" \
            "$STAGED_CLAP"
        codesign --verify --deep --strict "$STAGED_CLAP"
    fi

    pkgbuild \
        --root "$STAGE_CLAP" \
        --identifier org.ai4artsed.akroasys.clap \
        --version "$PACKAGE_VERSION" \
        --install-location "/Library/Audio/Plug-Ins/CLAP" \
        "$WORK/clap.pkg"
fi

# ── Copy resources for the product installer ─────────────────────────
RESOURCES="$WORK/resources"
mkdir -p "$RESOURCES"
if [[ -f "$SCRIPT_DIR/../../LICENSE.txt" ]]; then
    cp "$SCRIPT_DIR/../../LICENSE.txt" "$RESOURCES/"
fi

# ── Build product archive ────────────────────────────────────────────
echo "  Building product installer..."

# Generate distribution.xml dynamically so the choices-outline + pkg-ref
# lists reflect exactly which components were staged. Standalone and
# support-data are always present; VST3, AU and CLAP are appended only when
# the corresponding bundles were passed in.
DIST_XML="$WORK/distribution.xml"
EXTRA_OUTLINE=""
EXTRA_CHOICES=""
EXTRA_PKG_REFS=""

if [[ -n "$VST3" ]]; then
    EXTRA_OUTLINE+="        <line choice=\"vst3\"/>"$'\n'
    EXTRA_CHOICES+="    <choice id=\"vst3\" title=\"VST3 Plugin\"
            description=\"akroasys VST3 plugin (loads in any DAW that supports VST3). Requires the Standalone for the bundled inference backend.\"
            start_selected=\"true\">
        <pkg-ref id=\"org.ai4artsed.akroasys.vst3\"/>
    </choice>

"
    EXTRA_PKG_REFS+="    <pkg-ref id=\"org.ai4artsed.akroasys.vst3\" version=\"$PACKAGE_VERSION\" onConclusion=\"none\">vst3.pkg</pkg-ref>"$'\n'
fi

if [[ -n "$AU" ]]; then
    EXTRA_OUTLINE+="        <line choice=\"au\"/>"$'\n'
    EXTRA_CHOICES+="    <choice id=\"au\" title=\"Audio Unit Plugin\"
            description=\"akroasys Audio Unit (AU) plugin (loads in Logic Pro, GarageBand, etc.). Requires the Standalone for the bundled inference backend.\"
            start_selected=\"true\">
        <pkg-ref id=\"org.ai4artsed.akroasys.au\"/>
    </choice>

"
    EXTRA_PKG_REFS+="    <pkg-ref id=\"org.ai4artsed.akroasys.au\" version=\"$PACKAGE_VERSION\" onConclusion=\"none\">au.pkg</pkg-ref>"$'\n'
fi

if [[ -n "$CLAP" ]]; then
    EXTRA_OUTLINE+="        <line choice=\"clap\"/>"$'\n'
    EXTRA_CHOICES+="    <choice id=\"clap\" title=\"CLAP Plugin\"
            description=\"akroasys CLAP plugin (loads in Bitwig Studio, REAPER, Studio One and other CLAP hosts). Requires the Standalone for the bundled inference backend.\"
            start_selected=\"true\">
        <pkg-ref id=\"org.ai4artsed.akroasys.clap\"/>
    </choice>

"
    EXTRA_PKG_REFS+="    <pkg-ref id=\"org.ai4artsed.akroasys.clap\" version=\"$PACKAGE_VERSION\" onConclusion=\"none\">clap.pkg</pkg-ref>"$'\n'
fi

cat > "$DIST_XML" <<EOF
<?xml version="1.0" encoding="utf-8"?>
<installer-gui-script minSpecVersion="2">
    <title>akroasys</title>
    <license file="LICENSE.txt"/>
    <options customize="allow" require-scripts="false" hostArchitectures="arm64,x86_64"/>
    <domains enable_anywhere="true" enable_currentUserHome="false" enable_localSystem="true"/>

    <choices-outline>
        <line choice="standalone"/>
        <line choice="support-data"/>
${EXTRA_OUTLINE}    </choices-outline>

    <choice id="standalone" title="akroasys App"
            description="The akroasys macOS app (required)."
            customLocation="/Applications"
            customLocationAllowAlternateVolumes="true"
            start_selected="true" enabled="false">
        <pkg-ref id="org.ai4artsed.akroasys.standalone"/>
    </choice>

    <choice id="support-data" title="Support Data"
            description="Model storage directory and bundled documentation."
            customLocation="/Library/Application Support/T5ynth"
            customLocationAllowAlternateVolumes="true"
            start_selected="true" enabled="false">
        <pkg-ref id="org.ai4artsed.akroasys.support-data"/>
    </choice>

${EXTRA_CHOICES}    <pkg-ref id="org.ai4artsed.akroasys.standalone" version="$PACKAGE_VERSION" onConclusion="none">standalone.pkg</pkg-ref>
    <pkg-ref id="org.ai4artsed.akroasys.support-data" version="$PACKAGE_VERSION" onConclusion="none">support-data.pkg</pkg-ref>
${EXTRA_PKG_REFS}</installer-gui-script>
EOF

mkdir -p "$(dirname "$OUTPUT")"
UNSIGNED_PRODUCT="$WORK/akroasys-macOS-Installer-unsigned.pkg"
productbuild \
    --distribution "$WORK/distribution.xml" \
    --package-path "$WORK" \
    --resources "$RESOURCES" \
    "$UNSIGNED_PRODUCT"

FINAL_PRODUCT="$UNSIGNED_PRODUCT"

if [[ -n "$PKG_SIGN_IDENTITY" ]]; then
    echo "  Signing product installer with Developer ID Installer..."
    SIGNED_PRODUCT="$WORK/akroasys-macOS-Installer-signed.pkg"
    productsign \
        --sign "$PKG_SIGN_IDENTITY" \
        "$UNSIGNED_PRODUCT" \
        "$SIGNED_PRODUCT"
    pkgutil --check-signature "$SIGNED_PRODUCT" >/dev/null
    FINAL_PRODUCT="$SIGNED_PRODUCT"
fi

if build_notary_args; then
    [[ -n "$PKG_SIGN_IDENTITY" ]] || die "notarization requires a signed installer (--sign-pkg-identity)"
    echo "  Submitting installer to Apple notary service..."
    xcrun notarytool submit "$FINAL_PRODUCT" "${NOTARY_ARGS[@]}" --wait
    echo "  Stapling notarization ticket..."
    xcrun stapler staple "$FINAL_PRODUCT"
    xcrun stapler validate "$FINAL_PRODUCT"
fi

rm -f "$OUTPUT"
cp "$FINAL_PRODUCT" "$OUTPUT"

echo "==> Done: $OUTPUT ($(du -h "$OUTPUT" | cut -f1))"
