#!/usr/bin/env bash
set -euo pipefail

cd "$(dirname "${BASH_SOURCE[0]}")"

TARGET="linux64"
RENDERER="fast"
RENDERER_EXPLICIT=0
VIDEO_BACKEND="CPU"
AUDIO_BACKEND="${AUDIO_BACKEND:-LEGACY}"
HQ_SOUNDFONT="${HQ_SOUNDFONT:-}"
AUDIO_FLAG_EXPLICIT=0
TURBO_VK_DIR="$PWD/.cache/deps/turbo-vulkan"
TURBO_VK_URL="https://github.com/kkozhelin/turbo-switch-vulkan/releases/download/v2.0/turbo-switch-vulkan-v2.0-standard.zip"
O_LEVEL=""
DEBUG=0
LTO=0
ASAN=0
CLEAN=0
CLEAN_ALL=0
DRY_RUN=0
JOBS="$(nproc)"

usage() {
    cat <<'EOF'
Usage: ./build.sh [options]
Sans argument, lance le menu interactif.

Cibles :
  -linux64, --linux64     Build Linux 64 bits (défaut)
  -linux32, --linux32     Build Linux 32 bits
  -switch,  --switch      Build Nintendo Switch (aarch64 / libnx)
  -gba,     --gba         Build ROM GBA native

Backend vidéo (cibles portables uniquement) :
  -cpu,    --cpu          VIDEO_BACKEND=CPU (défaut)
  -vulkan, --vulkan       VIDEO_BACKEND=VULKAN

Backend audio (cibles portables uniquement) :
  -hq,     --hq           AUDIO_BACKEND=HQ (auto-détecte GeneralUser-GS.sf2)
  -sf2 <path>, --sf2 <path>
                          Définit HQ_SOUNDFONT=<path> et active AUDIO_BACKEND=HQ
                          (accepte aussi -sf2=<path>)

Renderer (backend CPU uniquement) :
  -fast, --fast           RENDERER_FAST_DRAW (défaut)
  -easy, --easy           RENDERER_EASY_DRAW

Optimisation et flags :
  -O0 | -O1 | -O2 | -O3 | -Og
  -debug, --debug         Active DEBUG=1 (O_LEVEL=g si non précisé)
  -lto, -ltoauto, --lto, --lto=auto
                          Active LTO=1 (-flto=auto)
  -asan, --asan           Active ASan + UBSan (Linux uniquement)

Contrôle :
  -clean, --clean         Supprime les .o et binaires de la cible (préserve assets/)
  -clean-all, --clean-all Supprime tout build/<dir> (portable) ou lance make tidy (gba)
  -j N, -jN               Nombre de jobs parallèles (défaut: $(nproc))
  --dry-run               Affiche les actions et la commande make sans exécuter
  -h, --help              Affiche cette aide

Exemple :
  ./build.sh -linux64 -vulkan -hq
  ./build.sh -linux64 -vulkan -sf2 GeneralUser-GS.sf2
EOF
}

die_usage() {
    echo "Erreur : $*" >&2
    echo "Utilise ./build.sh --help pour la liste des options." >&2
    exit 2
}

