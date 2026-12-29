#!/bin/sh
# ky-prism — skrypt uruchomieniowy i narzędziowy.
# Autor programu: Krzysztof Kylen Lenartowicz.
#
#   ./run.sh                     w rozpakowanej paczce (export, kopia programu):
#                                ustawienia z paczki + instalacja (pyta przed zmianami);
#                                w klonie git: ta pomoc
#   ./run.sh install [--kompiluj] [--bez-roota] [--repozytoria]
#                                zależności z repozytoriów systemu (sudo/doas), kompilacja,
#                                testy i instalacja do ~/.local; w paczce „na konto”
#                                gotowy program bez kompilacji (--kompiluj wymusza);
#                                --bez-roota: nigdy sudo/doas — brakujące pakiety
#                                wypisuje jako polecenie dla roota; pakiety do podglądu
#                                filmów (ffmpeg, GStreamer) są opcjonalne i nie
#                                przerywają instalacji; --repozytoria (RHEL 10, Alma,
#                                Rocky, CentOS Stream 10): zgoda na włączenie CRB, EPEL
#                                i Remi-safe (libvips) z kluczami sprawdzanymi po odcisku
#   ./run.sh build | test        kompilacja / kompilacja i wszystkie testy
#   ./run.sh binarka [KATALOG]   gotowy program dla tego systemu: kompilacja od zera, testy
#                                i paczka w ./dist/ (albo KATALOG) z listą wymagań (glibc,
#                                biblioteki, pakiety). Na innym komputerze z tym samym
#                                systemem instaluje się przez ./run.sh, bez kompilacji
#   ./run.sh run [ZDJĘCIE]       uruchom zbudowany program
#   ./run.sh backup [--ustawienia|--program]
#                                kopia do ./backups/: same ustawienia (ulubione, zakładki, serwery,
#                                język, krycie) albo cały program (źródła, historia git,
#                                zbudowany program, ustawienia); bez opcji — wybór
#   ./run.sh restore PLIK        przywróć ustawienia z kopii albo z paczki export
#   ./run.sh export [--system|--konto] [--bez-ustawien]
#                                paczka do ./dist/: --system (inny komputer lub system:
#                                źródła, kompilacja na miejscu), --konto (inne konto tego
#                                komputera: także gotowy program); bez opcji — wybór
#   ./run.sh import [PLIK]       w rozpakowanej paczce: ustawienia z paczki
#   ./run.sh dependencies [check|plan|install|video|remote]
#   ./run.sh verify              zgodność zainstalowanych plików z rejestrem
#   ./run.sh gtk-test [--screenshots KATALOG | --stress N]
#   ./run.sh diagnose-hang PID [--seconds N]
#
# Zgodny z POSIX sh: Ubuntu 24.04/26.04, Debian, Fedora, Arch/Omarchy, FreeBSD, OpenBSD.
# Opis instalacji na każdym systemie: docs/INSTALACJA.md.

set -eu
root=$(cd -- "$(dirname -- "$0")" && pwd -P)

say() { printf '\033[1;32m[ky-prism]\033[0m %s\n' "$*"; }
die() { printf '\033[1;31m[ky-prism]\033[0m %s\n' "$*" >&2; exit 1; }

# Polecenie instalacji pakietu na tym systemie (podpowiedź, gdy czegoś brakuje).
install_hint() {
    case "$(uname -s)" in
        FreeBSD) echo "su -m root -c 'pkg install -y $*'  (albo: sudo pkg install $*)" ;;
        OpenBSD) echo "doas pkg_add $*" ;;
        Linux)
            if command -v apt-get >/dev/null 2>&1; then echo "sudo apt install $*"
            elif command -v pacman >/dev/null 2>&1; then echo "sudo pacman -S --needed $*"
            elif command -v dnf >/dev/null 2>&1; then echo "sudo dnf install $*"
            else echo "zainstaluj: $*"; fi ;;
        *) echo "zainstaluj: $*" ;;
    esac
}

