# ky-prism — instalacja, kopie i przenoszenie

Wszystko robi jeden skrypt, `./run.sh`, zgodny z POSIX sh. Instaluje
ky-prism na koncie użytkownika (`~/.local`). Brakujące pakiety pobiera
z oficjalnych repozytoriów systemu: przez `sudo` na Linuksie, `doas` lub
`sudo` na BSD. Nie zmienia ustawień systemu i nie dodaje obcych repozytoriów,
z jednym wyjątkiem na wyraźną zgodę: na RHEL 10 i pochodnych opcja
`--repozytoria` włącza CRB, EPEL i Remi-safe (niżej).

Obsługiwane systemy: Ubuntu 24.04 i 26.04, Debian 13, Fedora 40+, RHEL 10
(także AlmaLinux, Rocky Linux i CentOS Stream 10), Arch Linux i pochodne
(Omarchy, Manjaro, EndeavourOS), FreeBSD 14/15, OpenBSD 7.6+ (także 8.0).
Wymagane: GTK ≥ 4.12, Qt ≥ 6.4, libvips, LibRaw, OpenGL lub OpenGL ES oraz
GCC 11 albo Clang 16 lub nowszy.

**Gdy kompilator jest nowszy od programu** (Arch, Omarchy i Fedora
aktualizują GCC najszybciej), `./run.sh install` radzi sobie sam, po kolei:

1. Ostrzeżenia kompilatora nigdy nie zatrzymują instalacji.
2. Gdy kompilator NVIDII nie przyjmuje systemowego GCC, instalator szuka
   starszego (`g++-15` … `g++-11`). Bez niego program działa bez dekodera NVIDII.
3. Gdy nie kompiluje się coś, czego się nie instaluje (poprzednie okno Qt,
   program testowy), instalator to pomija. Testy pilnujące plików użytkownika
   muszą przejść zawsze.
4. Gdy nie kompiluje się sam program, instalator próbuje innego
   zainstalowanego kompilatora: starszego GCC, na końcu Clang.
5. Gdy nie przechodzi samo sprawdzanie źródeł i skryptu, instalator to wypisuje
   i idzie dalej. Testy programu, instalatora i kopii ustawień muszą przejść.

Kompilator można też wskazać: `CXX=clang++ ./run.sh install`. Na Arch
i Omarchy zapasowy kompilator to `sudo pacman -S clang`, na Ubuntu i Debianie
`sudo apt install clang`, a na Fedorze i RHEL `sudo dnf install clang`.
Biblioteki systemu mogą być zbudowane nowszym GCC niż wskazany.

## 1. Przygotowanie systemu (raz)

Potrzebny jest tylko Python 3. Resztę `./run.sh install` dobierze sam.

| System | Polecenie |
| --- | --- |
| Ubuntu 24.04 / 26.04, Debian, Mint | `sudo apt install git python3` |
| Arch, Omarchy, Manjaro, EndeavourOS | `sudo pacman -Syu --needed git python` |
| Fedora | `sudo dnf install git python3` |
| RHEL 10, AlmaLinux, Rocky, CentOS Stream 10 | `sudo dnf install git python3`, potem `./run.sh install --repozytoria` — niżej |
| FreeBSD, OpenBSD | dwa warianty — niżej |

### RHEL 10 i pochodne: CRB, EPEL i Remi-safe

Części pakietów nie ma w repozytoriach RHEL: LibRaw jest w EPEL 10, a
libvips nie ma ani w RHEL, ani w EPEL 10 — jest w Remi-safe. EPEL wymaga
CRB. `./run.sh install` sprawdza, czy te repozytoria są włączone; jeśli nie,
zatrzymuje się i wypisuje polecenia. `./run.sh install --repozytoria` to
zgoda, żeby zrobił to sam: włącza CRB (`subscription-manager` na RHEL,
`dnf config-manager --set-enabled crb` na Almie, Rocky i CentOS Stream),
pobiera klucze EPEL 10 i Remi 2024, sprawdza ich odciski
(`7D8D15CBFC4E62688591FB2633D98517E37ED158`,
`CF1DF0057CE85DFF5B2F2A37C2FD3B2C2A0948E4`) i dopiero wtedy instaluje
pakiety `epel-release` i `remi-release`. Działa tylko na x86_64; na innych
architekturach włącz repozytoria sam.