prompt_interactive() {
    echo "=== Build pokeemerald-expansion ==="
    echo "1) Cible :"
    echo "   [1] linux64 (défaut)"
    echo "   [2] linux32"
    echo "   [3] switch"
    echo "   [4] gba"
    read -r -p "Choix [1] : " ans_target
    case "${ans_target:-1}" in
        1) TARGET="linux64" ;;
        2) TARGET="linux32" ;;
        3) TARGET="switch" ;;
        4) TARGET="gba" ;;
        *) die_usage "Cible invalide : $ans_target" ;;
    esac

    if [[ "$TARGET" != "gba" ]]; then
        echo "2) Backend vidéo :"
        echo "   [1] cpu (défaut)"
        echo "   [2] vulkan"
        read -r -p "Choix [1] : " ans_video
        case "${ans_video:-1}" in
            1) VIDEO_BACKEND="CPU" ;;
            2) VIDEO_BACKEND="VULKAN" ;;
            *) die_usage "Backend vidéo invalide : $ans_video" ;;
        esac

        if [[ "$VIDEO_BACKEND" == "CPU" ]]; then
            echo "2b) Renderer CPU :"
            echo "   [1] fast (RENDERER_FAST_DRAW, défaut)"
            echo "   [2] easy (RENDERER_EASY_DRAW)"
            read -r -p "Choix [1] : " ans_renderer
            case "${ans_renderer:-1}" in
                1) RENDERER="fast" ;;
                2) RENDERER="easy" ;;
                *) die_usage "Renderer invalide : $ans_renderer" ;;
            esac
        fi

        echo "2c) Backend audio :"
        echo "   [1] LEGACY (GBA 8-bit natif, défaut)"
        echo "   [2] HQ (PCM16 + Freeverb)"
        read -r -p "Choix [1] : " ans_audio
        case "${ans_audio:-1}" in
            1) AUDIO_BACKEND="LEGACY"; HQ_SOUNDFONT="" ;;
            2)
                AUDIO_BACKEND="HQ"
                if [[ -z "$HQ_SOUNDFONT" && -f "GeneralUser-GS.sf2" ]]; then
                    read -r -p "SoundFont .sf2/.sf3 [GeneralUser-GS.sf2] : " ans_sf2
                    HQ_SOUNDFONT="${ans_sf2:-GeneralUser-GS.sf2}"
                else
                    read -r -p "SoundFont .sf2/.sf3 (vide = fallback 8-bit) : " ans_sf2
                    HQ_SOUNDFONT="${ans_sf2:-}"
                fi
                if [[ -n "$HQ_SOUNDFONT" && ! -f "$HQ_SOUNDFONT" ]]; then
                    echo "Erreur : SoundFont introuvable : $HQ_SOUNDFONT" >&2
                    exit 1
                fi
                ;;
            *) die_usage "Backend audio invalide : $ans_audio" ;;
        esac
    fi

    echo "3) Profil :"
    echo "   [1] release (-O2, défaut)"
    echo "   [2] perf (-O3)"
    echo "   [3] perf+lto (-O3 -flto=auto)"
    echo "   [4] debug (-Og)"
    echo "   [5] asan (-Og + ASan/UBSan, Linux uniquement)"
    read -r -p "Choix [1] : " ans_profile
    case "${ans_profile:-1}" in
        1) O_LEVEL="2"; LTO=0; DEBUG=0; ASAN=0 ;;
        2) O_LEVEL="3"; LTO=0; DEBUG=0; ASAN=0 ;;
        3) O_LEVEL="3"; LTO=1; DEBUG=0; ASAN=0 ;;
        4) O_LEVEL="g"; LTO=0; DEBUG=1; ASAN=0 ;;
        5) O_LEVEL="g"; LTO=0; DEBUG=1; ASAN=1 ;;
        *) die_usage "Profil invalide : $ans_profile" ;;
    esac

    read -r -p "4) Nettoyage préalable des .o ? (o/N) : " ans_clean
    case "${ans_clean:-N}" in
        o|O|oui|OUI|y|Y) CLEAN=1 ;;
        n|N|non|NON|"") CLEAN=0 ;;
        *) die_usage "Réponse invalide : $ans_clean" ;;
    esac

    read -r -p "5) Nombre de jobs [${JOBS}] : " ans_jobs
    if [[ -n "${ans_jobs:-}" ]]; then
        JOBS="$ans_jobs"
    fi
}