# Narzędzia skryptu są w Pythonie 3 — wymaganym także do budowania.
need_python() {
    command -v python3 >/dev/null 2>&1 && return 0
    case "$(uname -s)" in
        OpenBSD) pkg=python%3 ;;
        Linux) command -v pacman >/dev/null 2>&1 && pkg=python || pkg=python3 ;;
        *) pkg=python3 ;;
    esac
    die "Brak python3. Zainstaluj go: $(install_hint "$pkg")  — potem ponów ./run.sh $*"
}

jobs() {
    if [ -n "${PRISM_BUILD_JOBS:-}" ]; then echo "$PRISM_BUILD_JOBS"; return; fi
    n=$(getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)
    # Kompilacja Qt/GTK zużywa ok. 1 GiB RAM na zadanie.
    [ "$n" -gt 4 ] && n=4
    echo "$n"
}

prism_py() { python3 -B "$root/prismctl.py" "$@"; }

# Katalog kompilacji; „binarka” ma własny, żeby nie zależeć od wcześniejszych
# ustawień i flag.
build=$root/build

compiler_line() { "$@" --version 2>/dev/null | head -n 1; }

# Konfiguracja CMake; argumenty to dodatkowe opcje.
configure() {
    fresh=""
    # Katalog build skopiowany z innego klonu/komputera ma obcy cache.
    if [ -f "$build/CMakeCache.txt" ] && ! grep -Fqx "CMAKE_HOME_DIRECTORY:INTERNAL=$root" "$build/CMakeCache.txt"; then
        fresh=--fresh
    fi
    # Inny kompilator (CXX=g++-13) albo nowa wersja po aktualizacji systemu:
    # CMake pamięta poprzedni, więc katalog build zaczyna od nowa.
    # shellcheck disable=SC2086
    compiler=$(compiler_line ${CXX:-c++})
    if [ -f "$build/CMakeCache.txt" ] \
        && [ "$compiler" != "$(cat "$build/kompilator.txt" 2>/dev/null)" ]; then
        fresh=--fresh
    fi
    cmake $fresh -S "$root" -B "$build" -DCMAKE_BUILD_TYPE=Release \
        -DPRISM_WITH_NVJPEG="$nvjpeg" -DPRISM_REQUIRE_NVJPEG_RUNTIME="$runtime_check" \
        -DPRISM_WERROR="$werror" "$@" || return 1
    echo "$compiler" > "$build/kompilator.txt"
}

# Konfiguracja, której nie zatrzyma moduł karty NVIDIA.
prepare() {
    if configure "$@"; then return 0; fi
    { [ "$lenient" = 1 ] && [ "$nvjpeg" = AUTO ]; } || return 1
    say "Konfiguracja nie udała się. Próbuję jeszcze raz bez dekodera NVIDIA."
    nvjpeg=OFF
    configure "$@"
}

# Kompiluje wszystko albo jeden cel.
compile() {
    if [ $# -gt 0 ]; then cmake --build "$build" -j "$(jobs)" --target "$1"
    else cmake --build "$build" -j "$(jobs)"; fi
}

# Testy, bez których program nie jest instalowany: pilnują plików użytkownika
# i czytania zdjęć.
basic_tests='decode file_copy file_trash duplicates formats photo_turn'

# Coś się nie skompilowało. Dodatki nie mogą zatrzymać instalacji: moduł karty
# NVIDIA, poprzednie okno Qt (nieinstalowane) i część programów testowych.
# Tylko dla install, binarka i program; przy pracy nad programem (build, test)
# każdy błąd ma być widoczny.
rescue() {
    if [ "$nvjpeg" = AUTO ] && grep -q '"enabled":true' "$build/nvjpeg-build.json" 2>/dev/null \
        && ! compile prism_nvjpeg; then
        say "Dekoder NVIDIA nie kompiluje się tym kompilatorem. Program będzie działał bez niego."
        nvjpeg=OFF
        configure || return 1
        if compile; then return 0; fi
    fi
    compile ky-prism || return 1
    say "Program się skompilował, ale nie wszystkie programy testowe. Pomijam poprzednie okno Qt i jego testy."
    configure -DPRISM_BUILD_QT_LEGACY=OFF || return 1
    if compile; then return 0; fi
    say "Zostają testy podstawowe: $basic_tests."
    for name in $basic_tests; do
        case "$name" in
            decode) compile prism-test || return 1 ;;
            *) compile "prism-$(echo "$name" | tr _ -)-test" || return 1 ;;
        esac
    done
    tests=basic
}