Na RHEL 10 zdjęcia HEIC z iPhone'a oraz filmy H.264/HEVC (z telefonu), WMV3
i AV1 wymagają kodeków z RPM Fusion, którego skrypt nigdy nie dodaje sam:
konfiguracja według <https://rpmfusion.org/Configuration>, potem
`sudo dnf install libavcodec-freeworld libheif-freeworld`. Bez RPM Fusion
działają filmy VP8/VP9, MPEG-1/2/4, H.263 i WMV1/2 (sprzętowo przez NVIDIA
także H.264 i HEVC).

### Podgląd filmów: pakiety opcjonalne

Do miniatur filmów potrzebne są `ffmpeg` i `ffprobe`, do odtwarzania
GStreamer z wtyczkami. Odtwarzacz ky-prism to własny potok GStreamera (nie
moduł multimediów GTK), więc do jego zbudowania potrzebne są też pliki
nagłówkowe GStreamera; bez nich program się buduje, a strona filmu proponuje
inny program. `./run.sh install` instaluje te pakiety w osobnym kroku, który
nigdy nie przerywa instalacji, i tylko te, które system oferuje. Zdjęcia
działają bez nich. `python3 -B dependencies.py video` pokazuje, czego jeszcze
brakuje.

| System | Pakiety do filmów |
| --- | --- |
| Ubuntu 24.04 | `ffmpeg gstreamer1.0-tools gstreamer1.0-plugins-base gstreamer1.0-plugins-good gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly gstreamer1.0-libav gstreamer1.0-pulseaudio libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev` |
| Ubuntu 26.04 | jak wyżej, z `gstreamer1.0-plugins-extra` |
| Arch, Omarchy | `ffmpeg gstreamer gst-plugins-base gst-plugins-good gst-plugins-bad gst-plugins-ugly gst-libav gst-plugin-va` (nagłówki są w pakietach) |
| RHEL 10 i pochodne | `ffmpeg-free gstreamer1-plugin-libav` (EPEL), `gstreamer1-devel gstreamer1-plugins-base-devel` (CRB) oraz `gstreamer1 gstreamer1-plugins-base gstreamer1-plugins-good gstreamer1-plugins-bad-free gstreamer1-plugins-ugly-free` |
| FreeBSD 15 | `ffmpeg gstreamer1 gstreamer1-plugins gstreamer1-plugins-good gstreamer1-plugins-bad gstreamer1-plugins-ugly gstreamer1-libav gstreamer1-plugins-vorbis gstreamer1-plugins-opus gstreamer1-plugins-ogg gstreamer1-plugins-aom gstreamer1-plugins-pulse` |
| OpenBSD 8.0 | `ffmpeg gstreamer1 gst-plugins-base gst-plugins-good gst-plugins-bad gst-plugins-ugly gst-libav` |

Dekodery NVIDIA (NVDEC) są w `gstreamer1.0-plugins-bad` / `gst-plugins-bad-libs`
/ `gstreamer1-plugins-bad-free` i działają ze sterownikiem NVIDIA; na BSD ich
nie ma.

Na kartach AMD i Intel filmy dekoduje VA-API (wtyczka `va` z tych samych
pakietów, wybierana sama). Potrzebny jest sterownik VA-API; instalator
rozpoznaje kartę i go proponuje. Bez niego filmy dekoduje procesor.