parse_cli() {
    while [[ $# -gt 0 ]]; do
        case "$1" in
            -linux64|--linux64) TARGET="linux64" ;;
            -linux32|--linux32) TARGET="linux32" ;;
            -switch|--switch)   TARGET="switch" ;;
            -gba|--gba)         TARGET="gba" ;;
            -fast|--fast)       RENDERER="fast"; RENDERER_EXPLICIT=1 ;;
            -easy|--easy)       RENDERER="easy"; RENDERER_EXPLICIT=1 ;;
            -cpu|--cpu)         VIDEO_BACKEND="CPU" ;;
            -vulkan|--vulkan)   VIDEO_BACKEND="VULKAN" ;;
            -hq|--hq)           AUDIO_BACKEND="HQ"; AUDIO_FLAG_EXPLICIT=1 ;;
            -sf2|--sf2)
                shift
                [[ $# -gt 0 ]] || die_usage "Option -sf2 requiert un chemin de SoundFont."
                HQ_SOUNDFONT="$1"
                AUDIO_BACKEND="HQ"
                AUDIO_FLAG_EXPLICIT=1
                ;;
            -sf2=*|--sf2=*)
                HQ_SOUNDFONT="${1#*=}"
                [[ -n "$HQ_SOUNDFONT" ]] || die_usage "Option -sf2 requiert un chemin de SoundFont."
                AUDIO_BACKEND="HQ"
                AUDIO_FLAG_EXPLICIT=1
                ;;
            -O0|-O1|-O2|-O3|-Og)
                O_LEVEL="${1#-O}"
                ;;
            -debug|--debug)
                DEBUG=1
                ;;
            -lto|-ltoauto|--lto|--lto=auto)
                LTO=1
                ;;
            -asan|--asan)
                ASAN=1
                ;;
            -clean|--clean)
                CLEAN=1
                ;;
            -clean-all|--clean-all)
                CLEAN_ALL=1
                ;;
            -j)
                shift
                [[ $# -gt 0 ]] || die_usage "Option -j requiert un entier."
                JOBS="$1"
                ;;
            -j*)
                JOBS="${1#-j}"
                ;;
            --dry-run)
                DRY_RUN=1
                ;;
            -h|--help)
                usage
                exit 0
                ;;
            *)
                die_usage "Option inconnue : $1"
                ;;
        esac
        shift
    done
}

if [[ $# -eq 0 ]]; then
    prompt_interactive
else
    parse_cli "$@"
fi

if ! [[ "$JOBS" =~ ^[1-9][0-9]*$ ]]; then
    die_usage "Nombre de jobs invalide : $JOBS"
fi

if [[ "$ASAN" -eq 1 && ( "$TARGET" == "gba" || "$TARGET" == "switch" ) ]]; then
    die_usage "--asan est uniquement supporté sur linux64 et linux32 (pas sur $TARGET)."
fi

if [[ "$VIDEO_BACKEND" == "VULKAN" && "$TARGET" == "gba" ]]; then
    die_usage "--vulkan n'est pas supporté sur la cible gba."
fi

if [[ "$VIDEO_BACKEND" == "VULKAN" && "$RENDERER_EXPLICIT" -eq 1 ]]; then
    echo "Note : -fast/-easy est ignoré avec -vulkan."
fi

# Gestion du backend audio HQ / SoundFont
if [[ "$TARGET" == "gba" ]]; then
    if [[ "$AUDIO_FLAG_EXPLICIT" -eq 1 ]]; then
        echo "Avertissement : -hq/-sf2 est ignoré sur la cible gba (build ROM natif inchangé)." >&2
    fi
elif [[ "$AUDIO_BACKEND" == "HQ" ]]; then
    if [[ -z "$HQ_SOUNDFONT" ]]; then
        if [[ -f "GeneralUser-GS.sf2" ]]; then
            HQ_SOUNDFONT="GeneralUser-GS.sf2"
        else
            echo "Avertissement : GeneralUser-GS.sf2 introuvable à la racine ; le build HQ sera compilé sans banque embarquée (fallback 8-bit)." >&2
        fi
    elif [[ ! -f "$HQ_SOUNDFONT" ]]; then
        echo "Erreur : SoundFont introuvable : $HQ_SOUNDFONT" >&2
        exit 1
    fi
fi

if [[ -z "$O_LEVEL" ]]; then
    if [[ "$DEBUG" -eq 1 ]]; then
        O_LEVEL="g"
    elif [[ "$TARGET" != "gba" ]]; then
        O_LEVEL="2"
    fi
fi

case "$RENDERER" in
    fast) TILE_RENDERER="RENDERER_FAST_DRAW" ;;
    easy) TILE_RENDERER="RENDERER_EASY_DRAW" ;;
