#!/usr/bin/env bash

## Wrapper script for running the Cheetos using protontricks

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Determine if running from source tree (scripts) or release package (root)
if [ -f "$SCRIPT_DIR/../config.json" ]; then
    PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
    CONFIG_FILE="$PROJECT_ROOT/config.json"
    BIN_DIR="$PROJECT_ROOT/build/bin"
else
    CONFIG_FILE="$SCRIPT_DIR/config.json"
    BIN_DIR="$SCRIPT_DIR"
fi

STEAM_APP_ID="3456950"

PROJECT_NAME="PG2-Cheetos"
if [ -f "$CONFIG_FILE" ]; then
    PARSED_NAME=$(grep -o '"project"[[:space:]]*:[[:space:]]*"[^"]*"' "$CONFIG_FILE" | head -n 1 | sed -E 's/.*"project"[[:space:]]*:[[:space:]]*"([^"]*)".*/\1/' || true)
    if [ -n "$PARSED_NAME" ]; then
        if [[ ! "$PARSED_NAME" =~ ^[A-Za-z0-9._-]+$ ]]; then
            echo "  [!] Invalid project name in config.json: $PARSED_NAME" >&2
            exit 1
        fi
        PROJECT_NAME="$PARSED_NAME"
    fi
fi
DLL_NAME="${PROJECT_NAME}.dll"
INJECTOR_NAME="${PROJECT_NAME}_Injector.exe"

# --- Colors ---
RED='\033[0;31m'
GREEN='\033[0;32m'
YELLOW='\033[1;33m'
CYAN='\033[0;36m'
PURPLE='\033[0;35m'
NC='\033[0m'

banner() {
    echo -e "${PURPLE}"
    echo "  ╔══════════════════════════════════════════════╗"
    echo "  ║       PIXEL GUN 2  CHEETOS                   ║"
    echo "  ║       Launcher ($(uname -s))                       ║"
    echo "  ╚══════════════════════════════════════════════╝"
    echo -e "${NC}"
}

info()    { echo -e "  ${CYAN}[*]${NC} $*"; }
success() { echo -e "  ${GREEN}[+]${NC} $*"; }
warn()    { echo -e "  ${YELLOW}[!]${NC} $*"; }
error()   { echo -e "  ${RED}[!]${NC} $*" >&2; }

# --- List Steam library roots (including libraryfolders.vdf) ---
list_steam_libraries() {
    local steam_roots=(
        "$HOME/.local/share/Steam"
        "$HOME/.steam/steam"
        "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam"
        "$HOME/Library/Application Support/Steam"
    )

    local root vdf lib_path
    for root in "${steam_roots[@]}"; do
        if [ -d "$root" ]; then
            echo "$root"
            vdf="$root/steamapps/libraryfolders.vdf"
            if [ -f "$vdf" ]; then
                while IFS= read -r lib_path; do
                    if [ -n "$lib_path" ] && [ -d "$lib_path" ]; then
                        echo "$lib_path"
                    fi
                done < <(grep -o '"path"[[:space:]]*"[^"]*"' "$vdf" | sed -E 's/.*"path"[[:space:]]*"([^"]*)".*/\1/' | sed 's|\\\\|/|g' || true)
            fi
        fi
    done
}

# --- Locate Steam game directory ---
find_game_dir() {
    if [ -n "${PG2_GAME_DIR:-}" ] && [ -d "$PG2_GAME_DIR" ]; then
        echo "$PG2_GAME_DIR"
        return 0
    fi
    local app_id="$STEAM_APP_ID"
    local lib manifest install_dir

    while IFS= read -r lib; do
        manifest="$lib/steamapps/appmanifest_${app_id}.acf"
        if [ -f "$manifest" ]; then
            install_dir=$(grep -o '"installdir"[[:space:]]*"[^"]*"' "$manifest" | sed -E 's/.*"installdir"[[:space:]]*"([^"]*)".*/\1/' || true)
            if [ -n "$install_dir" ] && [ -d "$lib/steamapps/common/$install_dir" ]; then
                echo "$lib/steamapps/common/$install_dir"
                return 0
            fi
        fi

        if [ -d "$lib/steamapps/common/Pixel Gun 2" ]; then
            echo "$lib/steamapps/common/Pixel Gun 2"
            return 0
        fi
    done < <(list_steam_libraries)

    return 1
}