| System | AMD | Intel |
| --- | --- | --- |
| Ubuntu, Debian | `mesa-va-drivers` | `intel-media-va-driver`, starsze układy `i965-va-driver` |
| Arch, Omarchy | jest w `mesa` | `intel-media-driver`, starsze układy `libva-intel-driver` |
| Fedora | `mesa-va-drivers`; H.264 i HEVC z RPM Fusion (`mesa-va-drivers-freeworld`) | z RPM Fusion (`intel-media-driver`) |
| FreeBSD | jest w `mesa-dri` | `libva-intel-media-driver`, starsze układy `libva-intel-driver` |

Na laptopie z dwiema kartami bez NVIDII drugą wybiera
`DRI_PRIME=1 ky-prism`. Szczegóły o kartach NVIDIA: [NVIDIA.md](NVIDIA.md).

### Zdjęcia z serwera SSH (SFTP): pakiety opcjonalne

Do przeglądania zdjęć i filmów z serwera potrzebne są `sshfs` i `ssh`.
`./run.sh install` uruchomione w terminalu proponuje je raz, na samym końcu
zależności. Odmowa jest zapamiętana w `~/.local/state/ky-prism/bez-serwerow-ssh`
(usuń ten plik, aby zapytać ponownie), a nieudana instalacja tych pakietów
niczego nie przerywa. Bez nich przycisk „Serwer SSH” się nie pokazuje i reszta
programu działa jak dotąd. `python3 -B dependencies.py remote` pokazuje, czego
brakuje.

| System | Pakiety | Co jeszcze |
| --- | --- | --- |
| Ubuntu, Debian | `sshfs openssh-client` | — |
| Arch, Omarchy | `sshfs openssh` | — |
| Fedora | `fuse-sshfs openssh-clients` | — |
| RHEL 10 i pochodne | `fuse-sshfs openssh-clients` | EPEL |
| FreeBSD | `fusefs-sshfs` | root: `kldload fusefs` i `sysctl vfs.usermount=1`, na stałe `sysrc kld_list+=fusefs` i wpis w `/etc/sysctl.conf` |
| OpenBSD | `sshfs-fuse` | serwer może podłączyć tylko root; okno pokazuje gotowe polecenie `doas` |

W programie: przycisk „Serwer SSH” nad listą albo `Ctrl+Alt+U`, adres w postaci
`użytkownik@serwer`, opcjonalnie port i folder. Program używa kluczy i ustawień
z `~/.ssh`. Gdy serwer lub klucz wymaga hasła, pyta o nie w oknie i nigdzie go
nie zapisuje. Serwer jest podłączany tylko do odczytu: zapis odrzuca już
system na Twoim komputerze, zanim cokolwiek trafi do serwera.

#### Tylko do odczytu także po stronie serwera

Tego program nie może zagwarantować, bo decyduje o tym serwer. Można to
ustawić na serwerze dla osobnego konta. Na końcu `/etc/ssh/sshd_config` dopisz
(zamiast `foto` nazwa konta):

```
Match User foto
    ForceCommand internal-sftp -R
```

Sprawdź plik poleceniem `sudo sshd -t` i wczytaj go ponownie:

| System na serwerze | Polecenie |
| --- | --- |
| Ubuntu, Debian | `sudo systemctl reload ssh` |
| Arch, Omarchy, Fedora, RHEL | `sudo systemctl reload sshd` |
| FreeBSD | `service sshd reload` (jako root) |
| OpenBSD | `doas rcctl reload sshd` |

Takie konto może tylko czytać pliki przez SFTP i nie uruchomi żadnego
polecenia. Usuwanie z wyeksportowanej listy (niżej) wykonaj wtedy z innego
konta na tym serwerze.

#### Duplikaty na serwerze

„Znajdź duplikaty” działa też w folderze na serwerze. Program tylko czyta:
porównuje całą zawartość plików, a dowiązania pomija. Niczego na serwerze nie
usuwa, dlatego przycisku „Do kosza” tam nie ma. Zaznacz zbędne kopie i wybierz
„Eksportuj listę”. Powstaje jeden plik na Twoim dysku. Jest w nim lista
wszystkich grup (`=` zostaje, `-` do usunięcia) i skrypt, który uruchamiasz sam:

```
ssh jan@nas sh -s proba < 'duplikaty-nas-2026-12-27.sh'   # tylko pokazuje
ssh jan@nas sh -s usun < 'duplikaty-nas-2026-12-27.sh'    # usuwa na stałe
```

Gotowe polecenia, z adresem i portem Twojego serwera, pokazuje okno po
zapisaniu i początek pliku. Tuż przed usunięciem skrypt sprawdza na serwerze,
że kopia, która zostaje, istnieje, jest innym plikiem i ma tę samą zawartość
bajt po bajcie. W razie wątpliwości plik zostaje. Skrypt przerwany w trakcie
usuwania może zostawić jeden plik z dopiskiem `.ky-prism` w nazwie: to cały
plik, wystarczy przywrócić mu nazwę.

| System na serwerze | Gdy pliki należą do innego użytkownika | Gdy brakuje `cmp` |
| --- | --- | --- |
| Ubuntu, Debian | `sudo sh duplikaty-ky-prism.sh proba` | `sudo apt install diffutils` |
| Arch, Omarchy | `sudo sh duplikaty-ky-prism.sh proba` | `sudo pacman -S diffutils` |
| Fedora, RHEL | `sudo sh duplikaty-ky-prism.sh proba` | `sudo dnf install diffutils` |
| FreeBSD | `su -m root -c 'sh duplikaty-ky-prism.sh proba'` | jest w systemie |
| OpenBSD | `doas sh duplikaty-ky-prism.sh proba` | jest w systemie |

Te polecenia wpisuje się na serwerze, po skopiowaniu listy przez
`scp 'duplikaty-nas-2026-12-27.sh' jan@nas:duplikaty-ky-prism.sh`. Po udanej
próbie zamień `proba` na `usun`.

Serwer NAS może pokazywać przez SFTP krótsze ścieżki niż ma naprawdę. Próba
napisze wtedy, że plików nie ma. Dopisz ich początek, na przykład
`sh -s proba /volume1`.

Duplikaty w folderach sieciowych, które sam zamontujesz (NFS, SMB, własne
`sshfs`), działają jak na zwykłym dysku, razem z koszem.

### FreeBSD i OpenBSD: po co root i dwa warianty

**Root jest potrzebny wyłącznie do instalacji pakietów systemowych**: GTK,
Qt, libvips, LibRaw, CMake i Python. Na BSD pakiety (`pkg`, `pkg_add`) może
instalować tylko root. Wszystko inne skrypt robi na Twoim koncie i zapisuje
tylko w Twoim katalogu domowym (`~/.local`): sprawdza źródła, kompiluje,
uruchamia testy, instaluje program, wpis w menu i ikonę. Pakietów
systemowych nie da się na BSD zainstalować bez roota — wybierasz tylko, kto
wykona ten jeden krok.

**Wariant A — skrypt sam instaluje pakiety (przez sudo/doas).** Raz, jako
root:
- FreeBSD: `pkg install -y git python3 sudo`, potem w `visudo` odkomentuj
  `%wheel ALL=(ALL:ALL) ALL`.
- OpenBSD: `pkg_add git python%3`, potem **dopisz** regułę (istniejący plik
  zostaje):
  `grep -qx 'permit persist :wheel' /etc/doas.conf || echo 'permit persist :wheel' >> /etc/doas.conf`.

Potem jako zwykły użytkownik z grupy `wheel`: `git clone …`, `cd ky-prism`,
`./run.sh install`. Skrypt sam doinstaluje brakujące pakiety, pytając
o Twoje hasło.