esac

BUILD_SUBDIR=""
case "$TARGET" in
    linux64) BUILD_SUBDIR="build/portable64" ;;
    linux32) BUILD_SUBDIR="build/portable" ;;
    switch)  BUILD_SUBDIR="build/switch" ;;
    gba)     BUILD_SUBDIR="" ;;
esac

clean_portable_objs() {
    local dir="$1"
    if [[ ! -d "$dir" ]]; then
        return 0
    fi
    if [[ "$DRY_RUN" -eq 1 ]]; then
        echo "[dry-run] Nettoyage des .o et binaires dans $dir (préserve $dir/assets)"
        return 0
    fi
    echo "Nettoyage des .o et binaires dans $dir (préserve $dir/assets)..."
    find "$dir" -path "$dir/assets" -prune -o -type f -name '*.o' -exec rm -f {} +
    rm -f "$dir/pokeemerald-expansion" "$dir/pokeemerald-expansion.elf" "$dir/pokeemerald-expansion.nro" "$dir/pokeemerald-expansion.nacp"
}

write_profile_stamp() {
    local dir="$1"
    local stamp_file="$dir/.profile.stamp"
    local sig="$2"
    if [[ "$DRY_RUN" -eq 1 ]]; then
        echo "[dry-run] Écriture de $stamp_file : $sig"
        return 0
    fi
    mkdir -p "$dir"
    printf '%s\n' "$sig" > "$stamp_file"
}

ensure_turbo_vulkan() {
    if [[ -f "$TURBO_VK_DIR/lib/libvulkan.a" && -f "$TURBO_VK_DIR/stubs/switch_elf_stubs.c" ]]; then
        return 0
    fi
    if [[ "$DRY_RUN" -eq 1 ]]; then
        echo "[dry-run] Téléchargerait $TURBO_VK_URL vers $TURBO_VK_DIR"
        return 0
    fi

    echo "Téléchargement de turbo-switch-vulkan v2.0..."
    local tmp_zip tmp_dir found_lib found_stub
    tmp_zip="$(mktemp /tmp/turbo-switch-vulkan-XXXXXX.zip)"
    tmp_dir="$(mktemp -d /tmp/turbo-switch-vulkan-XXXXXX)"
    trap 'rm -f "$tmp_zip"; rm -rf "$tmp_dir"' RETURN

    curl -fL "$TURBO_VK_URL" -o "$tmp_zip"
    sha256sum "$tmp_zip"
    unzip -q "$tmp_zip" -d "$tmp_dir"

    found_lib="$(find "$tmp_dir" -type f -name 'libvulkan.a' | head -n 1)"
    found_stub="$(find "$tmp_dir" -type f -name 'switch_elf_stubs.c' | head -n 1)"
    if [[ -z "$found_lib" || -z "$found_stub" ]]; then
        echo "Erreur : libvulkan.a ou switch_elf_stubs.c introuvable dans l'archive." >&2
        exit 1
    fi

    mkdir -p "$TURBO_VK_DIR/lib" "$TURBO_VK_DIR/stubs"
    cp "$found_lib" "$TURBO_VK_DIR/lib/libvulkan.a"
    cp "$found_stub" "$TURBO_VK_DIR/stubs/switch_elf_stubs.c"
    echo "turbo-switch-vulkan installé dans $TURBO_VK_DIR"
}