configure_and_build() {
    runtime_check=OFF
    if [ "$1" = install ] && [ "${PRISM_WITH_NVJPEG:-AUTO}" = ON ]; then runtime_check=ON; fi
    # Ostrzeżenia kompilatora są błędami tylko przy pracy nad programem
    # (build, test). Instalacja nigdy nie staje na ostrzeżeniu nowszego
    # kompilatora (np. GCC 16 na Arch/Omarchy). PRISM_WERROR=0 wyłącza to
    # także dla build i test.
    werror=ON
    lenient=0
    if [ "$1" = install ] || [ "$1" = binarka ] || [ "$1" = program ]; then werror=OFF; lenient=1; fi
    if [ "${PRISM_WERROR:-1}" = 0 ]; then werror=OFF; fi
    nvjpeg=${PRISM_WITH_NVJPEG:-AUTO}
    tests=all
    # -U: po wcześniejszym awaryjnym pominięciu znów próbuje wszystkiego.
    if prepare -UPRISM_BUILD_QT_LEGACY; then
        if compile; then return 0; fi
        [ "$lenient" = 1 ] || return 1
        if rescue; then return 0; fi
    fi
    [ "$lenient" = 1 ] || return 1
    # Sam program się nie skompilował: może inny zainstalowany kompilator.
    if [ -z "${CXX:-}" ]; then
        system=$(compiler_line c++)
        for other in g++-15 g++-14 g++-13 g++-12 g++-11 clang++; do
            command -v "$other" >/dev/null 2>&1 || continue
            # Bez pierwszego słowa: c++ i g++-15 bywają tym samym programem.
            line=$(compiler_line "$other")
            [ "${line#* }" != "${system#* }" ] || continue
            say "Kompilacja nie udała się ($system). Próbuję jeszcze raz przez $other."
            CXX=$other; export CXX
            nvjpeg=${PRISM_WITH_NVJPEG:-AUTO}
            if prepare -UPRISM_BUILD_QT_LEGACY; then
                if compile; then return 0; fi
                if rescue; then return 0; fi
            fi
        done
        unset CXX
        say "Kompilacja nie udała się ($system). Pierwszy błąd jest wyżej, w linii ze słowem error."
        say "Można doinstalować inny kompilator i wskazać go, np.: CXX=clang++ ./run.sh $1"
    fi
    return 1
}

# Testy bez okna, po których program można zainstalować albo spakować. Test
# prawdziwego okna (etykieta "display") zależy od kompozytora: należy do
# build/test, ale nigdy nie blokuje instalacji. Długi test stabilności filmów
# (etykieta "stress", ok. 75 s) też, a także próba połączenia z serwerem przez
# sshfs (etykieta "mount").
headless_tests() {
    if [ "$tests" = basic ]; then
        ctest --test-dir "$build" --output-on-failure -R "^($(echo "$basic_tests" | tr ' ' '|'))\$"
    else
        ctest --test-dir "$build" --output-on-failure -LE 'display|stress|mount'
    fi
}

# Testy Pythona, które sprawdzają źródła i ten skrypt, a nie zbudowany program.
# Ich błąd jest dla autora: nie może zatrzymać instalacji działającego programu.
source_tests='test_build_flags test_formats test_language_catalog test_warp_assets'