# --- Detect active Proton name from compatdata config_info ---
# Works around newer Steam builds replacing appcache/appinfo.vdf with sharded
# appcache/appinfo/appinfo_*.vdf files, which breaks protontricks' auto-lookup.
detect_proton_version() {
    if [ -n "${PROTON_VERSION:-}" ]; then
        echo "$PROTON_VERSION"
        return 0
    fi

    local config_info="" game_dir lib candidate
    if game_dir=$(find_game_dir); then
        candidate="$(dirname "$(dirname "$game_dir")")/compatdata/${STEAM_APP_ID}/config_info"
        [ -f "$candidate" ] && config_info="$candidate"
    fi

    if [ -z "$config_info" ]; then
        while IFS= read -r lib; do
            candidate="$lib/steamapps/compatdata/${STEAM_APP_ID}/config_info"
            if [ -f "$candidate" ]; then
                config_info="$candidate"
                break
            fi
        done < <(list_steam_libraries)
    fi

    [ -n "$config_info" ] || return 1

    # Line 2 points to "<steamapps>/common/<installdir>/files/share/fonts/"
    local fonts_path proton_root install_dir proton_steamapps acf acf_installdir acf_name
    fonts_path=$(sed -n '2p' "$config_info")
    fonts_path="${fonts_path%/}"
    [[ "$fonts_path" == */files/share/fonts ]] || return 1

    proton_root="${fonts_path%/files/share/fonts}"
    install_dir="$(basename "$proton_root")"
    proton_steamapps="$(dirname "$(dirname "$proton_root")")"

    for acf in "$proton_steamapps"/appmanifest_*.acf; do
        [ -f "$acf" ] || continue
        acf_installdir=$(grep -o '"installdir"[[:space:]]*"[^"]*"' "$acf" | head -n 1 | sed -E 's/.*"installdir"[[:space:]]*"([^"]*)".*/\1/' || true)
        if [ "$acf_installdir" = "$install_dir" ]; then
            acf_name=$(grep -o '"name"[[:space:]]*"[^"]*"' "$acf" | head -n 1 | sed -E 's/.*"name"[[:space:]]*"([^"]*)".*/\1/' || true)
            if [ -n "$acf_name" ]; then
                echo "$acf_name"
                return 0
            fi
        fi
    done

    return 1
}

# Check if actual Windows game executable is running under Wine/Proton
is_game_running() {
    local pid cmdline
    while read -r pid; do
        [ -n "$pid" ] || continue
        cmdline=$(tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null || true)
        if [[ -n "$cmdline" && "$cmdline" != *"reaper"* && "$cmdline" != *"run.sh"* ]]; then
            return 0
        fi
    done < <(pgrep -f -i "Pixel Gun 2\.exe" || true)
    return 1
}

check_build() {

    if [ ! -f "$BIN_DIR/$DLL_NAME" ]; then
        error "$DLL_NAME not found."
        if [[ "$BIN_DIR" == *"build/bin"* ]]; then
            echo "    Run build first: ./scripts/build release --injector"
        fi
        exit 1
    fi

    if [ ! -f "$BIN_DIR/$INJECTOR_NAME" ]; then
        error "$INJECTOR_NAME not found."
        if [[ "$BIN_DIR" == *"build/bin"* ]]; then
            echo "    Run build first: ./scripts/build release --injector"
        fi
        exit 1
    fi

    success "Binaries found"
}