# Construction de la commande make exacte
make_cmd=()
case "$TARGET" in
    gba)
        make_cmd=(make -j"$JOBS")
        if [[ -n "$O_LEVEL" ]]; then
            make_cmd+=("O_LEVEL=$O_LEVEL")
        fi
        if [[ "$LTO" -eq 1 ]]; then
            make_cmd+=("LTO=1")
        fi
        if [[ "$DEBUG" -eq 1 ]]; then
            make_cmd+=("DEBUG=1")
        fi
        ;;
    linux64)
        make_cmd=(make PORTABLE=1 IS64BIT=1 TARGET_OS=LINUX)
        if [[ "$VIDEO_BACKEND" == "CPU" ]]; then
            make_cmd+=("TILE_RENDERER=$TILE_RENDERER")
        fi
        make_cmd+=("VIDEO_BACKEND=$VIDEO_BACKEND" "AUDIO_BACKEND=$AUDIO_BACKEND")
        if [[ -n "$HQ_SOUNDFONT" ]]; then
            make_cmd+=("HQ_SOUNDFONT=$HQ_SOUNDFONT")
        fi
        make_cmd+=("O_LEVEL=$O_LEVEL" "LTO=$LTO" "ASAN=$ASAN")
        if [[ "$DEBUG" -eq 1 ]]; then
            make_cmd+=("DEBUG=1")
        fi
        make_cmd+=(-j"$JOBS" portable)
        ;;
    linux32)
        make_cmd=(make PORTABLE=1 IS64BIT=0 TARGET_OS=LINUX)
        if [[ "$VIDEO_BACKEND" == "CPU" ]]; then
            make_cmd+=("TILE_RENDERER=$TILE_RENDERER")
        fi
        make_cmd+=("VIDEO_BACKEND=$VIDEO_BACKEND" "AUDIO_BACKEND=$AUDIO_BACKEND")
        if [[ -n "$HQ_SOUNDFONT" ]]; then
            make_cmd+=("HQ_SOUNDFONT=$HQ_SOUNDFONT")
        fi
        make_cmd+=("O_LEVEL=$O_LEVEL" "LTO=$LTO" "ASAN=$ASAN")
        if [[ "$DEBUG" -eq 1 ]]; then
            make_cmd+=("DEBUG=1")
        fi
        make_cmd+=(-j"$JOBS" portable)
        ;;
    switch)
        export DEVKITPRO="${DEVKITPRO:-/opt/devkitpro}"
        switch_path_prefix=""
        if [[ -d "$DEVKITPRO/devkitA64/bin" ]]; then
            switch_path_prefix="$DEVKITPRO/devkitA64/bin"
        fi
        if [[ -d "$DEVKITPRO/tools/bin" ]]; then
            if [[ -n "$switch_path_prefix" ]]; then
                switch_path_prefix="$switch_path_prefix:$DEVKITPRO/tools/bin"
            else
                switch_path_prefix="$DEVKITPRO/tools/bin"
            fi
        fi
        if [[ -n "$switch_path_prefix" ]]; then
            export PATH="$switch_path_prefix:$PATH"
        fi

        make_cmd=(make PORTABLE=1 IS64BIT=1 TARGET_OS=SWITCH)
        if [[ "$VIDEO_BACKEND" == "CPU" ]]; then
            make_cmd+=("TILE_RENDERER=$TILE_RENDERER")
        fi
        make_cmd+=("VIDEO_BACKEND=$VIDEO_BACKEND" "AUDIO_BACKEND=$AUDIO_BACKEND")
        if [[ -n "$HQ_SOUNDFONT" ]]; then
            make_cmd+=("HQ_SOUNDFONT=$HQ_SOUNDFONT")
        fi
        make_cmd+=("O_LEVEL=$O_LEVEL" "LTO=$LTO")
        if [[ "$VIDEO_BACKEND" == "VULKAN" ]]; then
            make_cmd+=("TURBO_VK_DIR=$TURBO_VK_DIR")
        fi
        if [[ "$DEBUG" -eq 1 ]]; then
            make_cmd+=("DEBUG=1")
        fi
        make_cmd+=(-j"$JOBS" switch)
        ;;
esac