# Testy Pythona. Instalator i kopie ustawień (oraz każdy test spoza listy wyżej)
# muszą przejść zawsze.
python_tests() {
    if [ "$lenient" = 0 ]; then
        python3 -B -m unittest discover -s "$root/tests" -p 'test_*.py'
        return
    fi
    required=""
    for file in "$root"/tests/test_*.py; do
        name=${file##*/}
        name=${name%.py}
        case " $source_tests " in
            *" $name "*) ;;
            *) required="$required $name" ;;
        esac
    done
    # shellcheck disable=SC2086
    (cd "$root/tests" && python3 -B -m unittest $required) || return 1
    # shellcheck disable=SC2086
    if ! (cd "$root/tests" && python3 -B -m unittest $source_tests); then
        say "Nie przeszło sprawdzanie źródeł (wyżej). Program jest zbudowany i przetestowany, więc praca idzie dalej."
        say "To błąd do zgłoszenia autorowi ky-prism, nie wina tego komputera."
    fi
}

nvidia_env() {
    if [ -d /proc/driver/nvidia/gpus ]; then
        export __NV_PRIME_RENDER_OFFLOAD=1 __GLX_VENDOR_LIBRARY_NAME=nvidia
    fi
}

action=${1:-}
case "$action" in
    "")
        # Rozpakowana paczka: pierwsze uruchomienie (ustawienia + instalacja).
        if [ -f "$root/KOPIA.txt" ] && [ ! -f "$root/.ky-prism-z-paczki" ]; then
            need_python
            exec python3 -B "$root/prismctl.py" z-paczki
        fi
        sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'
        ;;
    -h|--help|help)
        sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'
        ;;
    build|test|install|binarka|binary|program) # program: kompilacja jak install, dla „export --konto”
        need_python "$action"
        shift
        [ "$action" != binary ] || action=binarka
        compile=0
        noroot=""
        repos=""
        out=""
        for a in "$@"; do
            [ "$action" != binarka ] || case "$a" in
                -*) die "Nieznana opcja $action: $a" ;;
                *) [ -z "$out" ] || die "binarka: podaj jeden katalog"; out=$a; continue ;;
            esac
            case "$a" in
                --kompiluj|--compile) compile=1 ;;
                --bez-roota|--no-root) noroot=--bez-roota ;;
                --repozytoria|--setup-rhel-repos) repos=--repozytoria ;;
                *) die "Nieznana opcja $action: $a" ;;
            esac
        done
        python3 -B "$root/package.py" check-source
        # Paczka z gotowym programem dla tego systemu — bez kompilacji.
        # Kod 3: brakuje pakietów, a bez roota nie wolno ich doinstalować.
        ready=1
        if [ "$action" = install ] && [ "$compile" = 0 ] && [ ! -f "$root/build/ky-prism" ] \
            && [ -f "$root/prebuilt/ky-prism" ]; then
            ready=0
            prism_py prebuilt-ready $noroot || ready=$?
            [ "$ready" != 3 ] || exit 3
        fi
        if [ "$ready" = 0 ]; then
            say "Instalacja gotowego programu z paczki (bez kompilacji; ./run.sh install --kompiluj wymusza kompilację)"
            # Filmy i serwery SSH są opcjonalne: tu tylko informacja, co jeszcze doinstalować.
            python3 -B "$root/dependencies.py" video || true
            python3 -B "$root/dependencies.py" remote || true
            exec python3 -B "$root/package.py" install --prebuilt
        fi
        python3 -B "$root/i18n/generate.py" --check
        if [ "$action" = install ]; then python3 -B "$root/dependencies.py" install $noroot $repos
        else python3 -B "$root/dependencies.py" check; fi
        if [ "$action" = binarka ]; then
            # Program dla każdego procesora tej architektury, nie tylko tego:
            # bez -march=native i podobnych flag z otoczenia.
            unset CXXFLAGS CFLAGS CPPFLAGS LDFLAGS CUDAFLAGS
            build=$root/build-binarka
            PRISM_BUILD_DIR=$build
            export PRISM_BUILD_DIR # testy instalacji biorą program stąd
        fi
        configure_and_build "$action" || exit 1
        case "$action" in build|program) exit 0 ;; esac
        if [ "$action" = test ]; then ctest --test-dir "$build" --output-on-failure
        else headless_tests; fi
        python_tests
        if [ "$action" = binarka ]; then exec python3 -B "$root/prismctl.py" binarka --build "$build" ${out:+--katalog "$out"}; fi
        if [ "$action" = install ]; then exec python3 -B "$root/package.py" install; fi
        ;;
    backup|restore|export|import|z-paczki)
        need_python "$action"
        shift
        if [ "$action" = export ] || [ "$action" = backup ]; then
            # Stara forma: ./run.sh export KATALOG — paczka trafia do KATALOG.
            case "${1:-}" in
                ""|-*) ;;
                *) [ -d "$1" ] || mkdir -p "$1"; dir=$1; shift; set -- "$@" --katalog "$dir" ;;
            esac
        fi
        exec python3 -B "$root/prismctl.py" "$action" "$@"
        ;;
    run)
        shift
        exec "$root/build/ky-prism" "$@"
        ;;
    gtk-test)
        # Prawdziwe okno GTK w sesji; --screenshots KATALOG zapisuje PNG, --stress N mierzy pamięć.
        shift
        nvidia_env
        exec "$root/build/prism-gtk-test" "$@"
        ;;
    gpu-test)
        # Poprzednie płótno Qt (ky-prism-qt); budowane tylko z Qt Widgets.
        if [ -d /proc/driver/nvidia/gpus ] && [ -n "${DISPLAY:-}" ]; then
            export __NV_PRIME_RENDER_OFFLOAD=1 __GLX_VENDOR_LIBRARY_NAME=nvidia QT_QPA_PLATFORM=xcb
        fi
        exec "$root/build/prism-gpu-test"
        ;;
    gallery-bench)
        shift
        for arg in "$@"; do
            if [ "$arg" = --gpu ] && [ -d /proc/driver/nvidia/gpus ] && [ -n "${DISPLAY:-}" ]; then
                export __NV_PRIME_RENDER_OFFLOAD=1 __GLX_VENDOR_LIBRARY_NAME=nvidia QT_QPA_PLATFORM=xcb
            fi
        done
        exec "$root/build/prism-gallery-bench" "$@"
        ;;
    dependencies)
        need_python "$action"
        exec python3 -B "$root/dependencies.py" "${2:-check}"
        ;;
    nvjpeg-test) exec "$root/build/prism-nvjpeg-test" --require-nvjpeg ;;
    nvjpeg-sanitize)
        sanitizer=$(command -v compute-sanitizer || true)
        if [ -z "$sanitizer" ] && [ -x /opt/cuda/bin/compute-sanitizer ]; then sanitizer=/opt/cuda/bin/compute-sanitizer; fi
        [ -n "$sanitizer" ] || die 'Brakuje compute-sanitizer z CUDA Toolkit.'
        exec "$sanitizer" --tool memcheck --leak-check full --error-exitcode 1 "$root/build/prism-nvjpeg-test" --require-nvjpeg
        ;;
    nvjpeg-bench) shift; exec "$root/build/prism-nvjpeg-test" "$@" --no-reference --require-nvjpeg ;;
    cpu-bench) shift; exec "$root/build/prism-nvjpeg-test" "$@" --cpu ;;
    diagnose-hang) need_python "$action"; shift; exec python3 -B "$root/diagnose-hang.py" "$@" ;;
    publish) need_python "$action"; shift; exec python3 -B "$root/publication/prepare.py" "$@" ;;
    verify) need_python "$action"; exec python3 -B "$root/package.py" verify ;;
    *)
        sed -n '2,/^$/p' "$0" | sed 's/^# \{0,1\}//'
        die "Nieznane polecenie: $action"
        ;;
esac