**Wariant B — bez roota w skrypcie.** Raz, jako root (Ty albo
administrator), wszystkie pakiety naraz:
- FreeBSD: `pkg install -y git cmake pkgconf python3 qt6-base gtk4 libepoxy vips libraw lcms2 jpeg-turbo libglvnd mesa-libs desktop-file-utils xdg-utils`
- OpenBSD: `pkg_add git cmake python%3 qt6-qtbase gtk+4 libvips libraw lcms2 jpeg desktop-file-utils xdg-utils`

Potem jako dowolny użytkownik, bez grupy `wheel`, sudo i doas:
`git clone …`, `cd ky-prism`, `./run.sh install --bez-roota`. Skrypt nigdy
nie wywoła sudo ani doas. Gdy jakiegoś pakietu brakuje, zatrzyma się
i wypisze dokładne polecenie dla roota.

**Różnice:**

| | Wariant A | Wariant B |
| --- | --- | --- |
| Root robi raz | Git, Python, reguła sudo/doas | wszystkie pakiety |
| Twoje konto | w grupie `wheel`, może używać sudo/doas | dowolne |
| `./run.sh install` | doinstalowuje pakiety sam (pyta o hasło) | nigdy nie podnosi uprawnień |
| Nowa wersja potrzebuje nowego pakietu | instaluje się automatycznie | skrypt wypisze polecenie dla roota |
| Dla kogo | własny komputer | komputer współdzielony, konto bez uprawnień administratora |

Program działa w sesji graficznej X11 albo Wayland z OpenGL.

## 2. Instalacja z GitHuba

```sh
git clone https://github.com/rolandkorgowski/ky-prism.git
cd ky-prism
./run.sh install
```

Na BSD w wariancie B: `./run.sh install --bez-roota`.

`install` wykonuje po kolei:
1. sprawdza sumy kontrolne źródeł,
2. instaluje brakujące pakiety,
3. kompiluje program,
4. uruchamia testy,
5. instaluje program, wpis w menu aplikacji i ikonę.

Przed nadpisaniem plików robi ich kopię w
`~/.local/state/omarchy-prism/install-backups/`.

Aktualizacja: `git pull && ./run.sh install`.

**PATH na BSD.** Jeśli polecenie `ky-prism` nie działa w terminalu, dopisz
do `~/.profile` linię `export PATH="$HOME/.local/bin:$PATH"` i zaloguj się
ponownie. Menu aplikacji działa bez tego.

**Pendrive (USB)** w programie korzysta z `udisksctl`, więc działa tylko na
Linuksie. Na BSD zamontuj nośnik systemowo i otwórz jego katalog.

**OpenBSD: kolor i EXIF.** Pakiet libvips w OpenBSD jest zbudowany bez lcms2
i bez libexif. Dlatego:
- Zdjęcia z osadzonym profilem ICC są pokazywane jako sRGB. Panel
  informacji o tym pisze. Zdjęć w CMYK nie da się otworzyć.
- Panel EXIF pokazuje mniej pól.
- Orientacja zdjęcia (pion/poziom) działa, bo ky-prism czyta ją z EXIF sam.

## 3. Kopie zapasowe — `./run.sh backup`

```sh
./run.sh backup               # w terminalu pyta: ustawienia czy cały program
./run.sh backup --ustawienia  # ulubione, zakładki, adresy serwerów, język, krycie interfejsu
./run.sh backup --program     # źródła, historia git, zbudowany program + ustawienia
./run.sh restore backups/ky-prism-ustawienia-RRRRMMDD-GGMMSS.tar.gz
```

- **Miejsce kopii.** Kopie trafiają do `backups/` w katalogu programu (prawa
  700), a pliki mają prawa 600. Kolejna kopia nigdy nie nadpisuje
  poprzedniej.
- **Co jest w kopii.** Bez zdjęć i bez cache miniatur.
- **Co przyjmuje `restore`.** Kopię ustawień, kopię programu albo paczkę z
  `export`. Każdy plik jest sprawdzany (format, rozmiar, brak dowiązań
  symbolicznych). Obecne ustawienia są najpierw zapisywane w
  `backups/ky-prism-ustawienia-przed-przywroceniem-….tar.gz`.