# Contrôles spécifiques Switch
if [[ "$TARGET" == "switch" ]]; then
    if ! grep -qE 'TARGET_OS.*SWITCH' Makefile; then
        echo "Info : la cible TARGET_OS=SWITCH n'est pas encore câblée dans Makefile." >&2
        if [[ "$DRY_RUN" -eq 0 ]]; then
            exit 1
        fi
    elif [[ "$DRY_RUN" -eq 0 ]]; then
        if ! command -v aarch64-none-elf-gcc >/dev/null 2>&1; then
            echo "Erreur : aarch64-none-elf-gcc introuvable (DEVKITPRO=$DEVKITPRO)." >&2
            exit 1
        fi
    fi
    if [[ "$VIDEO_BACKEND" == "VULKAN" ]]; then
        ensure_turbo_vulkan
    fi
fi

# Nettoyage demandé explicitement
if [[ "$CLEAN_ALL" -eq 1 ]]; then
    if [[ "$TARGET" == "gba" ]]; then
        if [[ "$DRY_RUN" -eq 1 ]]; then
            echo "[dry-run] + make tidy"
        else
            echo "+ make tidy"
            make tidy
        fi
    else
        if [[ "$DRY_RUN" -eq 1 ]]; then
            echo "[dry-run] rm -rf $BUILD_SUBDIR"
        else
            echo "Suppression de $BUILD_SUBDIR..."
            rm -rf "$BUILD_SUBDIR"
        fi
    fi
elif [[ "$CLEAN" -eq 1 && "$TARGET" != "gba" ]]; then
    clean_portable_objs "$BUILD_SUBDIR"
fi

# Garde .profile.stamp pour les cibles portables
if [[ "$TARGET" != "gba" ]]; then
    video_sig="$(printf '%s' "$VIDEO_BACKEND" | tr '[:upper:]' '[:lower:]')"
    PROFILE_SIG="target=${TARGET}|O=${O_LEVEL}|lto=${LTO}|asan=${ASAN}|debug=${DEBUG}|video=${video_sig}"
    STAMP_FILE="$BUILD_SUBDIR/.profile.stamp"
    NEED_STAMP_CLEAN=0

    if [[ -f "$STAMP_FILE" ]]; then
        CURRENT_SIG="$(cat "$STAMP_FILE")"
        if [[ "$CURRENT_SIG" != "$PROFILE_SIG" ]]; then
            echo "Profil modifié ($CURRENT_SIG -> $PROFILE_SIG)."
            NEED_STAMP_CLEAN=1
        fi
    elif [[ -d "$BUILD_SUBDIR" ]] && find "$BUILD_SUBDIR" -path "$BUILD_SUBDIR/assets" -prune -o -type f -name '*.o' -print -quit | grep -q .; then
        echo "Objets .o détectés dans $BUILD_SUBDIR sans .profile.stamp."
        NEED_STAMP_CLEAN=1
    fi

    if [[ "$NEED_STAMP_CLEAN" -eq 1 && "$CLEAN" -eq 0 && "$CLEAN_ALL" -eq 0 ]]; then
        clean_portable_objs "$BUILD_SUBDIR"
    fi
fi

# Affichage du résumé audio et de la commande exacte
if [[ "$TARGET" != "gba" ]]; then
    if [[ "$AUDIO_BACKEND" == "HQ" && -n "$HQ_SOUNDFONT" ]]; then
        echo "Audio: HQ ($HQ_SOUNDFONT)"
    elif [[ "$AUDIO_BACKEND" == "HQ" ]]; then
        echo "Audio: HQ (sans banque embarquée, fallback 8-bit)"
    else
        echo "Audio: $AUDIO_BACKEND"
    fi
fi
printf '+'
for arg in "${make_cmd[@]}"; do
    printf ' %s' "$arg"
done
printf '\n'

if [[ "$DRY_RUN" -eq 1 ]]; then
    if [[ "$TARGET" != "gba" ]]; then
        echo "[dry-run] Profil : $PROFILE_SIG"
    fi
    exit 0
fi

if [[ "$TARGET" != "gba" ]]; then
    write_profile_stamp "$BUILD_SUBDIR" "$PROFILE_SIG"
fi

exec "${make_cmd[@]}"