# --- Launch via Wine / Protontricks ---
launch_wine() {
    cd "$BIN_DIR"
    local APP_ID="$STEAM_APP_ID"
    local OS_TYPE="$(uname -s)"

    if [[ "$OS_TYPE" == "Darwin" ]]; then
        # macOS handling
        warn "macOS detected. Protontricks is not used here."
        info "If you are using CrossOver or Whisky, you must run $INJECTOR_NAME manually"
        info "inside the exact same bottle/prefix where Pixel Gun 2 is running."
        echo ""
        info "Injector path: $BIN_DIR/$INJECTOR_NAME"
        exit 1
    fi

    # Check protontricks (Native or Flatpak)
    local PROTON_CMD=()
    if command -v protontricks &>/dev/null; then
        PROTON_CMD=(protontricks)
    elif command -v flatpak &>/dev/null && flatpak list --app 2>/dev/null | grep -q com.github.Matoking.protontricks; then
        PROTON_CMD=(flatpak run com.github.Matoking.protontricks)
    else
        error "protontricks is not installed."
        warn "It is required to inject into a Steam (Proton) game process."
        echo "    Arch Linux: sudo pacman -S protontricks"
        echo "    Flatpak:    flatpak install flathub com.github.Matoking.protontricks"
        exit 1
    fi

    echo ""
    info "Waiting for Pixel Gun 2.exe (timeout: 90s)..."

    local retries=0
    local max_retries=90
    while ! is_game_running; do
        sleep 1
        retries=$((retries + 1))
        if [ "$retries" -ge "$max_retries" ]; then
            error "Timed out waiting for game process. Exiting background task to prevent leak."
            exit 1
        fi
    done
    success "Game Detected"

    info "Waiting 3 seconds for Wine/Proton prefix stabilization..."
    sleep 3

    info "Launching $INJECTOR_NAME via Protontricks..."

    # Set PROTON_VERSION when detectable to bypass protontricks' appcache/appinfo.vdf lookup
    local proton_version=""
    if proton_version=$(detect_proton_version); then
        info "Detected Proton version: $proton_version"
        if [ "${PROTON_CMD[0]}" = "flatpak" ]; then
            PROTON_CMD=(flatpak run "--env=PROTON_VERSION=$proton_version" com.github.Matoking.protontricks)
        else
            PROTON_CMD=(env "PROTON_VERSION=$proton_version" "${PROTON_CMD[@]}")
        fi
    fi

    # Execute with Protontricks (--no-wait prevents interactive prompts or exit delays)
    "${PROTON_CMD[@]}" -c "wine \"./$INJECTOR_NAME\" --no-wait --timeout 60" "$APP_ID"
}

# --- Show game location ---
locate_game() {
    if game_dir=$(find_game_dir); then
        success "Game found at: $game_dir"
    else
        warn "Game not found in default Steam paths."
        echo ""
        info "Searched in:"
        echo "    ~/.local/share/Steam/steamapps/common/Pixel Gun 2"
        echo "    ~/.steam/steam/steamapps/common/Pixel Gun 2"
        echo "    ~/.var/app/com.valvesoftware.Steam/..."
    fi
}

# --- Show status ---
show_status() {
    info "Binaries:"
    if [ -f "$BIN_DIR/$DLL_NAME" ] || [ -f "$BIN_DIR/lib$DLL_NAME" ]; then
        success "  $DLL_NAME      ✓"
    else
        error "  $DLL_NAME      ✗ (Missing)"
    fi

    if [ -f "$BIN_DIR/$INJECTOR_NAME" ]; then
        success "  $INJECTOR_NAME    ✓"
    else
        error "  $INJECTOR_NAME    ✗ (Missing)"
    fi

    echo ""
    info "Protontricks:"
    if command -v protontricks &>/dev/null; then
        success "  protontricks installed ✓"
    elif command -v flatpak &>/dev/null && flatpak list --app 2>/dev/null | grep -q com.github.Matoking.protontricks; then
        success "  protontricks (Flatpak) ✓"
    else
        warn "  protontricks installed ✗"
    fi

    echo ""
    info "Game location:"
    locate_game
}

# --- Main ---
main() {
    banner

    for arg in "$@"; do
        if [[ "$arg" == *"/steamapps/"* || "$arg" == *"proton"* || "$arg" == *"SteamLinuxRuntime"* || "$arg" == *"reaper"* ]]; then
            info "Steam Launch Option detected. Preparing environment..."
            check_build
            launch_wine &

            info "Starting game via exec..."
            exec "$@"
        fi
    done

    case "${1:-inject}" in
        inject)
            check_build
            launch_wine
            ;;
        locate)
            locate_game
            ;;
        status)
            show_status
            ;;
        help|-h|--help)
            echo "  Usage: $0 [command]"
            echo ""
            echo "  Commands:"
            echo "    inject     — Launch injector via Wine (default)"
            echo "    locate     — Find Steam game installation"
            echo "    status     — Check build artifacts and dependencies"
            echo "    help       — Show this help message"
            echo ""
            echo "  Steam Launch Option:"
            echo "    /path/to/scriptsrun.sh %command%"
            echo ""
            ;;
        *)
            error "Unknown command: $1"
            echo "  Run '$0 help' for usage."
            exit 1
            ;;
    esac
}

main "$@"