## 4. Przenoszenie — `./run.sh export`

```sh
./run.sh export               # w terminalu pyta, dokąd przenosisz
./run.sh export --system      # inny komputer lub inny system
./run.sh export --konto       # inne konto na tym samym komputerze
./run.sh export --system --bez-ustawien
```

| Wariant | Plik w `dist/` | Zawartość |
| --- | --- | --- |
| `--system` | `ky-prism-WERSJA-przeniesienie.tar.gz` | źródła, historia git, ustawienia; kompilacja na miejscu |
| `--konto` | `ky-prism-WERSJA-na-konto.tar.gz` | to samo i gotowy program — bez kompilacji |

W każdej paczce są `KOPIA.txt` (co zawiera, z jakiego systemu) i
`INSTALACJA.txt` (te kroki w skrócie). Obok paczki powstaje plik `.sha256`.

Na docelowym komputerze lub koncie:

```sh
tar xzf ky-prism-0.26.2-przeniesienie.tar.gz
cd ky-prism-0.26.2
./run.sh
```

`./run.sh` w rozpakowanej paczce najpierw pokazuje, co zrobi, i pyta o zgodę.
Potem przywraca ustawienia z paczki i instaluje program. To samo ręcznie:
`./run.sh import`, a następnie `./run.sh install`.

Gotowy program z paczki `--konto` instaluje się tylko wtedy, gdy system,
wersja i biblioteki się zgadzają. W innym wypadku `./run.sh install`
kompiluje ky-prism na miejscu. `./run.sh install --kompiluj` wymusza
kompilację.

### Gotowy program dla jednego systemu — `./run.sh binarka`

```sh
./run.sh binarka              # paczka w dist/
./run.sh binarka /inny/katalog
```

Program jest kompilowany od zera w osobnym katalogu (`build-binarka/`),
sprawdzany testami bez okna i pakowany razem ze źródłami. Powstaje na przykład
`dist/ky-prism-0.26.2-ubuntu-26.04-x86_64.tar.gz` i plik `.sha256`. W paczce nie
ma ustawień ani historii git, więc można ją przekazać innym.

Binarka pasuje do systemu, na którym powstała: tej samej nazwy, wersji
i architektury. Paczkę dla Fedory robi się więc na Fedorze, a dla FreeBSD na
FreeBSD. Procesor może być inny: flagi z otoczenia (`CXXFLAGS`,
`-march=native`) są pomijane, a szybsze instrukcje program wybiera po starcie.

Skrypt wypisuje, czego program potrzebuje, i zapisuje to w `KOPIA.txt`: wersję
glibc, libstdc++ i Qt, biblioteki oraz pakiety, z których pochodzą.

Na drugim komputerze wystarczy rozpakować paczkę i uruchomić
`./run.sh install`. Skrypt:

- porównuje system i sumę kontrolną programu,
- uruchamia program na próbę: system musi znaleźć każdą bibliotekę i każdą
  funkcję w potrzebnej wersji,
- doinstalowuje brakujące pakiety (z `--bez-roota` tylko podaje polecenie),
- a gdy coś nadal nie pasuje, mówi co i kompiluje program na miejscu.

Na Arch, Omarchy i innych systemach bez numeru wersji starsza paczka może po
aktualizacji przestać pasować. Wtedy program po prostu skompiluje się na
miejscu.

Historię git z paczki odtworzysz poleceniem
`git clone ky-prism.git.bundle ky-prism`.

## Sprawdzone systemy

Instalację z paczki `export --system` sprawdzono w maszynach wirtualnych:
rozpakowanie, `./run.sh import`, `./run.sh install` z pakietami
z oficjalnych repozytoriów, testy i start programu. Wyniki są w
`docs/HISTORY.md`, w sekcji tej wersji.
