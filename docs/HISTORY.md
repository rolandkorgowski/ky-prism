# ky-prism — historia zmian (dziennik deweloperski)

Raporty `reports/…` wymienione niżej są lokalnymi logami z testów i nie są publikowane w repozytorium.

## 0.26.2 — instalacja na Arch, Omarchy i Fedorze

- Wersje 0.26.0 i 0.26.1 kompilowały się na Omarchy, a potem zatrzymywały
  instalację na trzech testach `test_build_flags`. Błąd był w samym teście:
  jego udawany `cmake` używał zapisu `${*##…}`, który bash (czyli `sh` na Arch
  i Fedorze) rozumie inaczej niż dash na Ubuntu. Program i kompilacja były dobre.
- Test działa teraz tak samo w każdej powłoce, a nowy test uruchamia funkcje
  `run.sh` w każdej zainstalowanej: dash, bash, ash i ksh.
- Sprawdzanie źródeł i samego skryptu nie zatrzymuje już instalacji: wypisuje
  błąd i idzie dalej. Testy programu, instalatora i kopii ustawień nadal muszą
  przejść.

## 0.26.1 — szybsze zdjęcia AVIF na Ubuntu i Debianie

- Instalator proponuje pakiet `libheif-plugin-dav1d`. libheif sam wybiera
  wtedy szybszy dekoder: AVIF 12 Mpx otwiera się 107 ms zamiast 250 ms,
  miniatura 113 ms zamiast 255 ms. Piksele są identyczne. Kod programu jest bez
  zmian. Pakiet jest opcjonalny; system, który go nie ma, pomija go.
- `docs/NVIDIA.md`: próba szybszego odczytu HEIC poza programem i jej wyniki.

## 0.26.0 — gotowy program dla systemu, odporność na inne wersje GCC

Skrypt `./run.sh`:

- `./run.sh binarka` buduje gotowy program dla systemu, na którym działa:
  kompilacja od zera, testy bez okna i paczka w `dist/`. Podaje wymaganą wersję
  glibc, libstdc++ i Qt, biblioteki oraz pakiety, z których pochodzą. Na innym
  komputerze z tym samym systemem `./run.sh install` instaluje ją bez
  kompilacji i doinstalowuje brakujące pakiety. Najpierw uruchamia program na
  próbę; gdy coś nie pasuje, mówi co i kompiluje na miejscu.
- Instalacja nie kończy się już błędem, gdy nowy kompilator odrzuci coś, czego
  się nie instaluje. Gdy odrzuci sam program, skrypt próbuje innego
  zainstalowanego kompilatora.
- Dekoder NVIDIA jest pomijany tylko wtedy, gdy to on się nie kompiluje.
  Wcześniej tracił go każdy, u kogo zawiodło cokolwiek.
- `export --konto` zawsze kompiluje bieżące źródła i nie zatrzymuje się na
  ostrzeżeniach. Wcześniej mógł spakować starszy program pod nowym numerem.
- Fedora i RHEL: doinstalowywany jest `vips-heif`. Bez niego libvips nie otwiera
  tam zdjęć HEIC i AVIF.
- Komunikaty błędów skryptu nie zawierają zmiennych środowiska użytkownika.

Kompilacja:

- Starszy GCC na nowszym systemie (`CXX=g++-13`, czyli nasza własna podpowiedź)
  nie potrafił połączyć programu, bo Qt z systemu potrzebuje nowszej biblioteki
  C++. Teraz łączy, a program i tak działa z biblioteką systemową.
- Clang nie wymaga już osobnego pakietu OpenMP.
- Usunięte ostrzeżenie GCC 12 (`sftp_link.cpp`) i funkcja, którą Qt wycofuje
  (`QImage::mirrored`).

Karty AMD, Intel i grafika zintegrowana:

- Stopka nazywa to, co naprawdę rysuje: karta NVIDIA, grafika AMD, grafika
  Intel albo procesor. Dotąd na każdym komputerze bez NVIDII radziła sprawdzić
  wybór karty.
- Grafika wbudowana w procesor bierze pamięć z RAM, więc zdjęcie trzyma na
  niej najwyżej jedną szesnastą RAM (od 256 do 768 MiB). Karta NVIDIA ma jak
  dotąd 768 MiB.
- Instalator na komputerze z grafiką AMD lub Intel proponuje sterownik VA-API,
  dzięki któremu filmy dekoduje karta. Brak pakietu niczego nie przerywa.
- Gdy sterownik karty (NVIDIA, AMD albo Intel) zawiedzie przy filmie, nasz
  odtwarzacz gra ten sam film dalej od tego samego miejsca, dekodując go
  procesorem. Wcześniej kończył się błędem. Po dwóch filmach z rzędu, których
  karta w ogóle nie otworzyła, program nie próbuje jej już do końca pracy.
  Test: celowo zepsuty „dekoder sprzętowy” (`video_player`), z kartą i bez
  niej, także pod AddressSanitizer.
- Test `video_player` daje zamkniętym potokom do 2 s na zwolnienie. Robią to
  wątki GStreamera kilka milisekund po zatrzymaniu, więc test, który pytał od
  razu, czasem zgłaszał błąd także przy zwykłych filmach.
- `docs/NVIDIA.md`: co karta NVIDIA robi w programie, co sprawdzono i dlaczego
  coś wybrano albo odrzucono.

Sprawdzone:

- Cały projekt skompilowany od zera przez GCC 12, 13, 15 i 16 oraz Clang
  18 i 21; na pięciu z nich 42 testy bez okna (cztery pominięte, bo te
  kompilacje były bez dekodera NVIDIA). GCC 16 także przy `-O2`.
- Wersje funkcji, których używa program, porównane z listami bibliotek: GTK
  4.12, Qt 6.4, GStreamer 1.20 i glibc 2.38 wystarczają, a nowsze funkcje są
  osłonięte warunkiem wersji.
- Poza jedną funkcją, włączaną po sprawdzeniu procesora, program nie zawiera
  instrukcji AVX, więc działa na każdym 64-bitowym procesorze AMD i Intel.
- Testy rysowania na sterowniku Mesa bez karty (`llvmpipe`).
- Kopia z `publication/` znowu się kompiluje; jej lista plików nie miała druku
  i odtwarzacza. Pilnuje tego test.

Nie sprawdzono: kompilacji na Fedorze, Debianie, Arch, RHEL, FreeBSD ani
OpenBSD, GCC 11 i 14, a także prawdziwej karty AMD i Intel.

## 0.25.0 — duplikaty na serwerze i eksport listy

- „Znajdź duplikaty” działa w folderze na serwerze SSH. W 0.24.0 wynik bywał
  tam fałszywy: serwer pokazuje dowiązanie jak zwykły plik, więc ten sam plik
  liczył się kilka razy, a dowiązanie do folderu wyżej tworzyło pętlę bez
  końca. Teraz dowiązania są rozpoznawane i pomijane, a okno podaje ich
  liczbę. Twardych dowiązań przez SFTP nie da się rozpoznać i okno to mówi.
- Gdy połączenie zerwie się w trakcie, zamiast niepełnej listy jest komunikat.
- Czytanych jest kilka plików naraz i z wyprzedzeniem. Pomiar na udawanym
  łączu 200 Mb/s z opóźnieniem 30 ms, 1200 plików w 60 folderach: 20 sekund,
  a poprzednia wersja nie skończyła w 50.
- Na serwerze program niczego nie usuwa i nie pokazuje tam kosza. Kosz działa
  jak dotąd na dyskach, nośnikach USB i w folderach sieciowych, które
  użytkownik sam zamontował.
- „Eksportuj listę” zapisuje wszystkie grupy z sumami w jednym pliku i nigdy
  nie nadpisuje innego. Lista z serwera jest zarazem skryptem POSIX sh, który
  właściciel uruchamia sam: najpierw próba, potem usuwanie. Każdy plik jest
  przed usunięciem porównywany na serwerze z kopią, która zostaje. Okno
  i początek pliku podają gotowe polecenia dla wszystkich obsługiwanych
  systemów.
- „Anuluj” kończy wyszukiwanie od razu, także gdy dysk lub serwer milczy.
- Szukanie zgubionego zdjęcia z ulubionych na serwerze też pomija dowiązania.
  Szukanie duplikatów od folderu na dysku nie wchodzi do podłączonych serwerów.
- Okno łączenia z serwerem: wiersze listy są tej samej szerokości co pola.
- `docs/INSTALACJA.md`: jak ustawić na serwerze konto tylko do odczytu.
- Testy: `sftp_mount` (dowiązania, pętla, zerwane połączenie, lista uruchamiana
  w sh, dash, bash i busybox) i `gtk_ui` (okno duplikatów na serwerze).
  Nie sprawdzono na FreeBSD, OpenBSD ani na zdalnym serwerze.

## 0.24.0 — zdjęcia i filmy z serwera SSH (SFTP)

- Przycisk „Serwer SSH” nad listą plików albo `Ctrl+Alt+U` łączy z serwerem
  i pokazuje jego folder jak każdy inny: lista, miniatury, zdjęcia, RAW
  i filmy. Adres to `użytkownik@serwer`, opcjonalnie port i folder. Udane
  połączenia trafiają na listę serwerów, bez haseł.
- Program używa kluczy i ustawień z `~/.ssh`. Gdy serwer lub klucz wymaga
  hasła, pyta o nie w oknie i nigdzie go nie zapisuje. Klucz nowego serwera
  trzeba potwierdzić, a zmieniony klucz przerywa łączenie.
- Serwer jest tylko do odczytu. Kopiowanie z niego na własny dysk działa,
  usuwanie i zapis na serwerze są zablokowane.
- Połączenie robi `sshfs`, bo biblioteki do RAW i filmów czytają tylko zwykłe
  pliki. Pakiety są opcjonalne: `./run.sh install` w terminalu proponuje je
  raz, odmowę zapamiętuje, a nieudana instalacja tych pakietów niczego nie
  przerywa. Bez nich przycisk się nie pokazuje. Na FreeBSD root musi raz
  zezwolić na montowanie, a na OpenBSD okno pokazuje gotowe polecenie `doas`.

Odporność na serwer, który zamilkł:

- Okno nigdy nie czeka na serwer. Program co 10 sekund sprawdza, czy serwer
  odpowiada, i mówi o tym na pasku stanu. Najpóźniej po minucie ciszy kończy
  połączenie, a to zwalnia od razu wszystkie czekające odczyty. Potem łączy
  się sam do czterech razy, ale tylko gdy logowanie nie wymagało hasła.
- „Przerwij łączenie” i „Rozłącz” działają od razu, także przy zaciętym
  serwerze. Zamknięcie programu najpierw kończy połączenia, więc na nie nie
  czeka.
- Gdy lista plików wczytuje się dłużej niż 0,8 sekundy, w jej miejscu jest
  napis i przycisk „Przerwij” (także Esc), a po przerwaniu „Spróbuj ponownie”.
  Dotyczy to każdego folderu, nie tylko serwera.
- Serwery mają osobne wątki, więc zacięty serwer nie zajmuje wątków dysków.
  Długa lista jest sortowana poza wątkiem okna.
- Duże zdjęcia z folderów sieciowych (SFTP, NFS, SMB) są w Linuksie
  zamawiane z wyprzedzeniem. Pomiar na udawanym łączu 200 Mb/s z opóźnieniem
  30 ms: plik 20 MB czyta się 0,96 s zamiast 2,98 s.
- Testy: `sftp` (adresy, lista serwerów, komunikaty), `sftp_mount` (prawdziwy
  `sshfs` i `sftp-server` bez sieci: hasła, cisza serwera, wznowienie,
  sprzątanie; nie blokuje instalacji), `stall` (przerwana lista, osobne wątki)
  i `gtk_ui` (okno łączenia i zacięty serwer; najdłuższa przerwa okna 18 ms).
  Nie sprawdzono na FreeBSD, OpenBSD ani na zdalnym serwerze.

## 0.23.2 — zacięty dysk nie wstrzymuje innych folderów

- Gdy dysk przestał odpowiadać w trakcie wczytywania listy plików, inny folder
  nie pokazywał zawartości, dopóki tamten odczyt się nie skończył. Tak samo
  czekały strzałki ←/→ i podpis z wolnym miejscem. Teraz nowy folder dostaje
  własny wątek i otwiera się od razu.
- O ten sam zacięty folder program nie pyta drugi raz, tylko czeka na pierwszą
  odpowiedź. Folderów czekających naraz może być najwyżej pięć, osobno dla
  listy, strzałek i wolnego miejsca; przy większej liczbie następne czekają.
- Wspólny kod dla wszystkich trzech: `src/folder_job.h`. Testy: `stall`
  (kolejność odpowiedzi, limit wątków, powrót dysku) i `gtk_ui` (prawdziwe
  okno, w którym otwarcie jednego folderu czeka do końca próby).

## 0.23.1 — odporność na dysk, który nie odpowiada

Dwanaście poprawek po przeglądzie całego kodu. Nowych funkcji nie ma.

Dysk, który przestał odpowiadać (na przykład odłączany nośnik USB):

- Miniatura, która raz się nie wczytała, wraca bez ponownego uruchamiania
  programu: po zmianie folderu od razu, a bez niej po minucie. Kolejne próby
  są coraz rzadsze (2, 4… minuty, najwyżej godzina), żeby uszkodzony plik nie
  budził dysku bez końca.
- Zacięty dysk nie wstrzymuje miniatur z innych dysków. Anulowane zadanie,
  które po 2 sekundach nadal czeka na dysk, oddaje swoje miejsce następnym.
  Takich dodatkowych wątków jest najwyżej 4 dla zdjęć i 4 dla filmów. Zmiana
  folderu przerywa wczytywanie poprzedniego, a anulowany odczyt nie zaczyna
  już czytać nagłówków pliku.
- Porównanie, zakładki, ulubione, eksport, wydruk, kopiowanie i przeciąganie
  pytają o plik najwyżej 150 ms zamiast czekać, aż dysk odpowie. Bez
  odpowiedzi praca idzie dalej, a błąd zgłasza dopiero odczyt. Zakaz
  nadpisywania plików jest nadal sprawdzany przy samym zapisie.
- Zamknięcie okna druku i okna duplikatów nie czeka na dysk: resztę pracy
  kończy tło.
- Okno wyboru zdjęcia bierze rozmiar i datę z listy, zamiast pytać dysk przy
  każdym zaznaczeniu.
- Po zamontowaniu nośnika USB miejsce podaje `lsblk`. Wcześniej program pytał
  z wątku okna wszystkie dyski po kolei.

Obrócone kopie:

- TIFF, który ma i pole orientacji, i opis XMP: zmieniają się oba. Wcześniej
  XMP zostawał ze starą orientacją.
- PNG i TIFF z obróconego JPEG-a nie zawierają już małego, nieobróconego
  podglądu z aparatu.

Drobiazgi:

- Karta graficzna, która zwalnia pamięć, nie jest już uznawana za
  nieuruchomioną, więc zdjęcie nie trafia wtedy do procesora.
- Nieudane otwarcie pliku nie zostawia w pamięci poprzedniego zdjęcia pod
  nową nazwą.
- Usuwanie tysięcy zdjęć naraz nie przeszukuje listy od nowa dla każdego.

Testy: zacięty dysk udaje odczyt, który czeka do końca testu
(`tests/stall_fixture.h`); używają go `thumbnails` i `gtk_ui`. Nowe
przypadki są też w `raster_source`, `stall`, `photo_turn` i `nvjpeg_wrapper`.
Bez osobnego testu zostały: limit 150 ms w poszczególnych oknach, wybór
zdjęcia bez pytania dysku, zamykanie duplikatów w trakcie sprawdzania plików
i czas usuwania tysięcy zdjęć. Prawdziwego zaciętego dysku nie było.

## 0.23.0 — obracanie zdjęć, naprawione zdjęcia RAW

- Obracanie o 90° w prawo i w lewo: klawisze `R` i `Shift+R`, dwa przyciski na
  pasku i menu pod prawym przyciskiem myszy. Obraca się tylko podgląd, do
  otwarcia innego zdjęcia; plik zostaje bez zmian. W porównaniu obraca się
  zdjęcie z fokusem. Obrót nie wczytuje zdjęcia od nowa: karta rysuje te same
  kafelki w innym ułożeniu.
- Schowek i wydruk dostają zdjęcie tak, jak je widać.
- Eksport (`Ctrl+E`) zapisuje obróconą kopię bez utraty jakości. JPEG i TIFF
  zachowują te same dane obrazu, zmienia się tylko orientacja zapisana w pliku
  (nieliczne programy jej nie odczytują). PNG, WebP, HEIC i AVIF są zapisywane
  jako obrócony PNG albo TIFF, RAW jako wywołany 16-bitowy TIFF albo PNG.
  Kopia powstaje w pliku tymczasowym, jest sprawdzana i nigdy nie nadpisuje
  istniejącego pliku.
- Naprawione wyłączanie się programu przy otwarciu zdjęcia RAW. Błąd był
  w wersjach od 0.20.0 do 0.22.1: przygotowanie szybkiego podglądu TIFF
  sięgało po nagłówek, którego zdjęcie RAW nie ma. Żaden test nie otwierał
  RAW-u, dlatego nikt tego nie zauważył. Teraz `formats` i `photo_turn`
  otwierają mały plik DNG tworzony w teście.
- Podpisy na pasku skracają się, gdy brakuje miejsca, więc mimo dwóch nowych
  przycisków okno można zwęzić do 1089 pikseli.

## 0.22.1 — nowe okno wyboru nośnika USB

- Wybór nośnika to teraz lista kart: ikona pendrive'a albo dysku, nazwa,
  a pod nią rozmiar, system plików, urządzenie i model. Osobno widać, czy
  nośnik jest już zamontowany. Pokazywane jest tylko to, co podaje system;
  nośnik bez etykiety występuje pod nazwą modelu.
- Wybiera kliknięcie albo strzałki, otwiera dwuklik, Enter lub „Otwórz”.
- Tak samo wygląda wybór jednej z kilku kopii ulubionego zdjęcia.
- Naprawione ucięte listy: okna pytań miały zadaną zbyt małą wysokość, więc
  lista z przewijaniem kurczyła się do wąskiego paska. Dotyczyło to wyboru
  nośnika i kopii oraz pytań z ponad 10 wierszami plików (kosz, nadpisanie).
  Okno ma teraz wysokość swojej zawartości.

## 0.22.0 — dokładne dane o duplikatach

- Nad listą duplikatów: ile ich jest, ile zajmują i w ilu grupach, a niżej
  osobno zdjęcia i filmy. Liczby są liczone z grup na liście, w podpowiedzi
  także co do bajta. Duplikat to kopia ponad tę jedną, która zostaje.
- O tym, czy to zdjęcie, czy film, decyduje zawartość, a nie nazwa pliku.
- Każda kopia ma zapamiętany stan z chwili odczytu (rozmiar i czasy zmian
  pliku). Przed pytaniem o kosz program sprawdza zaznaczone grupy na dysku.
  Gdy coś się zmieniło, nie pyta, tylko poprawia listę i liczby.
- Pytanie podaje zdjęcia, filmy i razem, a pod spodem pliki „do kosza” i te,
  które zostają. Po „tak” przenoszone jest dokładnie to, co było w pytaniu.
  Plik zmieniony w trakcie pytania zostaje na miejscu.
- Miejsca pominięte i pliki zmienione po wyszukiwaniu są stale widoczne przy
  liczbach. Nieaktualna lista nie ogłasza już porządku.
- Kopia, której nie da się odczytać w trakcie przenoszenia, nie przerywa już
  pracy bez podania, ile plików trafiło do kosza.
- Nowy test `duplicates`: ponad 3000 prawdziwych JPG i MP4, wyniki porównane
  z osobnym liczeniem SHA-256, zmiany plików między wyszukiwaniem i koszem.
  Po wszystkim każde zdjęcie i każdy film jest na dysku dokładnie raz.


## 0.21.0 — duplikaty od nowa

- Zgłoszenie: wyszukiwanie duplikatów źle działa i błędnie pokazuje,
  wybieranie jest słabe, brakuje dobrej animacji.
- Przyczyny błędnych wyników, odtworzone na katalogu próbnym:
  - Warunkiem była **identyczna nazwa**, więc kopie takie jak „IMG_1 (1).jpg”
    albo „kopia-IMG_1.jpg” (tak nazywa je sam ky-prism) nie były znajdowane.
  - Lista obejmowała wszystkie pliki: teksty, puste, ukryte i systemowe.
  - Druga nazwa tego samego pliku (dowiązanie twarde) uchodziła za kopię,
    chociaż jej usunięcie nie zwalnia miejsca.
  - Jeden katalog bez dostępu przerywał całe wyszukiwanie.
- Teraz duplikat to zdjęcie lub film o tej samej zawartości, pod dowolną
  nazwą (`FileOps::findDuplicates`): najpierw rozmiar, potem 16 KiB z początku
  i z końca, na końcu cały plik. Pomijane są katalogi ukryte, kosze (także
  `$RECYCLE.BIN` z dysków Windows) i miniatury `@eaDir`. Miejsca bez dostępu
  są pomijane i liczone w oknie. 40 000 plików z 10 000 grup: 2,5 s i 52 MiB RAM.
- Kosz (`FileOps::trashCopies`) przyjmuje wiele plików naraz. Każdy jest przed
  przeniesieniem porównywany bajt po bajcie z kopią, której **nie** zaznaczono,
  więc dwie zaznaczone kopie nie mogą poświadczyć siebie nawzajem i jedna
  zawsze zostaje.
- Nowe okno (`src/gtk/duplicates.cpp`): miniatura i liczba kopii każdej grupy,
  pod nią miejsca kopii. Kliknięcie w wiersz, spacja lub Enter zaznacza,
  „Zaznacz zbędne” (Ctrl+A) zostawia w każdej grupie najpewniejszy
  oryginał (nazwa bez „(1)” i „kopia”, potem najstarszy), a przycisk katalogu
  zaznacza wszystkie kopie z jednego katalogu. Jedno potwierdzenie na całość,
  domyślnie Anuluj.
- Góra okna: jedno pole z katalogiem (kliknięcie go zmienia) i obok „Szukaj”.
  Zaznaczanie jest w pasku nad listą. Wyróżniony jest zawsze jeden przycisk:
  najpierw „Szukaj”, a po zaznaczeniu kopii „Do kosza”.
- Animacje: praca wyszukiwania, płynny pasek postępu, wjazd wyników, zwijanie
  przeniesionych wierszy i odmowa zaznaczenia ostatniej kopii. Szanują
  systemowe wyłączenie animacji, a w spoczynku nic nie odświeża okna.
- Przeniesione zdjęcia znikają też z podglądu, kart i biblioteki, tak jak po
  klawiszu Delete.


## 0.20.0 — szybkie duże zdjęcia i koniec znikania programu w dużych folderach

- Zgłoszenie: program zaciął się i wyłączył podczas przeglądania dużego
  folderu zdjęć i filmów. Dziennik systemu miał z tej chwili jeden wpis:
  `libheif/bitstream.cc:171: BitstreamRange … 'success'`, czyli `abort()`.
- Przyczyna: przewinięcie i zmiana zdjęcia anulują dekodowanie. Nasze źródło
  plików (`RasterSource`) odmawiało wtedy także przesunięcia pozycji (`seek`).
  libheif zakłada (`assert`), że przesunięcie wewnątrz pliku zawsze się udaje,
  i kończył cały program. Błąd odczytu (`read`) obsługuje tylko w części miejsc.
- Odtworzenie bez okna: anulowanie przy kolejnych odczytach i przesunięciach
  pliku AVIF 3000×2000. Przed poprawką 23 z 372 miejsc przy otwieraniu zdjęcia
  i 23 z 399 sprawdzonych przy miniaturze kończyły program.
- Poprawka 1 (`fc52c5e`): anulowane źródło nadal przesuwa pozycję, a zatrzymuje
  się na najbliższym odczycie. Okazała się niepełna.
- Poprawka 2: libheif zakłada też udany odczyt typu bloku `uuid` i danych
  z bloku `idat` (tak zapisują zdjęcia iPhone'y). Anulowanie, odłączony dysk
  albo ucięty plik nadal mogły więc zakończyć program. Plik HEIC/HEIF/AVIF
  (`ftyp`) jest teraz najpierw czytany w całości do pamięci, kawałkami po
  1 MiB, z możliwością anulowania i limitem 512 MiB. Błąd odczytu jest wtedy
  zwykłym komunikatem, a libheif dostaje dane, które nie mogą zniknąć.
- 1 600 celowo uszkodzonych plików AVIF (ucięte albo ze zmienionym nagłówkiem):
  żaden nie kończy programu.
- Testy: `formats` bierze AVIF (oraz HEIC, gdy jest koder HEVC) z blokiem
  `uuid` i przy każdym odczycie i przesunięciu po kolei anuluje pracę albo
  ucina plik, jak przy odłączeniu dysku. `raster_source` sprawdza samo źródło.
  Bez poprawki 1 `formats` kończył się komunikatem ze zgłoszenia, bez
  poprawki 2 komunikatem `box.cc:279 … BoxHeader::parse_header`.
- RAW: bufory LibRaw (do 2 GiB) są zwalniane zaraz po skopiowaniu pikseli,
  a nie dopiero po przygotowaniu podglądu.
- Pamięć (`allocator.h`, tylko glibc): dekodery oddają bufory po kilka MiB
  z około 30 wątków, a glibc zatrzymywał je w procesie. W teście bez okna
  (zdjęcia 12 i 48 Mpx, szybkie przewijanie, 22 s) wolnej, lecz niezwróconej
  pamięci było 1,7 GiB, z 4 arenami i progiem `mmap` 1 MiB jest 0,1 GiB, przy
  tej samej liczbie wykonanych zadań. Szczyt pamięci spadł z 5,0 do 3,7 GiB.

### Wolny albo zawieszony dysk nie zatrzymuje okna

- Praca w tle (miniatury, `ffprobe`, listowanie folderu) szła już poza głównym
  wątkiem. Okno mogło jednak zamrzeć, gdy główny wątek sam pytał dysk:
  - każda strzałka i kliknięcie robiły `stat()`. Teraz pyta `PathProbe`
    (osobny wątek, czekanie najwyżej 150 ms, a gdy cztery pytania wiszą, wcale),
    a otwarcie pliku z pokazanego już folderu nie pyta o folder;
  - otwieranie, pauza i przewijanie filmu wchodziły w GStreamera na głównym
    wątku. Robi to teraz osobny wątek, zawsze tylko ostatnie życzenie: 401
    żądań suwaka zajmuje 41 µs i daje jedno przewinięcie;
  - zamykane okno wyboru zdjęcia czekało na swoje miniatury. Teraz czeka
    ukryte, a program działa dalej.
- Zamknięcie programu ma limit 8 s (60 s, gdy trwa kopiowanie, eksport, kosz
  albo druk). Wcześniej wątek uwięziony w odczycie trzymał niewidoczny proces
  bez końca. Folder roboczy sesji jest wtedy usuwany.

### Pamięć RAM i pamięć karty

- Co 2 s program sprawdza wolną pamięć całego komputera (Linux,
  `MemAvailable`). Gdy zostaje mniej niż dziesiąta część (od 512 MiB do 2 GiB),
  zwalnia wcześniejsze podglądy i miniatury spoza ekranu, oddaje pamięć
  systemowi, nie wczytuje sąsiadów na zapas i dekoduje jedną miniaturę naraz.
  To, co widać, zostaje. Po powrocie pamięci wszystko działa jak zwykle.
- Karta graficzna bez wolnej pamięci: program zwalnia kafelki spoza ekranu
  i próbuje ponownie. Wcześniej jeden taki błąd wyłączał podgląd zdjęć do
  końca pracy programu; teraz kosztuje najwyżej jedno zdjęcie.
- Tekstury biblioteki mają limit 128 MiB zamiast 2000 sztuk (do 2 GiB).
- Kafelki widoczne na ekranie nigdy nie ustępują miejsca innym, także ponad
  limitem karty. Inaczej wypychałyby się nawzajem i wczytywały bez końca.
- Wycieki: siedem testów silnika i odtwarzacza (bez GPU) pod AddressSanitizer
  i LeakSanitizer, bez listy wyjątków, nie pokazało żadnego. Po minucie
  obciążenia bez okna i zwolnieniu pamięci podręcznych proces wracał do
  36 MiB. Nie obejmuje to okna GTK: tekstury i klatki filmu w oknie sprawdzono
  tylko w kodzie.
- Nie sprawdzono: prawdziwego pliku HEIC (brak kodera HEVC, test użył AVIF)
  ani prawdziwego zawieszonego dysku USB (udawała go kolejka FIFO).
- Testy: nowy `stall` (kolejka FIFO bez drugiego końca udaje zawieszony dysk),
  rozszerzone `thumbnails`, `video_player` i `gtk_ui`.

### Miniatury na dysku zajmują dziesięć razy mniej

- Miniatura na dysku była spakowanym RGBA: średnio 385 KB. W limicie 1 GiB
  mieściło się ich około 2 700, więc duży folder (30 000 plików) był przy
  każdym powrocie czytany od nowa.
- Teraz jest zapisywana jako JPEG (jakość 80, kolor w połowie rozdzielczości).
  Na 240 prawdziwych miniaturach: średnio 30 KB, czyli około 34 000 w 1 GiB,
  PSNR średnio 36 dB, a dla najbardziej zaszumionej 27 dB. WebP był o około
  jedną piątą mniejszy, ale zapis trwał 3–9 razy dłużej, a odczyt 3 razy.
- Odczyt jest też szybszy: 1,0–1,3 ms zamiast około 6 ms. Większość starego
  czasu zajmowała suma SHA-256 liczona z 683 KB pikseli (3,4 ms).
- Zdjęcia z przezroczystością zostają bezstratne, w starym formacie.
- Stare rekordy nadal się czytają i przy pierwszym odczycie są zapisywane
  w małym formacie, więc pełny folder miniatur sam robi miejsce.
- Suma obejmuje teraz nagłówek i dane JPEG i jest sprawdzana, zanim dekoder
  zobaczy pierwszy bajt.
- Porządkowanie: program liczy rozmiar na bieżąco i wypisuje folder dopiero
  po przekroczeniu limitu albo po 2 048 zapisach (lista 31 000 plików trwa
  około 0,11 s, w tle). Usuwa wtedy najstarsze rekordy do 95 % limitu.
  `PRISM_THUMB_DISK_MIB` ustawia inny limit.

### Miniatury bez karty NVIDIA (AMD, Intel) i miniatury RAW, HEIC, PNG

- Miniatura zdjęcia bez wbudowanego profilu kolorów kosztowała około 25 ms
  procesora, z czego dekodowanie tylko 1–8 ms. Program prosił libvips o wynik
  w sRGB, a libvips przeliczał wtedy piksele, które już są w sRGB, przez Lab
  i z powrotem. Teraz prosi o to tylko dla zdjęć z własnym profilem oraz dla
  CMYK, Lab i podobnych.
- Porównanie 29 plików (JPEG, PNG, TIFF, WebP, AVIF; 8 i 16 bitów, z profilem
  i bez, uszkodzony profil, CMYK, szarość, przezroczystość): każda miniatura
  jest identyczna co do piksela. JPEG 2 Mpx: 8 ms zamiast 30 ms.
- Duże zdjęcia bez GPU: procesor pracuje o 15–35 % krócej (12 Mpx: 49 ms
  zamiast 74 ms na miniaturę).

### Miniatury zostają w pamięci RAM, gdy jest jej dużo

- Komputer, który ma więcej niż 16 GB RAM, trzyma miniatury w pamięci, dopóki wolna
  jest ponad jedna piąta RAM. Limit to ćwierć RAM, najwyżej 16 GiB (dotąd
  1/32 RAM, najwyżej 1 GiB). Przy 64 GB to około 20 000 miniatur.
- Gdy wolnej pamięci jest mniej niż jedna piąta, najdawniej używane miniatury
  oddają dokładnie tyle, ile brakuje, i są potem czytane z dysku. Program
  sprawdza to co 2 s. Poniżej jednej dziesiątej działa dotychczasowe,
  mocniejsze zwalnianie pamięci. Miniatura trafia na dysk zawsze, więc
  następne uruchomienie jest tak samo szybkie.
- Strona 80 miniatur: z RAM 0,15 ms (od razu, bez pustych pól), z dysku 33 ms.
- Zwalnianie idzie w osobnym wątku: przy 0,8 GiB okno czeka 0,5 ms, a pamięć
  wraca do systemu (sprawdzone na RSS procesu, 6 000 miniatur, 4 GiB).
- Na systemach bez `/proc/meminfo` (FreeBSD, OpenBSD) i do 16 GB RAM zostaje
  dotychczasowy limit. `PRISM_THUMB_RAM_MIB` (128–16384) ustawia stały.

### RTX: cztery zdjęcia naraz zamiast dwóch

- Karta (RTX 4070) była zajęta w około 40 %: dekodowała najwyżej dwa zdjęcia
  naraz. Teraz do czterech. Miniatury na sekundę (pliki w pamięci systemu,
  4 zadania): 12 Mpx 231 zamiast 130, 24 Mpx 124 zamiast 69, 48 Mpx 61 zamiast
  35. Obciążenie procesora na sztukę bez zmian. Przy wolnym dysku USB dalej
  ogranicza dysk.
- Pamięć karty jest przydzielana według rozmiaru zdjęcia (100 Mpx 4:4:4 bierze
  1,4 GiB, 12 Mpx 0,2 GiB). Ile zdjęć się mieści, tyle idzie naraz. Zdjęcie,
  które czeka dłużej niż 60 ms, robi procesor: razem są szybsi niż osobno.
  Folder próbek Hasselblad (11 zdjęć, 40–100 Mpx): sam procesor 9 zdjęć na
  sekundę, mała karta (budżet 1,7 GiB) około 11, RTX 4070 17. Budżet: połowa wolnej pamięci,
  najwyżej 6 GiB (na małej karcie jak dotąd: dwie trzecie, najwyżej 3 GiB).
  `PRISM_CUDA_MEMORY_MIB` zmniejsza go.
- 15 s po ostatniej miniaturze cała ta pamięć wraca do karty (41 ms). Dotąd
  program trzymał ją do zamknięcia. Wraca też od razu, gdy brakuje RAM albo
  gdy karta nie ma miejsca na oglądane zdjęcie.
- Sprawdzone i odrzucone: sprzętowy dekoder JPEG (nvJPEG 12 i 13 odmawiają go
  na tej karcie) oraz AVX-512 przy zamianie RGB na RGBA (14,7 µs zamiast
  16,3 µs na miniaturę, bez znaczenia).

### Duże TIFF i PNG otwierają się do trzech razy szybciej

- Podgląd powstawał z obrazu, którego kolory przeliczono w pełnej
  rozdzielczości. Teraz obraz jest najpierw zmniejszany (w 16 bitach), a
  kolory są przeliczane na wyniku, jak od dawna w JPEG. Oglądane zdjęcie
  dostaje też wszystkie rdzenie; sąsiad przygotowywany w tle nie.
- TIFF 16-bit 117 Mpx, 667 MiB (próbka Hasselblad H6D-100c, plik w pamięci):
  podgląd po 0,45 s zamiast 1,37 s. TIFF 8-bit 102 Mpx: 0,33 s zamiast 0,76 s,
  PNG 102 Mpx: 1,58 s zamiast 2,00 s.
- Zdjęcia bez profilu: podgląd identyczny co do bitu. 8-bitowe 102 Mpx
  z wbudowanym profilem: najwyżej 0,25 w skali 0–255. Z szerokim profilem (AdobeRGB, P3)
  średnia różnica to 0,05–0,09; większa jest tylko w bardzo nasyconych
  punktach spoza sRGB (na próbce TIFF 0,3 % wartości ponad 2). Powiększenie
  do pełnej ostrości liczy kolory jak dotąd.
- RAW idzie tą samą drogą, ale nie był mierzony (brak zwykłego pliku RAW).
- Plik `.fff` z trybu multi-shot (H6D-100cMS, sześć kanałów) nadal pokazuje
  tylko miniaturę i komunikat: LibRaw go nie obsługuje.

### RTX dekoduje też całe oglądane zdjęcie

- Oglądany JPEG od 20 Mpx dekoduje w całości karta NVIDIA: podgląd i pełna
  ostrość są gotowe razem. Próbki Hasselblad na RTX 4070 (ekran 4K, pliki
  w pamięci systemu, dotąd podgląd + pełna ostrość po powiększeniu):
  - 102 Mpx, 67 MiB: 0,36 s zamiast 0,62 s + 0,80 s,
  - 102 Mpx, 9 MiB (mocno skompresowane): 0,20 s zamiast 0,17 s + 0,30 s;
    to jedyny przypadek, w którym sam podgląd jest wolniejszy,
  - 43 Mpx, 21 MiB: 0,14 s zamiast 0,21 s + 0,25 s.
- Gotowy podgląd (sąsiad wczytany na zapas) pojawia się od razu, jak dotąd.
  Karta zaczyna dopiero wtedy, gdy powiększenie potrzebuje więcej szczegółów:
  48 Mpx 104 ms zamiast 216 ms.
- Procesor robi to po staremu, gdy: nie ma karty NVIDIA, CUDA dopiero się
  uruchamia (pierwsze zdjęcie nie czeka), brakuje RAM albo pamięci karty,
  zdjęcie jest szare, CMYK albo uszkodzone. `PRISM_JPEG_BACKEND=cpu` wyłącza
  kartę.
- Zdjęcie na ekranie ma pierwszeństwo przed miniaturami. Podczas tworzenia
  miniatur 100 Mpx: średnio 0,41 s zamiast 0,61 s, 12 z 12 na karcie.
- Pamięć karty: 102 Mpx bierze około 1,4 GiB i oddaje ją zaraz po dekodowaniu
  (kosztuje to 18 ms przy następnym). Pełny obraz zajmuje 3 bajty na piksel
  w RAM, dopóki jest oglądany.
- Dekoder NVIDII zaokrągla inaczej: na zdjęciach średnio 0,5–0,6 w skali
  0–255. Etapu na procesorze nie da się przerwać, więc przejście dalej w jego
  trakcie czeka średnio 56 ms, najwyżej 169 ms (procesor: 23 i 27 ms).
  Następne zdjęcie i tak jest szybciej niż dotąd.
- Poprawka: JPEG zapisany wprost w RGB (rzadki) miał na karcie złe kolory
  miniatury, bo nvJPEG czyta go jak YCbCr. Program rozpoznaje takie pliki
  regułą z libjpeg i daje je procesorowi.
- Próba obciążeniowa (dwa podglądy, trzy wątki miniatur, losowe anulowanie,
  42 s): 216 zdjęć otwartych, 58 anulowanych, 0 błędów; po każdej z trzech
  części RAM 219–220 MiB, karta 156 MiB.
- AddressSanitizer z włączoną kartą: nic w naszym kodzie. Biblioteka NVIDII
  sama gubi 48 bajtów przy każdym `nvjpegCreate` i `nvjpegDestroy` (sprawdzone
  programem, który woła tylko te dwie funkcje), czyli tyle na jedno duże
  zdjęcie. To 48 KB na tysiąc zdjęć, bez znaczenia.
- Testy: `nvjpeg_gpu` i `nvjpeg_small` porównują z procesorem podgląd i części
  zdjęcia (profil ICC, obrót, progresywny), odmowę przy braku pamięci, ucięty
  plik i anulowanie; `nvjpeg_wrapper` (moduł zastępczy) sprawdza pliki RGB,
  start bez czekania i przejęcie przez procesor.

### Duży JPEG: praca na wszystkich rdzeniach, z kartą i bez niej

- Wiele aparatów (sprawdzono próbki Hasselblad) dzieli JPEG znacznikami
  restartu, zwykle po każdym rzędzie bloków. Program tnie taki plik na kawałki
  i dekoduje je równocześnie. Kolejność: karta NVIDIA, potem wszystkie rdzenie
  procesora, na końcu dotychczasowa droga jednym rdzeniem.
- Karta: szukaniem bitów w JPEG zajmuje się w nvJPEG procesor, dotąd jednym
  wątkiem. Teraz do ośmiu wątków podaje karcie kawałki. Piksele są identyczne
  co do bitu z dotychczasowym wynikiem karty.
- Procesor (AMD, Intel, brak CUDA, CUDA dopiero się uruchamia): libjpeg-turbo na
  wszystkich rdzeniach. Piksele są identyczne co do bitu z libvips.
- Od kliknięcia do podglądu i pełnej ostrości (RTX 4070, 8 rdzeni, pliki
  w pamięci systemu):
  - 102 Mpx, 67 MiB: 0,15 s zamiast 0,36 s; bez karty 0,18 s zamiast 0,64 s
    i jeszcze 0,82 s po powiększeniu do 100 %,
  - 102 Mpx, 9 MiB: 0,12 s zamiast 0,20 s; bez karty 0,11 s,
  - 65 Mpx, 37 MiB: 0,11 s zamiast 0,22 s; bez karty 0,10 s.
- Plik bez znaczników (np. zapisany przez wiele programów graficznych) i plik
  progresywny idą jak dotąd: karta albo jeden rdzeń.
- Stabilność: 309 otwarć zdjęć 65–102 Mpx i TIFF z kartą i 245 bez niej, co
  trzecie anulowane: 0 błędów, RAM po każdej części 216 albo 48 MiB. Dwa
  podglądy i trzy wątki miniatur naraz, 33 s: 0 błędów, RAM 219–220 MiB, karta
  160 MiB. AddressSanitizer i UBSan: nic w naszym kodzie; biblioteka NVIDII gubi
  jak dotąd 48 bajtów na zdjęcie, mimo wielu wątków. ThreadSanitizer (droga
  procesora) zgłasza tylko tablicę nazw w GLib, której blokad nie widzi.
- Test `many_cores`: piksele (4:4:4, 4:2:2, 4:4:0, 4:2:0, nieparzyste wymiary),
  podgląd i części zdjęcia w pięciu wielkościach okna,
  8000 losowo uszkodzonych małych plików, 20 uszkodzonych dużych, anulowanie,
  mało pamięci. `nvjpeg_gpu` porównuje kawałki z całością na karcie.
- Uszkodzony plik: brak znacznika, zła numeracja, ucięcie albo jedno
  ostrzeżenie libjpeg i zdjęcie wraca na dotychczasową drogę, więc wygląda tak
  samo jak wcześniej.
- Starsze GeForce (750, seria 900 i 10): moduł zbudowany z CUDA 12 ma teraz kod
  także dla nich; dotąd wymagał serii 16/20. Ten kod daje na RTX 4070 te same
  piksele, ale na prawdziwej starej karcie nie był uruchamiany. CUDA 13 nie
  obsługuje już tych kart.
- CUDA 13.3 zmierzono obok 12.4: ten sam czas dekodowania.
- Karty Intel i AMD nie dekodują tu JPEG. Nie ma dojrzałej wspólnej biblioteki,
  Vega (osobna karta) nie ma dekodera JPEG, a układy AMD do Navi 1x mają limit
  od 4096 do 8192 pikseli. Rysowanie, powiększanie i filmy idą jak dotąd przez
  kartę.

### TIFF bez kompresji czytany wieloma wątkami

- Podgląd dużego (od 8 Mpx) nieskompresowanego TIFF RGB, 8 albo 16 bitów,
  czytają i zmniejszają wszystkie rdzenie (`src/tiff_rows.cpp`). Inne odmiany
  (kompresja, kafelki, CMYK, przezroczystość, BigTIFF) czyta jak dotąd libvips.
- TIFF 16-bit 117 Mpx, 667 MiB: podgląd po 0,16 s zamiast 0,73 s; mniejszy
  podgląd (okno 1200 px) 0,07 s zamiast 0,47 s.
- Każdy piksel podglądu to średnia dokładnie tego pola, które zajmuje. Przy
  wymiarach niepodzielnych przez stopień zmniejszenia dotychczasowy podgląd
  miał brzegi przesunięte do 1,2 piksela oryginału. Odległość od wzorca (czysty
  Lanczos, skala 0–65535): próbka H6D-100c 61 i 63 (dotąd 63 i 62), obraz
  6001×4003 76 i 124 (dotąd 136 i 292).
- Katalog pliku jest sprawdzany przed czytaniem: każdy pasek musi leżeć
  w pliku. Plik skrócony w trakcie czytania daje zwykły błąd.

### Stare i nowe kompilatory

- Cały program i testy kompilują się bez błędów i ostrzeżeń w GCC 12, 13, 15
  i 16. Clang 18 i 21 kompilują wszystkie pliki bez błędów (na komputerze
  testowym bez konsolidacji: LibRaw z Ubuntu wymaga tam `libomp-dev`). GCC 11
  i 14 nie sprawdzano. Program z GCC 12 przeszedł 39 testów bez okna (dwa
  testy karty pominięte, bo ta kompilacja była bez dekodera NVIDII).
- Clang wskazał kreskę ikony „powiększ” zaokrąglaną do pełnych pikseli.
- Za stary kompilator (poniżej GCC 11 i Clang 16) kończy konfigurację jednym
  zdaniem z podpowiedzią zamiast stron błędów. GCC 11 dostaje
  `_FORTIFY_SOURCE=2`, bo poziom 3 zna dopiero GCC 12.
- Kompilator NVIDII odrzuca nowsze GCC (CUDA 12.4: od 14, CUDA 13.3: od 16),
  a Arch/Omarchy bywa szybszy. Program instalował się wtedy bez dekodera
  NVIDII; teraz szuka obok starszego `g++-15` … `g++-11` tylko dla tego modułu.
  Gdy moduł mimo to się nie skompiluje, `./run.sh install` ponawia bez niego.
- Po zmianie kompilatora (aktualizacja systemu albo `CXX=…`) `run.sh` zaczyna
  katalog `build` od nowa; CMake pamiętał poprzedni.
- Test `video_stress` ustawia pamięć i libvips tak jak program. Bez tego
  libvips trzymał otwarte ostatnio czytane zdjęcia i test zgłaszał to jako
  wyciek. Z ustawieniami programu: 5 otwartych plików w każdym cyklu, a RAM
  50–52 MiB przez 16 cykli.

### Sprawdzenie stabilności tych zmian

- AddressSanitizer, LeakSanitizer i UBSan bez wyjątków: `formats`, `stall`,
  `raster_source`, `video`, `nvjpeg --cpu` i osobny test ze skokami pamięci
  (od pełnej do prawie żadnej co 0,12 s, przewijanie 700 plików): 0 błędów,
  0 wycieków.
- Ten sam test na RTX i bez niego: po zamknięciu pamięci podręcznej proces ma
  217 MiB (z CUDA) albo 51 MiB. 200 cykli oddania i ponownego wzięcia pamięci
  karty: RAM i VRAM bez zmian. Samego modułu CUDA nie da się objąć ASan.
- AMD: karty AMD nie było do dyspozycji. Sprawdzono ścieżkę bez NVIDII na tym
  komputerze (`PRISM_JPEG_BACKEND=cpu`, `PRISM_VIDEO_GPU=0`): testy
  przechodzą. Filmy na AMD dekoduje VA-API: w źródłach GStreamera 1.24 i 1.28
  te dekodery mają wyższy priorytet niż procesor, więc są wybierane same.

## 0.19.2 — migający czas filmów w dużych folderach

- Zgłoszenie (nagranie ekranu): w bibliotece miniatur podpis filmu skakał
  kilkadziesiąt razy na sekundę między „0:06 • 64.9 MiB” a „64.9 MiB”.
  Folder miał 30 011 plików (około 3 000 filmów); zdjęcia nie migały.
- Przyczyna: siatka miała `max-columns` 48. GTK 4.22 (`gtkgridview.c`) trzyma
  wtedy związane `max-columns × 30` wierszy, czyli około 1 500 komórek, także
  gdy widać 5 kolumn. Każda komórka przy każdym sygnale `changed` pytała pamięć
  miniatur (LRU, do 1 GiB, około 1 400 miniatur 512 px). Przy takim zbiorze
  LRU wypychało kolejne wpisy w kółko: wpis wracał z dysku, wypychał następny
  i znów wysyłał `changed`. Komórka przy braku zostawiała obraz, ale czas
  filmu ustawiała na nieznany, stąd miganie. Przy okazji powstawały wciąż
  nowe tekstury i ich przesyłanie do GPU.
- Odtworzenie bez okna (program pytający pamięć jak biblioteka, na tym
  folderze):
  - 224 komórki, budżet 128 MiB: 11 utraconych czasów i 1 216 zadań w 12 s;
  - 224 komórki, 1 GiB: 0 (zbiór mieści się w pamięci);
  - 1 537 komórek (tyle wiąże GTK przy 48 kolumnach), prawdziwy budżet 1 GiB,
    5 minut: pamięć zapełniona po około 52 s (1 048 071 KiB), potem 49 262
    utracone czasy i 192 751 zadań (190 631 odczytów z dysku).
- Poprawka 1 (silnik): `ThumbnailSlot` przechowuje obraz, czas i to, czy
  miniatura jest ostateczna (`request(…, &complete)`). Komórka z ostateczną
  miniaturą przestaje pytać, a brak w pamięci nigdy nie cofa znanego czasu.
  Pętla kończy się przy każdym budżecie.
- Poprawka 2 (GTK): limit kolumn idzie za szerokością panelu (`fitColumns`:
  szerokość / 104 + 2, od 4 do 48, ustawiany po układaniu z `notify::page-size`
  obu widoków, na start 8). Dla 5 kolumn to około 220 komórek zamiast 1 500,
  czyli około 120 MiB tekstur zamiast około 1,15 GiB, i mniej miniatur
  tworzonych na zapas poza ekranem. Projekt przejrzał Fable 5.2.
- Testy:
  - `thumbnails`: 160 zdjęć i 4 filmy przy budżecie 128 MiB; komórki się
    uspokajają, a 40 kolejnych przejść nie uruchamia żadnego zadania. Ze
    starym zachowaniem test kończy się błędem „never settled”;
  - `gtk_ui`: folder z 501 zdjęciami — 2 kolumny, limit 4, 129 związanych
    komórek; po poszerzeniu panelu o 520 px 6 kolumn, limit 9, 289 komórek;
    limit nie zwęża układu (komórka ma co najmniej 104 px). Pierwsza wersja
    testu liczyła o jedną kolumnę za dużo (3 i 7), bo uwzględniała komórki
    bez miejsca w układzie; teraz liczy tylko ułożone.

## 0.19.1 — kompilacja z GCC 16 (Arch/Omarchy)

- Zgłoszenie: na świeżym Omarchy `./run.sh install` przerywał kompilację
  testu `raster_source`: `qendian.h: error: array subscript 1 is outside
  array bounds of 'const char [1]' [-Werror=array-bounds=]`. Test czytał pola
  TIFF przez `qFromLittleEndian(bytes.constData() + n)`. GCC 16 przy `-O2`
  śledzi gałąź `constData()` dla pustej tablicy (1-bajtowy
  `QByteArray::_empty`) i zgłasza odczyt poza nią. To fałszywy alarm: test
  wcześniej sprawdzał nagłówek pliku.
- Odtworzone tutaj z `g++-16` (16.0.1 20260322 z Ubuntu), ale tylko przy
  `-O2`. Przy `-O3` (domyślne `Release`), z GCC 15.2 i z clang 21 błędu tu
  nie ma. Na Omarchy wystąpił przy zwykłych flagach `./run.sh install`, z
  innym Qt (`qendian.h:57`, tu `:56`). Poprawki testu nie sprawdzano więc
  kompilatorem z Arch. Instalację gwarantuje dopiero `PRISM_WERROR=OFF`.
- Poprawka: pola TIFF czyta funkcja `little<T>()`, która sprawdza, czy pole
  mieści się w pliku, i czyta przez nie-stałe `data()`. Test sprawdza też,
  czy cały katalog TIFF mieści się w pliku.
- Zabezpieczenie: `-Werror` zależy teraz od opcji CMake `PRISM_WERROR`
  (domyślnie wyłączona). `./run.sh build` i `test` ją włączają, a
  `./run.sh install` zawsze wyłącza. Nowszy kompilator wypisze ostrzeżenie,
  ale instalacji nie zatrzyma. `PRISM_WERROR=0 ./run.sh test` wyłącza ją
  także przy testach. Z włączoną opcją `-Werror` dostaje te same 27 celów
  co wcześniej. `tests/test_build_flags.py` pilnuje, żeby nikt nie dopisał
  gołego `-Werror` w `CMakeLists.txt`: z celowo dopisanym test nie
  przechodzi. Dowód na zgłoszonym błędzie: stary test skompilowany przez
  `g++-16 -O2` z flagami instalacji daje to samo `array-bounds` jako
  ostrzeżenie, a kompilacja się kończy. Paczka z `publication/prepare.py`
  kopiuje testy z jawnej listy, więc `test_build_flags.py` do niej nie
  trafia (jej `CMakeLists.txt` z szablonu nie ma `-Werror` wcale).
- Sprawdzenie całego projektu: pełna kompilacja `g++-16` przy `-O2` i
  `-O3`. Przed poprawką zawodził tylko ten jeden plik, a inne nie zgłosiły
  żadnego ostrzeżenia. Po poprawce kompilacja `-O2` z `PRISM_WERROR=ON` nie
  ma żadnego ostrzeżenia i 36 testów bez okna przechodzi (`nvjpeg_gpu`
  pominięty, bo nvJPEG był wyłączony). Kompilator z Ubuntu to migawka z
  marca. GCC 16 na Arch może zgłaszać jeszcze coś innego, ale przy
  instalacji będzie to już tylko ostrzeżenie.

## 0.19.0 — autoodtwarzanie filmów

- Prośba: filmy nie mają startować same. Teraz otwarty film czeka na
  pierwszej klatce: potok w stanie PAUSED pokazuje klatkę z prerollu. Film
  rusza Spacją, K, przyciskiem ▶ albo kliknięciem w obraz.
- Pole „Autoodtwarzanie” na pasku odtwarzacza, obok głośnika, domyślnie
  puste. Zaznaczone: następny otwarty film zaczyna się sam; bieżący zostaje,
  jak jest. Zapis w `appearance.json` (klucz `video_autoplay`, domyślnie
  `false`), objęty kopią ustawień w `prismctl.py`. Pole nie bierze
  klawiatury, więc strzałki i Spacja działają jak dotąd.
- Kliknięcie w obraz: osobny `GtkGestureClick` na samym `GtkPicture`, tylko
  lewy przycisk, działa przy puszczeniu. Pasek i komunikat nie leżą wewnątrz
  obrazu, więc kliknięcie w przycisk, suwak czy pole nie przełącza drugi raz.
  Liczy się pierwsze naciśnięcie serii, puszczone bliżej niż
  `gtk-dnd-drag-threshold` od miejsca naciśnięcia (w każdej osi, jak w GTK).
  Przeciągnięcie (także z powrotem), przerwany gest i drugie naciśnięcie
  podwójnego kliknięcia nic nie robią: podwójne kliknięcie przełącza raz.
  Sygnał `stopped` nie jest używany: GTK 4.22.4 wysyła go po
  `gtk-double-click-time` (400 ms) od naciśnięcia także przy wciąż
  wciśniętym przycisku (`_double_click_timeout_cb`), więc pierwsza wersja,
  która na nim polegała, gubiła wolne kliknięcia. Gest jest zdejmowany z
  obrazu przy niszczeniu widoku, bo strona zostaje w oknie.
- Stabilność: kliknięcie woła te same `play()` i `pause()` co Spacja, a
  trzymana Spacja przełącza już kilkadziesiąt razy na sekundę. Nowy test:
  90 przełączeń co 0–60 ms (w trakcie otwierania, w trakcie odtwarzania i na
  końcu, gdzie `play()` przewija na początek) bez błędu; potem pauza trzyma
  klatkę, a odtwarzanie idzie dalej. Przechodzi na ścieżce CUDA i na
  procesorze.
- Testy: `video_player` sprawdza film otwarty bez `play()`: pierwsza klatka
  dopasowana do okna, po powiększeniu okna ta sama klatka w pełnym
  rozmiarze, `play()` go uruchamia. Z celowo dopisanym `play()` ten test nie
  przechodzi. `gtk_settings`: domyślnie wyłączone, zapis, inne klucze
  zostają, dowiązanie odrzucone. `gtk_ui`: film czeka, Spacja i kliknięcie
  przełączają; wolne kliknięcie (z `stopped` w środku) też, a przeciągnięcie
  i drugie naciśnięcie podwójnego nie; zaznaczenie pola zapisuje i nie rusza
  bieżącego filmu, następny startuje sam, akcja `videoAutoplay` zgadza się z
  polem i plikiem. Sygnały gestu test wywołuje sam, więc prawdziwej drogi
  zdarzeń myszy nie sprawdza.

## 0.18.0 — własny odtwarzacz filmów

- Zgłoszenie: przeglądarka zawiesiła się i zamknęła (dwa razy) przy
  przeglądaniu filmów. W chwili zamknięcia proces miał 17 wątków
  `gstglcontext` i 1,6 GB pamięci. Powtórzone poza ky-prism, w 30-liniowym
  programie z samym `GtkVideo`/`GtkMediaFile` (GTK 4.22.4, GStreamer
  1.28.2, RTX 4070):
  - każdy otwarty film zostawiał jeden wątek kontekstu OpenGL;
  - przy zamykaniu co któryś film wątek `GstPlay` padał (SIGSEGV), z NVDEC
    i bez niego.
  Według lektury źródeł (nie sprawdzone na poprawionych bibliotekach)
  wyciek jest naprawiony w GTK 4.24.1, a błąd GstPlay w GStreamerze 1.28.10.
- Zamiast odtwarzacza GTK jest własny (`src/gtk/video_player.cpp`):
  - potok `playbin` z `videoconvert ! videoflip video-direction=auto !
    videoscale ! appsink`;
  - dekoduje NVDEC (rangi jak dotąd, wspólna funkcja dla programu i testu);
  - klatki są kopiowane z bufora GStreamera i trafiają do `GtkPicture` jako
    `GdkMemoryTexture`; na GTK ≥ 4.20 zostają w NV12, a YUV→RGB robi GTK
    na GPU (sama macierz YUV z pliku, wynik jako sRGB, jak `videoconvert`
    i ffmpeg), na starszym GTK BGRx;
  - nie używa GstGL ani GstPlay;
  - zamknięcie nie czeka: potok zatrzymuje osobny wątek, a potok, który nie
    stanie w 5 s, zostaje porzucony i policzony zamiast blokować okno;
    przy wyjściu program czeka na zamykane potoki najwyżej 3 s;
  - pasek pod obrazem: odtwórz/pauza, czas, suwak, wyciszenie (klawisze bez
    zmian).
- Klasyczny `playbin`, nie `playbin3`: w trudnym teście (200 cykli otwórz →
  0–300 ms → zamknij, NVDEC, cztery formaty) `playbin3` zawiesił się
  przy zamykaniu w ok. 3 z 14 serii, test w C++ w 1 z 3 przebiegów.
  Zakleszczenie jest w `decodebin3`: jego reset trzyma blokadę wyboru
  strumieni i czeka na wątek kolejki, który czeka na tę blokadę (stosy z
  gdb, dopasowane do źródeł 1.28.2). `playbin` w 8 seriach po 200 cykli i w
  8 przebiegach testu C++: 0 zawieszeń.
- Test `video_player` (bez okna, także `video_player_cpu` bez NVDEC i
  `video_player_stress`, 200 cykli z prawdziwym, wyciszonym wyjściem
  dźwięku) sprawdza:
  - kolory czterech ćwiartek wobec dekodowania ffmpeg dla H.264 (NV12 i
    BGRx), H.264 obróconego o 90°, HEVC 10-bit i VP9; pierwsza wersja z
    pełnym opisem CICP dawała czerwień 248,36,0 zamiast 253,0,0 i test to
    wyłapał;
  - przewinięcie w pauzie, koniec filmu i ponowne odtworzenie, zepsuty plik;
  - cykle: brak pozostałych potoków, wątków i deskryptorów oraz zero wątków
    `gstglcontext`.
  - film HDR (HLG w MP4, jak z telefonu): tekstura dostaje opis HLG z
    pliku, a GTK sam dopasowuje go do ekranu; czerwień zostaje czerwienią.
    W MKV GStreamer 1.28 gubi po drodze do NVDEC funkcję przejścia HLG
    (dekodery programowe czytają ją ze strumienia), więc taki film jest
    pokazany jak SDR;
  - film, którego obrazu nie ma czym zdekodować: błąd z nazwą kodeka
    („Brak dekodera obrazu: VP9”) zamiast samego dźwięku przy czarnej
    stronie;
  - brak dekodera H.264 w systemie (kodeki są opcjonalne) daje pominięcie
    testu, nie przerwaną instalację; HEVC i VP9 są sprawdzane tylko, gdy
    jest dla nich dekoder.
  Pierwsza klatka przychodzi po ok. 105–210 ms.
- Na kartach NVIDIA zamiana 10-bit na 8-bit, obrót filmów z telefonu i
  ewentualne wyrównanie proporcji pikseli robi CUDA (`cudaupload !
  cudaconvertscale video-direction=auto ! cudadownload` z nvcodec): klatki
  NVDEC nie opuszczają karty, dopóki gotowa klatka 8-bit nie zostanie raz
  skopiowana do pamięci; klatki dekodera programowego są raz wysyłane na
  kartę. Bez CUDA (inne karty, BSD, `PRISM_VIDEO_GPU=0`) działa jak dotąd
  `videoconvert ! videoflip ! videoscale`. Wybór zapada raz, po próbnym
  uruchomieniu elementu CUDA.
  - Koszt poszczególnych kroków, 4K60 HEVC 10-bit, 12 s filmu
    (`gst-launch`, czas procesora): samo dekodowanie NVDEC 0,4 s, kopia
    klatek 10-bit do pamięci 3,4 s, z zamianą `videoconvert` na 8-bit
    9,2 s, z obrotem `videoflip` 14,7 s; zamiana i obrót przez CUDA wraz z
    kopią 8-bit: 2,8 s.
  - Odrzucone: oddanie GTK klatek 10-bit (P010). GTK 4.22 wysyła klatkę 4K
    na kartę w głównym wątku: NV12 9,1 ms, P010 18,4 ms, BGRx 27,6 ms na
    klatkę (pomiar renderera GL bez okna), a przy 60 kl./s na klatkę jest
    16,7 ms.
- Pomiar odtwarzacza (RTX 4070, `PRISM_VIDEO_BENCH=plik
  build/prism-video-player-test`; bez rysowania, więc bez kosztu wysyłki do
  GTK z punktu wyżej), procesor przy pełnych klatkach/s:

  | Film | CUDA | procesor |
  | --- | --- | --- |
  | 1080p30 H.264 | 9% | 9% |
  | 4K60 HEVC 10-bit | 31% | 109% |
  | 4K60 HEVC 10-bit, obrót 90° | 32% | 146% |

  Na procesorze zostają: kopia gotowej klatki i jej wysyłka przez GTK
  (dla 4K ok. 9 ms na klatkę w głównym wątku); to zmniejsza następny punkt.
- Klatki są zmniejszane do rozmiaru obrazu na ekranie, zanim opuszczą
  kartę. W łańcuchu stoi `capsfilter` z zakresami `width=[2,W],
  height=[2,H]` (W × H to rozmiar `GtkPicture` w pikselach urządzenia, ze
  skalą ułamkową). Ustalanie formatu w GStreamerze samo wybiera największy
  rozmiar o proporcjach filmu, uwzględnia obrót (pionowy 4K w polu
  1280×720 daje 405×720) i nigdy nie powiększa: gdy film mieści się w
  oknie, zostaje w swoim rozmiarze.
  - Na drodze CUDA filtr stoi między `cudaconvertscale` a `cudadownload`,
    w pamięci karty (`video/x-raw(memory:CUDAMemory)`). Za `cudadownload`,
    który nie skaluje, klatka jeszcze w starym rozmiarze psuła ponowne
    uzgadnianie formatu (`not-negotiated`) i film się zatrzymywał: w 2 z 2
    przebiegów po 300 zmian co 0–150 ms (skrypt w Pythonie, 4K). W nowym
    miejscu: 0 błędów w ok. 3500 zmianach, także z przewijaniem i pauzą.
    Przy tempie odtwarzacza (zmiana najwyżej co 200 ms) stary układ nie
    zawiódł w 400 zmianach, więc test w C++ tego nie odtwarza.
  - `cudaconvertscale` próbkuje dwuliniowo (jedno pobranie z tekstury na
    piksel, bez mipmap). Przy zmniejszeniu ponad 2× pomija piksele i
    drobny wzór migocze. Pomiar na płytce strefowej 4K (błąd RMS względem
    filtru pudełkowego): 2× 0,5, 3× 17,4, 4× 22,2, 6× 44,5. Dlatego CUDA
    zmniejsza najwyżej 2×: limit nigdy nie schodzi poniżej połowy
    dłuższego boku filmu (niezależnie od obrotu), a resztę skaluje GTK
    przy rysowaniu, z mipmapami. Połowę dłuższego boku podaje zdarzenie
    `caps` na wejściu łańcucha, zanim pierwsza klatka zostanie
    przeskalowana.
  - Bez CUDA zmniejsza `videoscale method=bilinear2` na końcu łańcucha.
    Domyślna metoda (2 próbki) aliasuje gorzej niż CUDA (3× 31,4, 6×
    55,1); `bilinear2` poszerza filtr (3× 11,9, 6× 14,4) za +0,3 s czasu
    procesora na 12 s filmu 4K.
  - Bez CUDA playbin dostaje flagę „native video” i nie dokłada własnych
    `videoconvert ! videoscale`. Jego `videoscale` stał przed naszym
    `videoflip` i ustalał rozmiar, zanim był znany obrót: pionowy film w
    polu 150×777 wychodził 112×150 zamiast 150×200. Usuwanie przeplotu,
    które playbin wtedy pomija, robi `deinterlace` na początku naszego
    łańcucha (film bez przeplotu przechodzi przez niego bez zmian).
  - Widok podaje rozmiar przy otwarciu i co 100 ms; nowy rozmiar wchodzi,
    gdy utrzyma się 200 ms (przeciąganie krawędzi okna nie przestawia
    potoku co krok). Film wstrzymany albo na końcu pokazuje po
    powiększeniu okna tę samą klatkę jeszcze raz, ostro (dokładne
    przewinięcie w miejscu; na końcu potok najpierw staje w pauzie, więc
    nie dochodzi do końca drugi raz).
  - Koszt wysyłki klatki NV12 przez GTK w głównym wątku (renderer GL bez
    okna): 3840×2160 9,6 ms, 2560×1440 4,8 ms, 1920×1080 1,3 ms,
    1280×720 0,8 ms.
  - Odtwarzacz bez rysowania, 4K60 HEVC 10-bit przez CUDA, procesor:
    pełny rozmiar 31%, w polu 2560×1440 19%, 1920×1080 15%, 1280×720 15%
    (klatki 1920×1080: najwyżej 2×). Pionowy w każdym z tych pól
    (1080×1920) 15%, bez zmniejszania 32%.
  - Na procesorze (dekoder programowy, 12 s 4K): zmniejszanie na końcu
    kosztuje ok. +2,5 s czasu procesora (32,6 zamiast 30,0 s), ale
    oszczędza wysyłkę 4K w głównym wątku. Odrzucone: `videoconvertscale`
    (zamiana i skalowanie naraz, 41,6 s) i skalowanie przed zamianą 10-bit
    (44,1 s); oba też nie uzgadniają formatu z filmem obróconym.
- Naprawione usuwanie przeplotu na kartach NVIDIA (błąd od zamiany przez
  CUDA): `deinterlace` nie czyta pamięci karty i klatki NVDEC przechodziły
  z „grzebieniem”. `ffprobe` w badaniu wstępnym odczytuje teraz
  `field_order` (`VideoSource::Info::interlaced`). Dla filmu z przeplotem
  łańcuch CUDA przyjmuje tylko pamięć systemową, więc NVDEC oddaje klatki
  tam, playbin usuwa przeplot, a CUDA dalej zamienia, obraca i zmniejsza.
  Sama bramka formatu nie wystarcza: NVDEC wybiera pamięć karty i nie
  próbuje drugiej możliwości, a za `deinterlace` uzgadnianie się nie
  udaje. Bez `ffprobe` (badanie wstępne się nie odbywa) film z przeplotem
  na karcie NVIDIA zostaje z grzebieniem.
- Test `video_player` wypisuje drogę klatek (np. `nvh265dec →
  video/x-raw(memory:CUDAMemory), P010_10LE`) i sprawdza, że przy CUDA
  klatki NVDEC docierają do zamiany w pamięci karty; VP9 jest dodatkowo
  odtwarzany dekoderem programowym przez CUDA. `video_player_cpu` działa z
  `PRISM_VIDEO_GPU=0` (dekodery programowe i `videoconvert`). Na drodze
  CUDA: 8 serii po 200 cykli bez zawieszenia, pamięć karty procesu testu
  10–210 MiB bez przyrostu.
- Testy zmniejszania (obie drogi): kolory ćwiartek i obrót po
  zmniejszeniu (także pionowy film w polu 150×777, z dekoderem
  programowym przez CUDA); 640×360 w kolejnych polach, w tym nigdy
  większy niż film, a na CUDA najwyżej 2× (pole 160×160 daje 320×180);
  24 szybkie zmiany rozmiaru bez błędu; po pauzie i na końcu klatka
  pokazana ponownie w pełnym rozmiarze, bez dalszego odtwarzania; w
  teście cykli losowe pola przy otwieraniu i w trakcie. Plik z przeplotem
  (720×576, 25i) jest odtwarzany bez grzebienia: wskaźnik 2,2 na obu
  drogach, bez poprawki na CUDA 6,2. Test `video` sprawdza, że `probe`
  rozpoznaje przeplot w MPEG-2. Po zmianie: 8 serii po 200 cykli z
  losowymi polami bez zawieszenia, wątki i deskryptory bez przyrostu;
  pamięć karty procesu testu przez 400 cykli 10–210 MiB, bez przyrostu.
- Zależności: zamiast modułu multimediów GTK potrzebne są pliki nagłówkowe
  GStreamera (`libgstreamer1.0-dev`, `libgstreamer-plugins-base1.0-dev`;
  `gstreamer1-devel`, `gstreamer1-plugins-base-devel`; na Arch i BSD są w
  pakietach). Bez nich ky-prism się buduje, a strona filmu proponuje inny
  program.

## 0.18.0 — podgląd filmów (etap 1)

- Filmy obok zdjęć: MP4, M4V, MOV, MPEG/MPG, MKV, WebM, AVI, WMV i 3GP.
  Jedna lista typów (`src/media_types.h`) zastępuje listy powielone w
  bibliotece i w skanie folderu dla ← / →. Stary interfejs Qt i plik
  `.desktop` zostają przy zdjęciach (instalator ustawia ky-prism jako
  domyślny program dla typów z `.desktop`, więc nie przejmie filmów).
- Miniatury filmów (lista i tryb miniaturek): klatka kluczowa z około 10%
  długości (1–30 s), z obrotem z telefonu i z poprawką proporcji dla pikseli
  niekwadratowych (DVD), ▶ na miniaturze i czas trwania pod nią. Robi je
  `ffprobe`/`ffmpeg` uruchamiany jako osobny proces (`src/video_source.cpp`):
  bez powłoki, z pustym wejściem, w katalogu `/`, bez zmiennych, które każą
  ffmpeg zapisywać pliki lub wczytać obcy kod; ze sprawdzeniem treści pliku
  przed jakimkolwiek parserem (tylko zwykły plik, bez blokowania na FIFO, z
  sygnaturą jednego z obsługiwanych kontenerów, więc lista HLS/DASH lub
  `ffconcat` przemianowana na `.mp4` nie dociera do ffmpeg ani GStreamera),
  z białą listą protokołów (`file`) i kontenerów, z limitem czasu (5 s
  odczyt, 8 s klatka), limitem danych wyjściowych, limitami zasobów procesu
  (CPU 20 s, pamięć 3 GiB, zakaz zapisu plików i zrzutów pamięci, niższy
  priorytet) i we własnej grupie procesów: przerwanie zabija także to, co
  narzędzie samo uruchomiło. Zepsuty lub dziwny plik może najwyżej zostać
  bez miniatury.
- Filmy mają w pamięci podręcznej miniatur własną kolejkę i własny wątek
  (1, a na maszynach z ≥16 wątkami 2), więc zawieszony film nie wstrzymuje
  miniatur zdjęć. Rekord dyskowy filmu („KYTHV001”) niesie czas trwania pod
  tą samą sumą SHA-256 co piksele; istniejące miniatury zdjęć zostają ważne.
- CPU zamiast GPU dla miniatur filmów, na podstawie pomiaru: jedna klatka 4K
  na procesorze (tylko klatki kluczowe, 1 wątek) to 85 ms dla H.264 i 163 ms
  dla HEVC 10-bit, przez CUDA 380–1100 ms (start kontekstu kosztuje więcej
  niż samo dekodowanie). Pamięć procesu ffmpeg przy 4K: 107–246 MB.
- Odtwarzanie: wbudowany odtwarzacz GTK (GtkVideo, GStreamer) na osobnej
  stronie okna, tworzony dopiero przy pierwszym filmie, więc przeglądanie
  samych zdjęć nie uruchamia GStreamera. Plik trafia do odtwarzacza dopiero
  po sprawdzeniu treści i odczycie przez `ffprobe` w osobnym procesie; po
  150 ms zwłoki, żeby szybkie przeglądanie strzałkami nie budowało potoku dla
  każdego pliku. Wyjście ze strony filmu zawsze zamyka potok. Błąd
  odtwarzania pokazuje komunikat i przycisk „Otwórz w innym programie”.
- Dekodery NVIDIA (NVDEC) mają pierwszeństwo dla wszystkich kodeków, które
  obsługują (`GST_PLUGIN_FEATURE_RANK` w programie startowym; własne ustawienie
  użytkownika wygrywa, `PRISM_VIDEO_GPU=0` wyłącza). Sprawdzone bez okna
  (`playbin` z `fakesink`): MPEG-2 i MPEG-4 przechodzą z `avdec_*` na
  `nvmpeg2videodec`/`nvmpeg4videodec`; H.264, HEVC i VP9 już były na NVDEC.
- Na filmie: ← / → przełączają pliki jak na zdjęciu, Spacja/K odtwarza i
  zatrzymuje, Shift+← / → przewija o 5 s, Ctrl+Shift+← / → o 30 s, M wycisza,
  Delete przenosi do kosza (po pytaniu). Kopiowanie obrazu, druk,
  porównanie, zoom i ulubione odmawiają z komunikatem „Ta funkcja działa
  tylko dla zdjęć.”; eksport (kopia pliku), kopiowanie plików i ścieżki,
  duplikaty i kosz działają. Panel EXIF pokazuje obraz, czas, kodek,
  kontener i rozmiar filmu.
- Test `video` (bez okna, ok. 5 s): wszystkie kontenery, film obrócony i
  anamorficzny, nazwy z `-`, `:`, `%d`, `$(…)` i polskimi znakami, pliki,
  które filmami nie są (pusty, tekst, lista HLS, MPD, `ffconcat`, katalog,
  FIFO), ucięty plik, zapis rekordów dyskowych, a także narzędzia
  zawieszone, rozgałęziające się, zalewające danymi, zapisujące pliki i
  przerywane z innego wątku. Sprawdza też, że po wszystkim nie zostaje
  żaden proces potomny ani osierocony, a miniatura zdjęcia przychodzi przy
  zawieszonych filmach. Kontrola odwrotna: bez osobnej grupy procesów, bez
  limitu zapisu i bez poprawki proporcji test pada. Test okna `gtk_ui` ma
  scenariusz filmów (strona filmu, strzałki, Spacja, blokada funkcji zdjęć,
  zamknięcie potoku, przemianowana lista HLS).
- Test stabilności `video_stress` (ok. 75 s, etykieta `stress`: jest w
  `./run.sh test`, nie w każdej instalacji; `PRISM_VIDEO_STRESS=full`: ok.
  13 min). 330 uszkodzonych filmów z 15 klipów (10 kontenerów, H.264, HEVC,
  AV1, VP9, MPEG-1/2/4, H.263, WMV2): ucięte, z podmienionymi bajtami, z
  absurdalnymi rozmiarami pudełek ISO, EBML, AVI, ASF i nagłówków MPEG;
  pliki rzadkie 20 GiB, pętle dowiązań, dowiązanie do `/dev/zero`, FIFO,
  brak uprawnień, plik zmieniany i usuwany w trakcie; 300 filmów i 150
  zdjęć przewijanych jak w bibliotece; trzy pamięci podręczne naraz i 16
  wątków z przerwaniami. Wynik: żadnego zawieszenia, procesu potomnego,
  wycieku deskryptorów ani pamięci (także pod ASan/UBSan/LSan); każdy plik
  kończy się w limicie (najgorszy zmierzony 20,5 s, zwykły zepsuty plik
  0,1–0,25 s), plik rzadki 20 GiB daje miniaturę w 60–90 ms po odczycie
  625 KiB. W pełnym przebiegu (1722 uszkodzone pliki, 2000 filmów i 1000
  zdjęć) miniatury zdjęć obok filmów: p95 197 ms.
- Dwa błędy znalezione tym testem, poprawione z testem przed i po:
  - Kolejka filmów i zdjęć miała wspólny limit 192 oczekujących, więc pełna
    kolejka filmów czekających na zawieszony plik blokowała miniatury
    zdjęć (0 z 12 w 6 s). Teraz każda ma własny limit (12 z 12 w 109 ms).
  - Otwarcie zdjęcia wstrzymuje miniatury i przerywało też działający
    ffmpeg. Zawieszony plik na początku kolejki startował więc od nowa po
    każdym zdjęciu (64 razy przy zdjęciu co 0,5 s), nigdy nie był zapisany
    jako błędny, a filmy za nim nie dostawały miniatur. Teraz zadanie filmu
    trwa do końca (jeden wątek, niski priorytet, własny limit czasu): plik
    startuje raz, film za nim przychodzi po 5,1 s.
- Zepsute filmy są zapamiętywane na dysku (`video-failure/` w pamięci
  miniatur, rekord 84 bajty z sumą SHA-256, ważny 30 dni). Plik, którego
  ffmpeg nie umie odczytać, jest pomijany od razu; plik, który przekroczył
  limit czasu, dopiero po drugiej takiej porażce. Rekord jest związany z
  wersją narzędzi (ścieżka, rozmiar i data ffmpeg/ffprobe oraz pamięci
  podręcznej bibliotek), więc aktualizacja ffmpeg daje plikom nową szansę;
  udana miniatura kasuje rekord, a przerwane zadanie niczego nie zapisuje.
- Jeden limit 8 s na cały plik (ffprobe najwyżej 5 s z tej puli, potem
  klatka i ewentualna druga próba z tego, co zostało) zamiast 5 + 8 + 8 s.
- Przełącznik „Podgląd filmów” w okienku Wygląd (`Ctrl+Alt+O`), domyślnie
  włączony, zapisywany w `appearance.json` (klucz `video_preview`, objęty
  kopią ustawień `prismctl.py`). Wyłączony: biblioteka i strzałki pomijają
  filmy, pokazany film się zamyka, otwarcie filmu odmawia z podpowiedzią, a
  kolejka miniatur filmów jest porzucana; program nie uruchamia wtedy ani
  ffmpeg, ani GStreamera. Test okna przełącza go w obie strony.
- `./run.sh install` instaluje i sprawdza zależności także na RHEL 10
  (oraz AlmaLinux, Rocky, CentOS Stream 10; dotąd RHEL trafiał na listę
  Fedory i `dnf` padał na `vips-devel`). Na RHEL libvips jest tylko w
  Remi-safe, LibRaw w EPEL 10, a EPEL wymaga CRB: skrypt sprawdza te
  repozytoria i bez zgody tylko wypisuje polecenia; `--repozytoria` włącza
  je sam, z kluczami EPEL 10 i Remi 2024 sprawdzanymi po odcisku (jak
  instalator wydania). RPM Fusion (HEIC, H.264/HEVC) nigdy nie jest dodawany.
- Pakiety do filmów (ffmpeg, narzędzia i wtyczki GStreamera, na Ubuntu
  24.04 moduł `libgtk-4-media-gstreamer`) dla Ubuntu 24.04/26.04, Arch i
  Omarchy, RHEL 10, Fedory, FreeBSD 15 i OpenBSD 8.0 instaluje osobny krok,
  który nigdy nie przerywa instalacji. Brane są tylko pakiety, których
  jeszcze nie ma i które system oferuje (Ubuntu 26.04 ma odtwarzacz GTK w
  `libgtk-4-1`, a 24.04 jako osobny pakiet). Sprawdzenie filmów: `ffmpeg` i
  `ffprobe` z dekoderami H.264 i HEVC, moduł GStreamer w GTK (wbudowany od
  GTK 4.19.2 albo jako moduł) i elementy GStreamera dla każdego kontenera i
  kodeka (NVDEC i VA-API się liczą); `python3 -B dependencies.py video`
  pokazuje braki. Gotowa paczka „na konto” też je wypisuje. Uruchomione
  naprawdę tylko na Ubuntu 26.04; pozostałe systemy sprawdzone wykazami
  pakietów i testami z podstawionym `/etc/os-release`.

## 0.17.0 — WebP, HEIC (iPhone), AVIF i pionowe JPEG z iPhone'a

- Czarny ekran przy pionowych JPEG z iPhone'a (np. 48 Mpx z iPhone'a 16 Pro,
  orientacja EXIF 6): podgląd JPEG czyta plik sekwencyjnie i z niewielkim
  pomniejszeniem, a obrót o 90° (także 180° i odbicia) czyta wiersze nie po
  kolei. libvips przerywał wtedy dekodowanie („VipsJpeg: out of order read”),
  podgląd nie powstawał i zostawał czarny ekran. Zależało to od wielkości
  podglądu (okna), więc czasem działało. HEIC szedł inną drogą.
- Poprawka bez straty szybkości: podgląd powstaje w orientacji zapisanej w
  pliku (dekodowanie dalej płynie strumieniem do przekształcenia barw i
  pomniejszenia), a obracany jest dopiero gotowy, pomniejszony obraz w
  pamięci (`turnedPixels`). Zdjęcia bez obrotu idą tą samą drogą co dawniej.
  Pomiar na 48 Mpx z iPhone'a, ten sam obraz z orientacją 1 i 6: podgląd
  4096 — 1,65 s i 1,62 s, 2048 — 152 ms i 167 ms, 1024 — 133 ms i 136 ms.
  (Pierwsza wersja poprawki dekodowała całe zdjęcie do pamięci przed
  obrotem: 1,97 s przy 4096.) Wczesny podgląd z miniatury EXIF jest mały i
  przed obrotem trafia do pamięci (`uprightFromSequential`).
- Test `formats`: JPEG 8000×4200 (orientacja 6) i 4000×2000 (orientacje 3 i 8)
  otwierane z podglądem 4096, 2048 i 1024; obejmuje oba miejsca obrotu (poziom
  piramidy i podgląd zbyt duży na poziom). Przed poprawką „out of order
  read”; bez obrotu w drugim miejscu podgląd 4096 leżał na boku.
- Biblioteka (lista i miniatury), przeglądanie folderu strzałkami i plik
  `.desktop` znają teraz `.webp`, `.heic`, `.heif`, `.hif` i `.avif`
  (wielkość liter bez znaczenia, więc także `IMG_0001.HEIC` z iPhone'a).
  Wcześniej te pliki w ogóle nie pojawiały się w bibliotece, a dekoder
  przepuszczał tylko JPEG, TIFF i PNG.
- Silnik (`Document::open`, `decodeThumbnail`) przyjmuje loadery libvips
  `heifload` (HEIC/HEIF/AVIF, przez libheif) i `webpload`. Lista loaderów
  pozostaje jawna (`supportedLoader` w `raster_source.h`); inne formaty, które
  libvips umie otworzyć, nadal są odrzucane.
- Orientacja: libheif sam obraca piksele (irot/imir), a libvips usuwa wtedy
  pole orientacji, ale blok EXIF w pliku dalej mówi np. „6”. Zapasowy odczyt
  orientacji z surowego EXIF (dla libvips bez libexif) obróciłby takie zdjęcie
  drugi raz — pionowe zdjęcie z iPhone'a leżałoby na boku. Dla HEIF/AVIF ten
  odczyt jest pomijany, w podglądzie i w miniaturze.
- Komunikaty: gdy libvips nie ma libheif albo libwebp (np. inny build na BSD),
  plik `.heic`/`.avif`/`.webp` dostaje komunikat o brakującej bibliotece.
  Gdy libheif nie ma wtyczki dekodera (HEVC: libde265, AV1: dav1d lub aom),
  nagłówek czyta się poprawnie, a błąd wychodzi dopiero przy pikselach;
  podgląd sprawdza to od razu, a podgląd i miniatura podają nazwę wtyczki.
- Zależności: Ubuntu/Debian instaluje bez „Recommends”, a wtyczka HEVC jest
  tam tylko „Suggests”, więc lista pakietów ma `libheif-plugin-libde265`; na
  Arch `libheif` jest dla libvips opcjonalny, więc jest na liście. Pakiety
  instalują się, gdy brakuje czegoś z wymaganych zależności (świeży system);
  istniejąca instalacja ich nie wymusza.
- Domyślne programy: `.desktop` rejestruje też `image/webp`, `image/heic`,
  `image/heif` i `image/avif`, więc `./run.sh install` ustawia ky-prism jako
  domyślną przeglądarkę także dla nich (tak jak dla JPEG).
- Testy: `formats` (C++) zapisuje w czasie testu WebP i AVIF obrócone przez
  EXIF, z przezroczystością i 12-bitowe, sprawdza rozmiar, kolory na górze i
  dole, miniaturę oraz komunikat bez wtyczek (`LIBHEIF_PLUGIN_PATH` na pusty
  katalog w procesie potomnym). HEIC sprawdza się, gdy libheif ma koder HEVC
  (x265); bez niego jest pomijany z informacją. `tests/test_formats.py` pilnuje,
  żeby listy rozszerzeń, typy MIME i pakiety się nie rozjechały.

## 0.16.0 — kopiowanie ścieżki pliku

- „Kopiuj ścieżkę pliku” w menu zdjęcia (prawy przycisk, klawisz Menu,
  Shift+F10) oraz w menu pliku w bibliotece, na liście i w miniaturach.
  Cel: wkleić ścieżkę w terminalu albo w pasku adresu menedżera plików.
- Do schowka trafia wyłącznie tekst (`gdk_clipboard_set_text`): pełna,
  uporządkowana ścieżka bez cudzysłowów i bez znaku nowej linii na końcu.
  Bez pliku i obrazu, więc wklejenie w folderze menedżera plików niczego nie
  kopiuje. W bibliotece liczą się zaznaczone pliki (prawy przycisk na
  niezaznaczonym zaznacza tylko jego). Przy kilku plikach każda ścieżka jest
  w osobnym wierszu, a napis w menu brzmi „Kopiuj ścieżki plików”. Foldery
  się nie liczą.
- Przy porównaniu menu kopiuje ścieżkę zdjęcia, na którym je otwarto (to samo
  aktywne zdjęcie co przy „Kopiuj do schowka”).
- Kopia zdjęcia do schowka, która jeszcze się przygotowuje, zostaje przerwana.
  Nie nadpisze później skopiowanej ścieżki: `clipboardReady` odrzuca też wynik
  gotowy, zanim przyszedł sygnał.
- Nowa ikona `copyPath` (podkładka ze ścieżką). Pasek stanu podaje
  skopiowaną ścieżkę albo liczbę ścieżek (z odmianą).
- Test okna `gtk_ui`: menu zdjęcia (stan, zawartość schowka, tylko tekst),
  „kopiuj zdjęcie”, a zaraz potem „kopiuj ścieżkę” (ścieżka zostaje; bez tej
  ochrony test nie przechodzi), menu miniatur (plik pod wskaźnikiem), lista
  z dwoma plikami i folderem (dwa wiersze, „Skopiowano do schowka 2 ścieżki.”),
  napis w liczbie pojedynczej przy jednym pliku.
- Bez sprawdzenia: prawdziwe wklejenie w terminalu i w Nautilusie. Test czyta
  schowek z powrotem przez GDK we własnym procesie.

## 0.15.1 — strzałki nie chodzą po przyciskach

Objaw: czasem po otwarciu okna strzałki nie przełączały zdjęć, tylko
podświetlały kolejne przyciski na górze. Przyczyna: GTK przypisuje w oknie
strzałkom (także z Ctrl i z bloku numerycznego) przesuwanie fokusu
(`move-focus`). Strzałka, której nie użyła kontrolka z fokusem, przenosiła
fokus na sąsiedni przycisk, a kolejne chodziły już po pasku. Tak działo się na
przycisku powitalnym zaraz po starcie, na przycisku klikniętym myszą (GTK
daje mu fokus), po ↑ / ↓ na zdjęciu (zdjęcie obsługuje tylko ← / →) i po
strzałkach bloku numerycznego.

- Okno przechwytuje swoje `move-focus` dla kierunków strzałek
  (`browseByArrow`). Tab, Shift+Tab i F6 działają bez zmian.
- Ze zdjęciem: ← / → przełączają zdjęcie, każda strzałka oddaje klawiaturę
  zdjęciu. ↑ / ↓ nie zmieniają zdjęcia.
- Bez zdjęcia (strona powitalna) i na przyciskach panelu plików strzałka
  przenosi klawiaturę do listy lub miniatur (`LibraryPane::focusEntries`:
  zaznaczona pozycja, kursor widoku albo pierwsza pozycja). Ta pierwsza
  strzałka nie przesuwa jeszcze kursora.
- W polu ścieżki i w tekście EXIF ↑ / ↓ nic nie robią (wcześniej przenosiły
  fokus).
- Menu podręczne i okienko wyglądu (osobne powierzchnie GTK) oraz okna
  dialogowe zachowują strzałki jak dotąd.
- Test okna `gtk_ui` uruchamia wiązania strzałek i Taba okna tak jak GTK
  (`windowKey`). Sprawdza świeżo otwarte okno (lista i miniatury, z
  zaznaczeniem i bez; potem własna strzałka widoku idzie dalej od tej
  pozycji), ↑ / ↓ i Ctrl+↑ na zdjęciu, strzałki bloku numerycznego, przycisk
  paska, brak fokusu, pole ścieżki, ↑ na przycisku biblioteki, stronę
  powitalną nowej karty, menu zdjęcia otwarte z klawiatury (↓ przechodzi do
  następnej pozycji) oraz Tab i Shift+Tab. Przed poprawką test nie przechodził już na
  ↑ / ↓ na zdjęciu.
- Bez sprawdzenia: prawdziwe naciśnięcia klawiszy. Test wywołuje wiązanie okna
  bezpośrednio. To, że naciśnięcie dochodzi do niego tak samo, wynika ze źródeł
  GTK 4.22.

## 0.15.0 — boczne przyciski myszy i kółko poziome

- Przyciski boczne myszy (wstecz 8, dalej 9) przechodzą po historii katalogów,
  jak strzałki na pasku i Alt+← / Alt+→. Działają w całym oknie (gest
  `GtkGestureClick` w fazie przechwytywania na oknie). Zdjęcie zostaje.
- Kółko poziome na zdjęciu (np. kciukowe w Logitech MX Master, odchylane
  kółko, przesunięcie dwoma palcami w bok na touchpadzie) przesuwa
  powiększone zdjęcie w lewo i w prawo (`PhotoView::scrollSideways`).
  Zatrzymuje się na krawędziach zdjęcia, nie cofa zdjęcia przeciągniętego
  poza nie. Zdjęcie mieszczące się w szerokości okna zostaje na miejscu.
  Krok kółka jak w przewijanych widokach GTK (szerokość widoku do potęgi 2/3),
  touchpad przesuwa 1:1. Przy 1:1 przesunięcie trafia na piksele ekranu, więc
  niewykorzystana reszta kroku przechodzi do następnego zdarzenia (inaczej
  powolny ruch na touchpadzie by ginął). Każde zdarzenie idzie za silniejszą osią, więc ruch
  po skosie na touchpadzie nie przybliża i nie przesuwa naraz. Kółko
  pionowe nadal przybliża i oddala.
- Test okna `gtk_ui`: gesty przycisków 8 i 9 na oknie i ich działanie,
  kontroler przewijania w obu osiach, krok kółka w prawo, krawędzie, zdjęcie
  dopasowane do okna, kółko pionowe nadal przybliża, dziesięć kroków po 0,3 px
  przy 1:1 daje 3 px.
- Bez sprawdzenia: prawdziwa mysz (MX Master) i touchpad. Test wywołuje
  gesty i sygnał przewijania bezpośrednio. Nie sprawdzono też, czy na
  Waylandzie i X11 przyciski boczne dochodzą jako 8 i 9 (tak je opisuje GTK).

## 0.14.1 — strzałki po kliknięciu pliku w bibliotece

Objaw: po przejściu do innego folderu i kliknięciu zdjęcia w lewej liście
← / → nie przełączały zdjęć. Przyczyną nie była zmiana folderu, tylko fokus.
Kliknięcie w bibliotece otwierało zdjęcie, ale klawiatura zostawała w liście.
Strzałki są przypięte do zdjęcia, a lista GTK sama zużywa ← / →
(`gtk_list_base_move_cursor` zawsze zwraca TRUE). W pierwszym folderze działało,
bo zdjęcie otwarte z menedżera plików dostaje fokus. Po kliknięciu w zdjęcie
strzałki wracały, stąd „czasami”.

- Kliknięcie pliku myszą w bibliotece (lista i miniatury) otwiera zdjęcie
  i przenosi na nie fokus. Enter w liście nadal zostawia fokus w liście, więc
  ↑ / ↓ i Enter dalej przeglądają listę z klawiatury.
- ← / → naciśnięte, gdy folder jest jeszcze wczytywany, czeka na listę i wtedy
  przełącza zdjęcie. Wcześniej takie naciśnięcie przepadało.
- To samo po kliknięciu karty: zdjęcie karty otwierało się bez fokusu, a fokus
  zostawał na przycisku karty. Teraz kliknięcie karty (i zamknięcie karty
  krzyżykiem) przenosi fokus na wyświetlone zdjęcie.
- Zdjęcie dodane do folderu po jego wczytaniu (np. kopia lub eksport) nie było
  na liście sąsiadów, więc strzałki na nim nie działały. Teraz pierwsza
  strzałka wczytuje folder ponownie i przełącza zdjęcie.
- Test okna `gtk_ui`: zmiana folderu, kliknięcie pliku przy fokusie w liście,
  ← / →, zdjęcie dodane po wczytaniu folderu, Enter w liście i kliknięcie karty.
- Bez sprawdzenia: prawdziwe kliknięcie myszą i naciśnięcie klawisza (test
  wywołuje obsługę kliknięcia i skrót bezpośrednio), strzałka naciśnięta
  w trakcie wczytywania folderu (brak testu) oraz to, czy test zdjęcia dodanego
  po wczytaniu nie przechodził bez poprawki (uruchomiony tylko z poprawką).

## 0.14.0 — przenoszenie do kosza (Delete)

Drugi wyjątek od zasady „program nie zmienia plików użytkownika”. Delete
przenosi pliki do **kosza systemowego**, zawsze po potwierdzeniu. Nic nie
jest usuwane trwale.

- **Skąd:** Delete na liście lub miniaturach (zaznaczone pliki), prawy
  przycisk na pliku w bibliotece („Przenieś do kosza…”), Delete na zdjęciu
  i pozycja w menu zdjęcia (tylko wyświetlone zdjęcie). Delete jest
  przypięty do widoków, a nie do całego okna, więc w polu ścieżki działa
  jak zwykle.
- **Trzy kroki,** jak przy kopiowaniu na folder:
  1. `FileOps::examineTrash` sprawdza w tle każdy plik (`lstat`) i niczego
     nie zmienia. Do kosza mogą trafić tylko zwykłe pliki z folderu, który
     wolno zmieniać. Dowiązania, foldery, pliki specjalne i pliki, których
     już nie ma, zostają z opisem przyczyny. Program zapisuje tożsamość
     pliku: urządzenie, i-węzeł, rozmiar, `mtime` i `ctime`.
  2. Pytanie wymienia pliki z rozmiarem i datą oraz folder. Domyślny
     przycisk to Anuluj (także Enter i Esc). Przycisk przeniesienia nie ma
     skrótu Alt+litera (jak w potwierdzeniu duplikatów). Potwierdzenie
     przenosi dokładnie pliki z pytania, nawet jeśli zaznaczenie się
     zmieniło.
  3. `FileOps::trashItems` tuż przed przeniesieniem każdego pliku sprawdza
     ponownie jego tożsamość. Plik zmieniony lub podmieniony po pytaniu
     zostaje na miejscu. Przy pierwszym błędzie praca się zatrzymuje.
- **Bezpieczeństwo:** `QFile::moveToTrash` działa według specyfikacji
  freedesktop.org. Najpierw zapisuje plik informacji (`.trashinfo`), potem
  przenosi plik zmianą nazwy (Qt < 6.7) albo dowiązaniem i usunięciem starej
  nazwy (Qt ≥ 6.7) do kosza na tym samym dysku. Nigdy nie kopiuje, więc po
  przerwaniu lub zaniku zasilania plik jest w folderze albo w koszu, nigdy
  w połowie. Na innych dyskach używany jest kosz `.Trash-<uid>` w katalogu
  głównym dysku. Gdy kosza nie da się użyć, plik zostaje, a program podaje
  przyczynę.
- **Usterka Qt ≥ 6.7 wykryta testem:** w folderze bez prawa zapisu Qt
  dowiązuje plik do kosza, nie może usunąć starej nazwy i mimo to zgłasza
  sukces. Program sprawdza, czy plik nadal jest w folderze. Jeśli tak,
  zgłasza błąd i usuwa z kosza tę drugą nazwę tego samego pliku (oraz jej
  `.trashinfo`), a sam plik zostaje nietknięty.
- **Po przeniesieniu:** biblioteka odświeża listę. W miejscu wyświetlonego
  zdjęcia otwiera się następne z folderu (albo poprzednie), nigdy zdjęcie
  z drugiego panelu porównania. Gdy nie ma już żadnego, panel się zamyka
  (bez obu zdjęć pojawia się ekran powitalny). Karty w tle zapominają
  przeniesione zdjęcia. Strzałki pomijają pliki, których już nie ma.
  Komunikat o koszu zostaje na pasku stanu przez kilka sekund, mimo
  komunikatów „Gotowe” nowego zdjęcia.
- Kopiowanie na folder i przenoszenie do kosza nie biegną jednocześnie
  (wspólny wątek, wzajemna blokada). Zamknięcie okna w trakcie pytania
  zamyka je bez przenoszenia.

Testy:

- `file_trash` (bez ekranu, `HOME` i `XDG_DATA_HOME` w katalogu
  tymczasowym) sprawdza:
  - klasyfikację plików, anulowanie i przeniesienie (ten sam i-węzeł
    w `Trash/files`, wpis `.trashinfo`),
  - pliki zmienione, z nowym czasem modyfikacji lub podmienione po pytaniu,
    plik usunięty w międzyczasie,
  - dwa razy tę samą nazwę (kosz niczego nie nadpisuje),
  - folder tylko do odczytu (przed pytaniem i po nim),
  - niedziałający kosz,
  - po każdym kroku, że żaden i-węzeł nie zniknął, czyli nic nie zostało
    usunięte trwale.
- `gtk_ui` sprawdza:
  - Delete na liście, miniaturach i zdjęciu (prawdziwe skróty widoków)
    oraz menu prawego przycisku,
  - puste zaznaczenie i sam folder (bez pytania),
  - treść pytania i Anuluj jako domyślną odpowiedź; Anuluj i Esc niczego
    nie zmieniają,
  - przeniesienie dwóch plików i wyświetlonego zdjęcia oraz to, co okno
    pokazuje potem.

  Prawdziwe przeniesienie robi tylko wtedy, gdy kosz na pewno jest
  w katalogu testu: Qt ≥ 6.7 albo katalog testu na tym samym dysku co
  `HOME`. Kosz użytkownika nigdy nie jest używany.
- Nie sprawdzono prawdziwego kliknięcia prawym przyciskiem myszy
  (test wywołuje gest bezpośrednio). Z kodu GTK 4.22 wynika, że wiersze
  listy obsługują tylko lewy przycisk. Na FreeBSD i OpenBSD tej zmiany
  jeszcze nie uruchamiano.

## 0.13.0 — przeciąganie z lewej listy

Zdjęcia z lewej listy (tryb listy i miniatur) można przeciągać myszą.
Przeciąga się zdjęcie pod kursorem, a jeśli należy do zaznaczenia, całe
zaznaczenie. Foldery nie są przeciągane.

- **Do innych programów:** `GtkDragSource` z `GdkFileList`, który GTK
  udostępnia też jako `text/uri-list`. Dozwolone jest tylko kopiowanie
  (`GDK_ACTION_COPY`), więc żaden program nie przeniesie oryginału.
- **Na zdjęcie w programie:** otwiera je; na panel porównania wstawia je do
  porównania. Upuszczenia z innych programów działają jak dotąd (otwarcie).
- **Na folder na liście** (tylko przeciąganie z tej listy): kopiowanie do
  folderu w trzech krokach.
  1. `FileOps::examineCopy` sprawdza w tle każdą nazwę i niczego nie
     zapisuje. Plik może być nowy, inny o tej nazwie, identyczny co do bajtu
     (porównanie bajt po bajcie), tym samym plikiem (to samo urządzenie
     i i-węzeł) albo zablokowany (dowiązanie, folder lub plik specjalny
     o tej nazwie, źródło niebędące zwykłym plikiem).
  2. Inne pliki o tej nazwie wywołują pytanie: Anuluj, Pomiń istniejące
     (domyślne) albo Nadpisz. Okno pokazuje rozmiar i datę obu wersji.
     Gdy są tylko pliki identyczne, okienko informuje, że ten sam plik już
     jest, bez przycisku „Nadpisz” (Zamknij albo Anuluj / Kopiuj pozostałe).
     Pliki identyczne i zablokowane nigdy nie są zmieniane.
  3. `FileOps::copyItems` kopiuje w tle z postępem na pasku stanu.

**Bezpieczeństwo zapisu (także przy zaniku zasilania).** Każda kopia powstaje
w ukrytym pliku tymczasowym `.prism-copy-XXXXXX` w folderze docelowym.
Program sprawdza, czy źródło nie zmieniło się w trakcie, wywołuje `fsync`,
a dopiero potem publikuje plik:

- nowa nazwa: `renameat2(RENAME_NOREPLACE)` na Linuksie, `link()` na BSD;
  nigdy niczego nie zastępuje,
- nadpisanie: `rename()` w jednym atomowym kroku, wykonywany tylko wtedy, gdy
  plik docelowy ma nadal to samo urządzenie, i-węzeł, rozmiar i czasy co
  w chwili pytania. Zmieniony po pytaniu plik nie jest nadpisywany.

Na koniec program wywołuje `fsync` folderu. Po zaniku zasilania plik docelowy
jest więc w całości stary albo w całości nowy (na zwykłych systemach plików
POSIX: ext4, btrfs, xfs, ZFS, UFS/FFS). FAT i exFAT na pendrive'ach nie
gwarantują atomowego `rename()`. Po przerwaniu w folderze może zostać
ukryty plik `.prism-copy-…`, czyli niedokończona kopia, którą można usunąć.
Oryginały są tylko czytane.

Zmiana dla wszystkich kopii (eksport `Ctrl+E`, kopie na USB, przeciąganie):
kopia dostaje prawa odczytu i zapisu źródła ograniczone przez umask (dotąd
zawsze `0600`) oraz czas modyfikacji źródła. Nadpisany plik zachowuje swoje
dotychczasowe prawa. Na FAT/exFAT te ustawienia są pomijane.

Testy:

- `file_copy` (bez ekranu) sprawdza: klasyfikację, „Pomiń” i „Nadpisz”,
  plik zmieniony po pytaniu, cel podmieniony na dowiązanie, plik, który
  pojawił się w międzyczasie, kopiowanie na samego siebie, anulowanie
  i brak plików tymczasowych. Ścieżkę BSD (`link()`) sprawdzono jednorazowo
  na Linuksie z wyłączonym `renameat2`.
- `gtk_ui` wywołuje prawdziwe procedury przeciągania i upuszczania: zawartość
  przeciągania, cele na liście i miniaturach, porównanie, wszystkie trzy
  odpowiedzi oraz zamknięcie okna w trakcie pytania.

**Sprawdzenie na FreeBSD 15.1 i OpenBSD 8.0** (maszyny wirtualne, X11 na
Xvfb). Repo sklonowane, potem `./run.sh install`: pakiety, kompilacja,
14 testów C++ (w tym `file_copy`) i testy Python przechodzą. Potem test
okna `gtk_ui` i nowy tryb `prism-gtk-test --xdotool-drag`: prawdziwe
zdarzenia myszy (XTest) przez xdotool. Sprawdza on:

- kliknięcie otwiera zdjęcie,
- przeciągnięcie wiersza listy i miniatury na folder kopiuje plik,
- upuszczenie na wiersz zdjęcia niczego nie robi i nie otwiera
  przeciąganego zdjęcia,
- grupa zaznaczona przez Ctrl+klik przeciąga się razem i wywołuje pytanie,
- upuszczenie na zdjęcie je otwiera.

Na obu systemach wszystko przechodzi. Tryb `--xdotool-drag` przesuwa
wskaźnik ekranu, na którym działa, dlatego nie jest w ctest: uruchamia się
go tylko na Xvfb w maszynie testowej. Na Omarchy (Hyprland, Wayland) ruchu
myszą nie symulowano.

Na OpenBSD Qt zgłasza przy końcu wątków libvips ostrzeżenie GLib
`g_main_context_pop_thread_default` (destruktor `QEventDispatcherGlib` dla
obcego wątku). To ostrzeżenie Qt, nieszkodliwe i niezwiązane z kopiowaniem.

**Sortowanie naturalne niezależne od locale.** Na BSD bez ustawionego `LANG`
(locale „C”, `C.UTF-8`) `QCollator` pomija tryb liczbowy, więc lista
pokazywała IMG_10 przed IMG_2. Gdy collator porównuje „2” i „10” błędnie,
biblioteka dopełnia każdy ciąg cyfr zerami do 20 znaków przed kluczem
sortowania. Wykryte testem `gtk_ui` w maszynach BSD, tam też sprawdzone.

## 0.13.0 — ostre piksele przy powiększeniu

Od 1:1 w górę płótno pokazuje każdy piksel zdjęcia jako ostry kwadrat
(`GL_NEAREST` dla kafelków pełnej rozdzielczości). Wcześniej
`GL_LINEAR` wygładzał przejścia między pikselami, więc w dużym
powiększeniu obraz wyglądał na rozmyty, choć wartości pikseli były
nienaruszone. Przy dokładnie 1:1 daje to także gwarancję piksel w piksel
niezależnie od przesunięcia o ułamek piksela.

Wygładzanie zostaje tam, gdzie jest potrzebne: przy oddaleniu (poniżej
100 %) i dla zgrubnych kafelków zastępczych w trakcie wczytywania. Ścieżka
bez OpenGL stosuje tę samą zasadę, gdy podgląd ma pełną rozdzielczość.
Test `gtk_ui`: paski czarno-białe co 1 piksel w powiększeniu 8× nie mogą
dać żadnego odcienia pośredniego. Bez poprawki test się nie udaje.

Dawne wygładzanie jest opcją: w okienku „Wygląd” (`Ctrl+Alt+O`)
przełącznik „Wygładzaj piksele w powiększeniu”, domyślnie wyłączony.
Wybór zapisuje się w `~/.config/ky-prism/appearance.json` (`smooth_zoom`)
obok krycia, a kopie i eksport (`prismctl.py`) go zachowują.

## 0.13.0 — drukowanie i praca w Claude Code z chmury

**Drukowanie** (`Ctrl+P`, ikona na pasku, menu pod prawym przyciskiem)
obejmuje zaznaczone zdjęcia, a bez zaznaczenia wyświetlone zdjęcie.

- **Okno.** Systemowe okno drukowania GTK pokazuje drukarki wykrywane
  przez CUPS i opcje ich sterownika (papier, orientacja, kopie, jakość,
  kolor, dupleks). Do tego dochodzi karta **Zdjęcie**:
  - zdjęć na kartce: 1, 2, 4, 6 lub 9 (jedno zdjęcie powtarza się na kartce),
  - rozmiar: dopasuj, wypełnij z przycięciem, rzeczywisty według DPI
    z pliku, 9×13, 10×15, 13×18, 15×21, 20×30 cm, A5, A4 albo własny w cm,
    z przycięciem do formatu lub bez,
  - skala 10–400 %, margines i odstęp,
  - kolor albo odcienie szarości (liczone przez program, więc niezależne
    od sterownika),
  - jakość obrazu 150/300/600 dpi,
  - nazwa pliku pod zdjęciem, obracanie do orientacji kartki,
  - podgląd pierwszej kartki na żywo.
- **Zapamiętywanie.** Ustawienia trafiają do `~/.config/ky-prism/print.ini`.
- **Dlaczego własne okno.** GTK 4.22 drukuje domyślnie przez portal,
  a portal nie pokazuje dodatkowych kart. Dlatego ky-prism otwiera
  `GtkPrintUnixDialog` i wysyła wydruk przez `GtkPrintJob`. Okna wyboru
  plików nadal używają portalu.
- **Wątek tła.** Strony (PDF/PostScript dla CUPS) powstają w wątku tła:
  dekodowanie tym samym silnikiem co ekran, w potrzebnej rozdzielczości,
  nigdy powyżej oryginału.
- **Testy.** `print_layout` sprawdza geometrię. `decode` sprawdza obraz
  do druku w kolorze i w szarości. `gtk_ui` sprawdza eksport do PDF
  (1 strona, 4 na kartce, 5 zdjęć → 2 strony) oraz okno z kartą
  „Zdjęcie”, a „Drukuj do pliku” przez okno przechodzi całą ścieżkę
  zadania drukowania.

**Claude Code w chmurze:**
- `CLAUDE.md` opisuje zasady pracy, budowanie i konwencje kodu dla każdej
  sesji.
- `docs/CLAUDE-CODE.md` to instrukcja: aplikacja Claude na GitHubie,
  środowisko, telefon.
- `docs/claude-code-cloud-setup.sh` to skrypt pakietów dla środowiska
  w chmurze.

## 0.13.0 — kopie, przenoszenie i instalacja na BSD

`./run.sh backup`, `restore`, `export` i `import` działają jak w kylowy-term:

- `backup --ustawienia` zapisuje do `backups/` ulubione, zakładki, język
  i krycie interfejsu. `backup --program` dodaje źródła, historię git
  (`ky-prism.git.bundle`) i zbudowany program.
- `export --system` robi do `dist/` paczkę na inny komputer lub system,
  kompilowaną na miejscu. `export --konto` dodaje gotowy program dla
  innego konta tego samego systemu.
- W rozpakowanej paczce `./run.sh` pokazuje plan, pyta i dopiero wtedy
  przywraca ustawienia oraz instaluje program. Każda paczka ma `KOPIA.txt`
  i `INSTALACJA.txt`.
- Pliki z ustawieniami mają prawa 600 i nie zawierają zdjęć. Przed
  przywróceniem program zapisuje kopię obecnych ustawień. `restore`
  odrzuca ścieżki z `..`, nieznane pliki, zły format i dowiązania
  symboliczne.

Implementacja: `prismctl.py`. `run.sh` jest teraz w POSIX sh, a skrypty
startowe `ky-prism` i `omarchy-prism` nie wymagają basha.
`dependencies.py` zna FreeBSD (`pkg`) i OpenBSD (`pkg_add`, `doas`).
Bez terminala potwierdza instalację pakietów sam. Opis: `docs/INSTALACJA.md`.

Zmiany w kodzie dla innych systemów:

- Kopiowanie bez nadpisywania używa `renameat2` tylko na Linuksie, a na
  BSD `link()`.
- Starszy interfejs Qt i jego testy budują się domyślnie tylko na Linuksie.
- Cały projekt kompiluje się z `QT_NO_KEYWORDS` (`Q_SIGNALS`, `Q_EMIT`).
  libvips 8.15 z Ubuntu 24.04 dołącza nagłówki GIO z polem `signals`,
  które kolidowało z makrem Qt.
- Makra `GRAPHENE_*_INIT` zastąpiono funkcjami `Gx::rect` i `Gx::point`
  (ostrzeżenie clang o literałach złożonych C99).
- Miniatury: libvips 8.15 (Ubuntu 24.04) zna opcję profilu jako
  `export_profile`, nowsze jako `output_profile`. Program pyta zainstalowaną
  bibliotekę, którą nazwę zna.
- Testy shaderów linkują `OpenGL::OpenGL` (GLVND), a gdy go nie ma —
  `OpenGL::GL` (OpenBSD).
- Testy Python nie zakładają już Linuksa (`/usr/bin/python3`, plan
  pakietów).
- libvips bez lcms2 (pakiet OpenBSD): program sprawdza `vips_icc_present()`.
  Zdjęcia z profilem pokazuje jako sRGB i pisze o tym w panelu, a miniatury
  powstają bez profilu.
- libvips bez libexif (pakiet OpenBSD): orientację odczytuje
  `src/exif_orientation.h`. To parser samego znacznika 0x0112 z surowego
  bloku EXIF, ze sprawdzaniem granic i z testem `exif_orientation`.

Sprawdzenie w maszynach wirtualnych (KVM, oficjalne obrazy). Ta sama paczka
`export --system` na każdym systemie: rozpakowanie, `./run.sh import`,
`./run.sh install` (pakiety z oficjalnych repozytoriów, kompilacja, testy,
instalacja do `~/.local`) i `ky-prism --version`:

| System | GTK / Qt / libvips | CTest | testy Python |
| --- | --- | --- | --- |
| Ubuntu 24.04.5 LTS | 4.14.5 / 6.4.2 / 8.15.1 | 29/29 | 19 OK |
| Arch Linux (Omarchy) | 4.24.1 / 6.12.0 / 8.18.7 | 29/29 | 19 OK |
| FreeBSD 15.1-RELEASE | 4.20.4 / 6.11.2 / 8.18.6 | 12/12 | 19 OK |
| OpenBSD 8.0 | 4.22.5 / 6.11.2 / 8.18.6 | 12/12 | 19 OK |

Ubuntu 26.04 sprawdzono na komputerze deweloperskim. Na BSD nie buduje się
starszy interfejs Qt z jego testami, stąd 12 zamiast 29. Maszyny nie miały
pulpitu, więc nie uruchamiano okna programu ani testu `gtk_ui`.

## 0.13.0 — interfejs GTK 4 i regulowane krycie oprawy

Okno programu jest teraz aplikacją **GTK 4** (Ubuntu 26.04: GTK 4.22; wymagane
GTK ≥ 4.12). Uruchamia się natywnie na Waylandzie (GNOME/Mutter, Hyprland w
Omarchy) oraz na X11. Silnik — dekodowanie libvips/LibRaw, ICC, piramida
kafelków, miniatury, nvJPEG, kopiowanie, duplikaty, ulubione i zakładki — to
ten sam, przetestowany kod; korzysta wyłącznie z niewizualnych modułów Qt
(QtCore/QtGui/QtConcurrent), bez okien Qt. Pliki danych i ich formaty są bez
zmian: `favorites.json`, `bookmarks.json`, `language.json`, cache miniaturek
i `appearance.json` działają dalej.

**Krycie interfejsu.** Przycisk z półwypełnionym kółkiem w nagłówku (albo
`Ctrl+Alt+O`) otwiera suwak 35–100 %. Zmiana działa od razu i jest zapisywana
w `~/.config/ky-prism/appearance.json` (`{"ui_opacity_percent":94}`).
Dotyczy pasków, paneli i okien programu. **Zdjęcie jest zawsze w pełni
kryjące**: płótno fotografii ma alfa 1, a test `gtk_ui` porównuje jego piksele
przy niskim i pełnym kryciu oprawy. Wartość domyślna: 94 % tam, gdzie
kompozytor nie rozmywa tła (GNOME), 69 % — dotychczasowy materiał — w
Hyprland, gdzie rozmycie jest dostępne. `PRISM_UI_OPACITY=0…100` nadal
wymusza wartość dla jednego uruchomienia. Okna dialogowe, menu i podpowiedzi
nie schodzą poniżej 97 % (od poprawki okna duplikatów; wcześniej 90 %), żeby tekst okna pod spodem nie prześwitywał.

**Wygląd.** Pasek narzędzi jest podzielony na grupy (pliki, nawigacja, praca,
zoom, znaczniki, metadane); ikony wektorowe, karty, lista i siatka miniatur,
EXIF oraz dialogi mają wspólny szklany materiał. Kolory: paleta Omarchy
(`colors.toml`, obserwowana zdarzeniowo), a poza Omarchy — jasny/ciemny
schemat i kolor akcentu systemu (GNOME/Yaru), także zmieniane w locie.

**Renderer zdjęć.** `GtkGLArea` z tym samym shaderem i kafelkami RGBA16.
GTK wybiera rodzinę kontekstu dla całego ekranu: desktopowy OpenGL ≥ 3.3 albo
OpenGL ES ≥ 3.0 (domyślne w GTK na Waylandzie). Oba warianty używają tego
samego kodu; w ES tekstury 16-bit wymagają `GL_EXT_texture_norm16`, a bez niego
kafelki są przesyłane jako 8 bit/kanał (głębia samego płótna). Bez działającego
OpenGL program pokazuje podgląd CPU zamiast się nie uruchomić. Stopka nadal
pokazuje rzeczywisty `GL_RENDERER`. Dodano zoom gestem szczypania.

**Launcher.** `PRISM_GPU=auto|nvidia|system` jak dotąd (zmienne PRIME tylko dla
procesu). Nowe: `PRISM_BACKEND=auto|wayland|x11` — `x11` przywraca
wcześniejszą drogę przez XWayland. Program nie wymusza już XWayland.

**Wybór plików.** „Otwórz” / „Załaduj zdjęcie” i wybór drugiego zdjęcia do
porównania to własne okno z miniaturami i podglądem. Wybór katalogu i nazwy
kopii używa systemowego okna (portal XDG), poza procesem programu.

**Poprzednia wersja Qt** pozostaje w źródłach jako `ky-prism-qt`: buduje się
(gdy dostępne są Qt Widgets) razem ze swoimi testami zdarzeń, ale nie jest
instalowana. `-DPRISM_BUILD_QT_LEGACY=OFF` ją pomija.

**Testy.** `./run.sh test` uruchamia testy silnika, testy poprzedniego okna Qt
oraz nowe: `gtk_settings` (zapis krycia) i `gtk_ui` — prawdziwe okno GTK na
ekranie sesji: lista katalogu, otwarcie, zoom 1:1, karty, porównanie,
zakładki, ulubione, język, dialogi, krycie, zamknięcie w trakcie odczytu.
Bez ekranu `gtk_ui` zgłasza pominięcie. `./run.sh gtk-test --screenshots
KATALOG` zapisuje dodatkowo zrzuty PNG do oceny wyglądu. Test okna zależy od
działającego kompozytora (obszar roboczy, kafelkowanie, fokus), dlatego ma
etykietę `display` i **nie blokuje instalacji**: `./run.sh install` oraz
instalator paczki (`--test`) uruchamiają `ctest -LE display`.
Test steruje oknem przez nazwane akcje programu; rzeczywistego wejścia
(klawiatura, mysz, przeciąganie plików, gest szczypania) nie symuluje.

**Zakres weryfikacji.** Zbudowano i przetestowano na Ubuntu 26.04.1
(GNOME 50, Wayland, GTK 4.22.4, RTX 4070). **Na Omarchy/Hyprland tej wersji nie
uruchamiano** — kod ścieżek Hyprland (maksymalizacja przez `hyprctl`, reguła
`prism.lua`, paleta `colors.toml`) jest zachowany, a identyfikator okna
pozostaje `ky-prism`, ale wymaga to potwierdzenia na żywo, w tym pracy PRIME
bez XWayland (`PRISM_BACKEND=x11` jest drogą zapasową).

Zależności budowania: dodatkowo `libgtk-4-dev libepoxy-dev` (Ubuntu) lub
`gtk4 libepoxy` (Arch/Omarchy); `./run.sh dependencies plan` pokazuje polecenie.

---

Poniżej opis wersji 0.12 i wcześniejszych (silnik bez zmian; fragmenty o
oknach Qt dotyczą `ky-prism-qt`).

0.12 dodaje rzeczywisty opcjonalny dekoder nvJPEG/CUDA oraz konwersję RGB→RGBA
z wyborem AVX2 podczas działania. Nowy backend opisano na końcu dokumentu.

© 2026 Krzysztof Kylen Lenartowicz.

C++20 / Qt 6 Widgets / OpenGL 3.3 / libvips / LibRaw / Little CMS.
Jest to nowa aplikacja przygotowana do testu w sesji użytkownika. Testy dekodera
nie zastępują testu rzeczywistego okna, monitora, sterownika RTX i plików RAW aparatu.

## Instalacja i uruchomienie

Z projektu remote-desktop:

```sh
./run.sh photos install
ky-prism /ścieżka/zdjęcie.jpg
```

Program instaluje się na koncie użytkownika, bez autostartu. Brakujące zależności instalator dobiera z repozytoriów dystrybucji; wtedy wymaga sudo i połączenia z repozytoriami. Ustawia ky-prism jako domyślną przeglądarkę obsługiwanych zdjęć.
Wymagane istniejące pakiety: gcc, make, cmake, pkgconf, qt6-base,
libvips, libraw, lcms2, libjpeg-turbo, libtiff, libglvnd i sterownik OpenGL.
`./run.sh photos dependencies check` sprawdza zależności, `plan` pokazuje polecenie, a `install` instaluje brakujące. W nowym systemie zapewnia je pełny eksport
Omarchy z dokładnymi pakietami offline. Zależności wynikają także z pkg-config.

Launcher stosuje PRIME tylko do procesu ky-prism: NVIDIA + GLX na XWayland.
Nie zmienia `~/.config/uwsm/env.d/20-nvidia-render.conf`.
Stopka pokazuje rzeczywisty GL_RENDERER; nazwa NVIDIA/RTX oznacza używany renderer.
Domyślny `PRISM_GPU=auto` wybiera NVIDIA, gdy sterownik jest dostępny i działa XWayland. `PRISM_GPU=system ky-prism zdjęcie.jpg` dziedziczy GPU sesji; `PRISM_GPU=nvidia` wymusza PRIME tylko dla tego procesu.

Kółko/trackpad: zoom pod kursorem. Przeciągnięcie: przesuwanie. `1`: dokładnie
jeden piksel fotografii na fizyczny piksel framebufferu. `F`: dopasowanie.
Strzałki / przyciski ‹ ›: poprzednie/następne zdjęcie w katalogu. F11: fullscreen,
Esc: wyjście z fullscreen. `×` lub Ctrl+W: zamknięcie. EXIF: panel metadanych.
Można przeciągnąć lokalny plik na okno. Lista katalogu ma limit 50 000 wpisów.

## Obraz i kolor

* JPEG/TIFF/PNG: oryginalna orientacja EXIF jest uwzględniana.
* Profile osadzone są przeliczane przez libvips/Little CMS, relative colorimetric.
  Domyślne wyjście to sRGB. Bez profilu wejściowego przyjmowane jest sRGB;
  CMYK bez ICC oraz float/HDR są odrzucane zamiast zgadywania barw.
* Konwersja oraz kafelki i tekstury są 16-bitowe. Okno jest obecnie SDR;
  nie gwarantuje 10-bitowego wyjścia monitora ani HDR.
* `ky-prism --display-profile /ścieżka/monitor.icc zdjęcie.tif` pozwala
  ustawić profil wyświetlacza. Nie ma automatycznej obsługi profili wielu
  monitorów. Nie stosuj ręcznego profilu drugi raz, jeśli kompozytor wykonuje
  już tę samą transformację. Bez kalibracji nie da się obiecać fizycznej wierności.
* Przy 1:1 nie ma wyostrzania, rozmycia ani efektu kolorystycznego. Redukcja
  wykorzystuje Lanczos3, GPU interpolację biliniową przy skalowaniu.
* RAW jest wywoływany przez LibRaw: 16-bit, sRGB, balans aparatu, AHD, bez
  automatycznego rozjaśniania. Nie odtwarza własnego wyglądu JPEG producenta.
  Limit RAW: 160 Mpx, limit pamięci surowego dekodera 2 GiB. Cały proces może
  potrzebować więcej RAM ze względu na wynik i bufory robocze.
* TIFF wielostronicowy: pierwsza strona. Maks. geometria: 2,5 Gpx / 1 mln px
  na wymiar. Rozmiar pliku 2 GB nie jest rozmiarem rozkodowanego obrazu.

## Wydajność i czas życia

GUI nie dekoduje ani nie czyta EXIF. Jedna kolejka robocza wykonuje odczyt,
libvips używa maks. 4 swoich wątków. Skan katalogu działa osobno. Przy zmianie
pliku stare wyniki nie trafiają do nowego zdjęcia; anulowanie jest kooperacyjne
(w dekoderze może zaczekać do kolejnego punktu kontrolnego).

Kafelki 512 px z marginesem eliminującym szwy; wyświetlany jest potrzebny poziom
rozdzielczości. RAM LRU 256 MiB (także ostatnie zdjęcia), VRAM LRU maks. 768 MiB na widok (do 1536 MiB dla dwóch zdjęć),
alokowana stopniowo, zwykle znacznie mniej. Jest to limit tekstur zdjęć, nie
całego zużycia procesu/sterownika. Duże widoki do 8K mogą potrzebować setek MiB.
Wewnętrzny cache operacji vips jest wyłączony, żeby nie przetrzymywał całych RAW.

Dekoder JPEG to libjpeg-turbo przez libvips; CPU dekoduje, GPU renderuje.
Kod nie udaje sprzętowego dekodera CUDA. JPEG/sekwencyjny TIFF mogą wymagać
materializacji na dysku: prywatny katalog sesji w ~/.cache/omarchy-prism,
usuwany przy normalnym zamknięciu. Wymagane wolne miejsce na rozpakowany obraz.
Po awarii procesu katalog sesji może zostać do ręcznego usunięcia. Program
nie ma sieci, telemetrii ani daemonów. Po bezczynności nie animuje obrazu; pojemność dysku odświeża co 30 sekund tylko przy widocznym oknie.
Zamknięcie chowa okno, anuluje pracę i czeka na bezpieczne zwolnienie dekodera.

Paleta pochodzi z ~/.local/state/omarchy/current/theme/colors.toml i jest
obserwowana zdarzeniowo. Fotografia pozostaje na neutralnym, kryjącym tle;
przezroczyste są tylko elementy oprawy. Instalator dodaje osobny prism.lua
z wyjątkiem od globalnej przezroczystości oraz włącza istniejący blur kompozytora.
Nie zwiększa liczby przebiegów blur. Jednorazowa animacja dotyczy oprawy.
Przy XWayland i skalowaniu ułamkowym kompozytor może dodatkowo skalować okno;
dla krytycznego 1:1 sprawdź tryb skalowania XWayland/monitora.

## Backup, eksport, odtworzenie

```sh
./run.sh photos verify
./run.sh photos export /ścieżka/do/paczek
./run.sh photos backup /ścieżka/do/kopii
```

Samodzielna paczka zawiera źródła, CMake, testy, instalator, manifest SHA-256,
ikonę, launcher i pomocniczą binarkę, zależności dla APT/pacman oraz wszystkie trzy pluginy paska. Po sprawdzeniu `.sha256` rozpakuj ją
w wybranym katalogu, wejdź do `ky-prism` i wykonaj `./run.sh install`.
Instalator przebudowuje źródła dla bieżącego systemu; nie zakłada zgodności ABI
starej binarki z przyszłym Qt. Paczka backup zawiera też zainstalowane pliki.
Nie zawiera zdjęć, cache ani zależności systemowych.

Główne `./run.sh backup` / `export` / `finish --validated` uwzględniają
~/.local/share/omarchy-prism, launcher, desktop, ikonę, reguły Hyprlanda i źródła.
Audyt krytycznych plików pilnuje obecności instalacji, jeśli jest zainstalowana.
Po potwierdzeniu działania live wykonaj `./run.sh finish --validated` w
remote-desktop. Nie oznaczaj samej kompilacji jako potwierdzenia live.

Instalator zapisuje poprzednie pliki w ~/.local/state/omarchy-prism/install-backups.
Przy błędzie instalacji cofa własne zapisy. Żadne pliki /usr/share/omarchy nie są
modyfikowane. Aktualizacja ABI Qt/libvips może wymagać ponownej kompilacji;
nie deklarujemy odporności binarki na każdą przyszłą aktualizację.

## Testy

`./run.sh photos test`: kompilacja z ostrzeżeniami jako błędami, dekoder i shader.
Test shaderowy używa EGL surfaceless; może używać llvmpipe i nie jest dowodem RTX.
`photo-viewer/build/prism-large-test photo-viewer/build`: dodatkowy test tworzący
>2 GB tiled BigTIFF i >200 MB JPEG. Usuwa dane po zakończeniu, wymaga miejsca.

Dokumentacja podstawowa:
- https://omarchy.org/manual/
- https://www.libvips.org/API/current/how-it-works.html
- https://doc.qt.io/qt-6/qopenglwidget.html
- https://www.libraw.org/docs/API-datastruct.html
- https://download.nvidia.com/XFree86/Linux-x86_64/595.71.05/README/primerenderoffload.html
- https://wiki.hypr.land/Configuring/Basics/Window-Rules/

## Zmiany 0.2

- Panel katalogów z asynchronicznym QFileSystemModel, nazwami i rozmiarami,
  przejściem w górę, paskiem ścieżki oraz regulowaną szerokością. Folder można
  podać jako argument uruchomienia. Dwuklik otwiera katalog lub zdjęcie.
- Dialogi Qt bez natywnego podglądu GTK (obejście potwierdzonej awarii glycin).
- Płynna animacja zoomu 110 ms, podgląd pozostający pod kafelkami, zachowanie
  już dostępnych niższych poziomów, doczytywanie detalu po zakończeniu zoomu.
- JPEG: szybki podgląd przez shrink-on-load; przygotowany poziom trafia również
  do cache detalu. Cache podglądów 128 MiB, kafelków 256 MiB, zmaterializowanych
  poziomów do 384 MiB. Dekoder JPEG może używać do 512 MiB RAM przed przejściem
  na plik tymczasowy. Są to limity różnych warstw, nie całego procesu.
- „Otwórz za pomocą”: Added Associations oraz absolutny Exec w desktop entry;
  zachowanie istniejących Defaults. Dodano rozpoznawanie rozszerzenia RAW .fff.
- Nie przepisano warstwy sterującej na C: ciężki dekoder libvips/libjpeg już
  korzysta z natywnego kodu; problem był w strategii ładowania i renderowaniu.

Scenariusze automatyczne i plan prób na prawdziwym ekranie: TEST_PLAN.md.

Historyczne ograniczenie 0.2 (usunięte w 0.9): Hasselblad_0138+FIN.tif ma blok Photoshop
przekraczający limit 50 MiB dekodera libtiff/libvips i w tej wersji pozostaje
nieobsługiwany. Nie wyłączamy globalnie limitów parsera. Pozostałe 28 próbek
JPEG/TIFF przeszło odczyt; szczegóły w VALIDATION.md.

## Zmiany 0.3

Pojedyncze kliknięcie otwiera zdjęcie; aktywacja katalogu pozostaje dwuklikiem / Enter.
Przycisk Pliki pokazuje i ukrywa panel. 1:1 ustawia skalę natychmiast i centruje;
↺ Widok przywraca dopasowanie, ▣ Okno ustawia rozmiar według zdjęcia do granic monitora.
Prism jest domyślnie oknem pływającym, żeby menedżer kafelkowy nie blokował rozmiaru.
Po ręcznym włączeniu kafelkowania o rozmiarze okna decyduje Hyprland.

Oprawa korzysta z kolorów aktualnego motywu, lokalnych fontów Inter / Adwaita Sans /
Noto Sans, powierzchni alpha 175/255 i istniejącego blur Hyprland. Samo zdjęcie
pozostaje nieprzezroczyste. Brak globalnego włączania blur, jeśli użytkownik go wyłączył.
Ekran powitalny ma statyczny, wektorowy aparat z uśmiechem.

Plugin kylen.prism dodawany jest po delfinie, bez przestawiania reszty paska.
Animacja przysłony trwa 1,1 s; Loader usuwa nakładkę po zakończeniu, bez cyklicznych
odświeżeń. W shell.json można ustawić animate:false. Wektory Qt Quick Shapes
skalują się bez bitmap: https://doc.qt.io/qt-6/qml-qtquick-shapes-shape.html .
Instalator tworzy kopię poprzedniego shell.json i mimeapps.list, scala układ idempotentnie,
zachowuje skojarzenia innych typów. Plugin i helper należą do install/export/backup.

## Zmiany 0.4

„▣ Oryginał” ustawia fizyczną skalę 1:1 i centruje zdjęcie wewnątrz bieżącego
okna. Nie zmienia rozmiaru okna, fullscreen ani maksymalizacji. Zdjęcie można
przeciągać lewym przyciskiem; kółko nadal powiększa. „↺ Widok” przywraca
wycentrowane dopasowanie. Dodano przechwytywanie krawędzi okna również nad
widżetami potomnymi, żeby obszar zdjęcia nie blokował skalowania ramki.

Ikona to czarne, wektorowe koło z siedmioma trójkątami, z przezroczystym tłem.
Siedem odnosi się do popularnego układu siedmiu głównych czakr, a nie do jednej
uniwersalnej liczby we wszystkich tradycjach:
https://himalayaninstitute.org/online/series/chakras-back-basics/ .
Animacja trwa 720 ms, ma siedem listków, skalę ostrości i śruby montażowe.
Proces aplikacji uruchamia się od razu, równolegle z animacją; Loader znika na końcu.

JPEG z miniaturą EXIF pokazuje najpierw oznaczony, tymczasowy podgląd. Pełny
podgląd zastępuje go po dekodowaniu i nie resetuje zoomu ani przesunięcia
wybranego w międzyczasie. Miniatura może mieć inne opracowanie lub barwy niż
oryginał; nie zastępuje pełnego obrazu. Limit miniatury: 2 MiB danych i 2048 px
na wymiar. Uszkodzona miniatura nie uniemożliwia odczytu poprawnego zdjęcia.
Źródło API: https://www.libvips.org/API/current/ctor.Image.jpegload.html .

Cache 128 MiB przechowuje gotowe piksele podglądu wraz z pasującym poziomem
piramidy, współdzieląc jedną alokację QImage. Ponowny wybór zdjęcia nie wymaga
ponownego dekodowania tego podglądu. Podglądy dyadyczne do 2048 px zachowują
więcej szczegółów; mniejsze poziomy korzystają z już gotowych pikseli zamiast
ponownie czytać pełny plik. TIFF także zachowuje przygotowany poziom. Dokładny
widok 1:1 nadal odczytuje oryginalne dane i przechodzi ten sam tor ICC/16 bit.
Głębszy zoom może wymagać pełnego rozkodowania JPEG-a. Nie uruchamiamy zbędnego
dekodowania wysokiej rozdzielczości w tle, jeśli użytkownik tylko ogląda całość.

Pomiary dekodera na 26 lokalnych JPEG-ach: 26/26 poprawnych. Mediana pierwszego
podglądu 16 ms, pełnego 509 ms, ciepłego otwarcia 4 ms. Nie są to pomiary
renderowania okna RTX. Pliki bez miniatury czekają na pełny podgląd (do 1103 ms
w tym zbiorze). Szczegóły: reports/0.4-jpeg-corpus.json i VALIDATION.md.


## Zmiany 0.5 — maksymalizacja i ulubione

Przycisk □ maksymalizuje i przywraca okno. W Hyprland używa krótkiego,
asynchronicznego polecenia natywnego dla własnego PID i głównego okna, ponieważ
Omarchy domyślnie tłumi żądania maksymalizacji aplikacji. Bez Hyprland działa API Qt. F11 z maksymalizacji wraca do tego
samego stanu po wyjściu z pełnego ekranu. Nowa czarna ikona paska to minimalistyczna
ramka fotografii z linią krajobrazu; tło jest przezroczyste, geometria wektorowa.

Serduszko dodaje aktualny plik do ulubionych po obliczeniu MD5 w tle i udanym
zapisie. Staje się czerwone i przez 550 ms rysuje promienie. Ponowne kliknięcie
usuwa wpis. Przycisk ♥≡ otwiera listę wszystkich ulubionych z filtrem nazwy,
ścieżki i MD5. Otwórz / dwuklik wyświetla zdjęcie; Usuń nie kasuje oryginału.

Dane: `$XDG_DATA_HOME/omarchy-prism/favorites.json`, domyślnie
`~/.local/share/omarchy-prism/favorites.json`. Zapisuje UUID, nazwę, pełną ścieżkę,
rozmiar i MD5. Nie kopiuje zdjęć. Zapis atomowy QSaveFile, blokada QLockFile,
limit 10 000 wpisów / 8 MiB; uszkodzony JSON nie jest nadpisywany. Równoległe
okna odczytują aktualną listę przed zapisem i obserwują zmiany bez odpytywania.

„Odnajdź zdjęcie” szuka w wybranym katalogu i podkatalogach, uwzględnia także
zmienione nazwy. Najpierw porównuje rozmiar, następnie strumieniowe MD5. Pomija
nieczytelne pliki i dowiązania podkatalogów. Limit 500 000 wpisów i 20 zgodnych
kopii jest jawnie sygnalizowany; można wskazać węższy katalog. Kilka kopii wymaga
wyboru ścieżki. Aktualizacja ponownie sprawdza MD5, więc błędny plik nie zastąpi
wpisu. Operacje da się anulować; blok pamięci haszowania to 1 MiB. MD5 służy tu
identyfikowaniu zawartości, nie weryfikacji autentyczności podpisu cyfrowego.

Install zachowuje istniejące ulubione. Export/backup dołącza listę jako
`user-data/favorites.json`; nowa instalacja odtwarza ją tylko, gdy nie ma własnej
listy. Po migracji ścieżki można zaktualizować funkcją odnajdywania. Pełny backup
konta także obejmuje ten katalog. Nie oznaczono przygotowanych zmian jako live.

Stabilność: 160 otwarć z wymianą cache, plateau RSS ok. 267 MiB, rozrzut 0,15 MiB
po rozgrzaniu i ok. 77 MiB po clear; raport `reports/0.5-memory.txt`. ASan/UBSan
dekodera i ulubionych bez błędów. Nie jest to dowód braku wszelkich wycieków;
VRAM i rzeczywiste okno RTX trzeba dodatkowo obserwować live.

## Nawigacja i operacje na plikach (0.6)

Strzałki ← / → nad listą katalogów i Alt+Lewo / Alt+Prawo cofają/przywracają
katalog. Historia mieści 100 pozycji; wejście do nowego katalogu po cofnięciu
usuwa dalszą gałąź historii. Przyciski ‹ / › na górze nadal zmieniają zdjęcia.
Gwiazdka obok serca zapisuje do 128 katalogów. Osobna przeglądarka zakładek
otwiera je, filtruje i pozwala usunąć samą zakładkę. Lista zapisuje się atomowo w bookmarks.json obok favorites.json;
uszkodzony JSON nie jest automatycznie nadpisywany.

Menu „⋯” zawiera „Kopiuj zdjęcie…” i „Znajdź duplikaty plików…”. Kopiowanie
otwiera animowany dialog z wyborem miejsca, nazwą, przyciskiem zapisu i anulowania.
Przesyła oryginalne bajty (łącznie z EXIF/ICC), bez dekodowania i rekompresji.
Istniejącego celu nie nadpisuje, także gdy inny program utworzy go podczas
kopiowania. Plik tymczasowy jest w katalogu docelowym; renameat2(RENAME_NOREPLACE) publikuje go
atomowo po fsync. Dla starszych systemów plików stosuje bezpieczny link(2);
jeżeli obie metody są niedostępne, odmawia zapisu bez usuwania źródła.
Zmiana źródła lub anulowanie przed publikacją usuwa plik tymczasowy.
Anulowanie po opublikowaniu kompletnej kopii nie cofa już zapisanego pliku.

Duplikaty: wybierz katalog, skanowanie obejmie zwykłe pliki, także ukryte,
rekurencyjnie, z pominięciem dowiązań. Najpierw nazwa i rozmiar, potem MD5
wyłącznie dla potencjalnych kopii. Nazwa musi być identyczna, z uwzględnieniem
wielkości liter. Limit 200 000 wpisów: po jego przekroczeniu wybierz mniejszy
katalog; nie przedstawiamy częściowej listy jako kompletnej. Błąd odczytu lub
zmiana pliku przerywa porównywanie. Lista pokazuje grupy i pełne ścieżki;
wybierz jedną ścieżkę, „Przenieś zaznaczony do kosza”, następnie potwierdź
w osobnym oknie (domyślnie Anuluj). Program ponownie sprawdza MD5/rozmiar/nazwę,
fingerprint stat i drugą dostępną kopię, dodatkowo porównując bajty. Odrzuca
usunięcie ostatniej potwierdzonej kopii. Nie ma trwałego usuwania ani zastępowania
nieudanego przeniesienia do kosza trwałym kasowaniem. MD5 nie jest dowodem
bezpieczeństwa ani ochroną przed złośliwym równoczesnym podmienianiem plików
przez inny proces; przy celowych zmianach zewnętrznych nie ma transakcji między
kilkoma plikami. Zachowuj kopie ważnych zdjęć.

Jeden dialog operacji i jeden jego wątek roboczy, bufor kopiowania 1 MiB,
postęp najwyżej co 100 ms, anulowanie między blokami. Brak skanowania/haszowania
w bezczynności. Animacja wejścia trwa 180 ms, a pasek postępu kończy animowanie
z operacją. Zamknięcie pracującego dialogu anuluje zadanie; po zakończeniu można
zamknąć okno. Zamknięcie aplikacji anuluje i dołącza wątek.

Przycisk maksymalizacji używa natywnego trybu Hyprland „maximized” (z paskiem),
wybierając własny PID i tytuł głównego okna. hl.get_windows w Hyprland 0.56.2
ma filtry dosłowne, a nie regex: naprawiono błędny filtr klasy z 0.5.
Żądanie omija handler układu i sprawdza stan wewnętrzny po wykonaniu.
Omarchy: https://omarchy.org/manual/navigation/
Źródło API: https://github.com/hyprwm/Hyprland/blob/v0.56.2/src/config/lua/bindings/LuaBindingsQuery.cpp

Instalator dodaje „kylen.prism-terminal” bezpośrednio za „kylen.prism”,
zachowując pozostałe elementy paska i ich ustawienia. Przycisk uruchamia
Alacritty w oddzielnej usłudze uwsm; nie ustawia środowiska GPU i nie odpytuje
niczego w tle. Oba lokalne pluginy, helpery i źródła obejmuje rejestr instalacji,
backup/export. Listy ulubionych i zakładek są danymi użytkownika: przy przenoszeniu
są odtwarzane tylko wtedy, gdy konto docelowe jeszcze ich nie ma.


## 0.7 — nazwa, zakładki, autor i klawiatura

Program i polecenie nazywają się `ky-prism`. Nowa pozycja w menu i „Otwórz
za pomocą” używa ky-prism.desktop i tego samego programu. Poprzednie polecenie
omarchy-prism uruchamia aktualną wersję dla zgodności z zapisanymi skrótami;
stary wpis desktop jest ukryty i nie reklamuje osobnych skojarzeń MIME.
Dane w ~/.local/share/omarchy-prism (ulubione, zakładki, rejestr i źródła)
zachowują swoje położenie, dzięki czemu zmiana nazwy nie wymaga ich przenoszenia.
`./run.sh photos` nadal obsługuje instalację, testy, eksport i backup.

Gwiazdka ☆ / ★ znajduje się bezpośrednio obok serca. Zapisuje / usuwa zakładkę
bieżącego katalogu; ☆≡ otwiera przeglądarkę z nazwami, pełnymi ścieżkami,
filtrem i przyciskami otwierania, dodawania oraz usuwania odwołań. Przycisku
zakładek nie ma już w lewym panelu. Usunięcie zakładki nie usuwa katalogu.

About otwiera wektorową animację obiektywu (640 ms), nazwę programu i autora
Krzysztof Kylen Lenartowicz oraz informację © 2026. Osobna strona zawiera skróty
klawiatury. Animacja zatrzymuje się po jej zakończeniu, przejściu do skrótów,
ukryciu dialogu i zamknięciu programu. Kolory pochodzą z bieżącej palety Omarchy.
Informacja o prawach: COPYRIGHT.md; pełna instrukcja klawiatury: KEYBOARD.md.

Sprawdzane są rzeczywiste zdarzenia klawiatury Qt, nie tylko wywołania click():
nawigacja, edycja ścieżki, gwiazdka i przeglądarka, serce i ulubione, sortowanie,
Enter w listach, kopiowanie pliku, wybór ścieżki, wyszukiwanie duplikatów,
anulowanie oraz potwierdzenie kosza, EXIF, zoom, pan, okno i pełny ekran.
Zwykłe F / 1 / strzałki są ograniczone do fokusu na zdjęciu. Tab/Shift+Tab
obejmują kontrolki, również serce; Enter uruchamia skupiony przycisk.
Ctrl+C zachowuje standardowe kopiowanie tekstu, kopiowanie zdjęcia ma Ctrl+Shift+C.
Nie dodano odpytywania ani animacji w tle.


## Zmiany 0.8 — biblioteka, pliki i porównanie

- Biblioteka: pojedynczy klik otwiera zdjęcie; Ctrl/Shift zaznacza wiele plików.
  Sortowanie: nazwa (naturalna kolejność 2 przed 10), wielkość, data zmiany,
  czas utworzenia; przycisk ↑/↓ odwraca kierunek. Brak czasu utworzenia
  w systemie plików oznacza „—”, a nie zgadywanie na podstawie mtime/ctime.
  Daty utworzenia są pobierane w jednym anulowalnym wątku, do 50 000 wpisów.
- Kopiowanie ma własną ikonę na pasku. Jeden plik: wybór nazwy; wiele plików:
  wybór katalogu, przegląd źródeł, łączny postęp. Do 4096 plików, po 1 MiB
  bufora, bez dekodowania zdjęć. Wcześniej wykryty konflikt blokuje całą paczkę.
  Kolizja podczas kopiowania też nie nadpisuje pliku. Kopie ukończone przed
  anulowaniem lub późniejszym błędem pozostają na dysku; komunikat podaje liczbę.
- Karty: Ctrl+T nowa, Ctrl+Tab / Ctrl+Shift+Tab przełączanie,
  Ctrl+Shift+W zamyka kartę. Maksymalnie 24. Zapamiętują plik, katalog,
  historię i zdjęcie porównania, bez osobnych dekoderów i tekstur dla każdej karty.
  Przełączenie przywraca dopasowanie obrazu (nie poprzedni zoom).
- Porównanie: zaznacz dwa zdjęcia i kliknij ikonę dwóch obrazów, albo otwórz
  pierwsze i wybierz drugie. Ctrl+Shift+P włącza/wyłącza porównanie.
  Widoki mają niezależny zoom/pan. Zamknięcie porównania zwalnia jego cache.
- Pendrive: Ctrl+U / ikona USB. Pokazuje tylko nośniki USB/removable,
  przy kilku pozwala wybrać. Niezamontowany dysk montuje przez `udisksctl`
  z autoryzacją systemową, bez sudo i bez zmian w fstab. Szyfrowane LUKS
  należy wcześniej odblokować w programie Pliki. Nie ma skanowania USB w tle.
- Stopka podaje dostępną dla użytkownika pojemność aktualnego dysku.
- Pasek ma oddzielny tytuł i kontrolki okna; narzędzia są wyrównane i mają
  nazwy dostępności. Pole ścieżki i EXIF mają alpha; blur zapewnia kompozytor.
- Chrome za ikoną Alacritty: znak monochromatyczny według palety, podczas
  uruchamiania 660 ms animacji wektorowego logo w kolorach Chrome.
- Na OpenGL >=4.2 / ARB_texture_storage tekstury używają immutable storage,
  a na starszym GL pozostaje bezpieczna ścieżka 3.3. Dane obrazu nadal RGBA16.
- Testy UI działają na zwykłym QWidget z podglądem CPU w trybie offscreen,
  bez tworzenia nieobsługiwanego QOpenGLWidget. Test shadera EGL jest osobny.
  `./run.sh photos gpu-test` sprawdza prawdziwe okno OpenGL, kolory i zmianę
  rozmiaru w sesji pulpitu. Nie zastępuje go test offscreen ani llvmpipe.
- Identyfikator desktop jest ustawiony przed QApplication. Prywatna oprawa
  Fusion nie ładuje platformowego motywu GTK, który może konkurować o rejestrację
  tej samej sesji DBus. Nie wyłączamy portalu ani nie filtrujemy ostrzeżeń Qt.

Obsługiwane platformy źródłowe: Omarchy/Arch, Ubuntu >=24.04, Debian >=12,
Qt >=6.4, OpenGL >=3.3. Na Debianie/Ubuntu instalator przebudowuje program
z lokalnymi bibliotekami i nie instaluje pluginów Omarchy bez samego Omarchy.
Te ścieżki pakietów są przygotowane; testy bieżące wykonano na Omarchy, nie
w osobnych instalacjach wszystkich dystrybucji. Binarka z Arch nie jest przenośnym
pakietem ABI dla Ubuntu/Debiana — używaj źródeł i instalatora.

Walidacja odrzuca NUL, nieodwracalne kodowanie i nadmierną długość ścieżek;
przyjmuje polskie litery, spacje, nawiasy i metaznaki bez wykonywania powłoki.
JPEG/TIFF/PNG mają jawnie ograniczone dekodery, RAW limit geometrii/pamięci,
metadane limit wyświetlania. To ogranicza ryzyko, ale nie dowodzi braku wszystkich
błędów bibliotek C/C++; aktualne poprawki libvips/LibRaw/Qt pozostają konieczne.


## Zmiany 0.9 — ostre podglądy, biblioteka i oprawa

Podgląd uwzględnia proporcje zdjęcia, obszar fotografii i fizyczną skalę ekranu.
Dekoder JPEG dobiera najszybszy poziom DCT, który ma dość szczegółów do tego
widoku. Nie rozciąga małej miniatury EXIF na duży obszar. Powiększenie do 1:1
nadal czyta oryginalne piksele przez dotychczasowy tor ICC/16 bit, bez wyostrzania.
Ostre podglądy są współdzielone w RAM: 1/32 pamięci fizycznej, od 128 MiB do
1 GiB (na laptopie 32 GiB: około 1 GiB). `PRISM_PREVIEW_CACHE_MIB=256 ky-prism`
pozwala zmniejszyć ten budżet; zakres ustawienia 64–1024 MiB, bez przekraczania
budżetu wynikającego z RAM. Jest to limit tego cache, nie całego procesu.
Dwa sąsiednie JPEG-i mogą zostać przygotowane po zakończeniu bieżącego odczytu.
Jedna kolejka o niskim priorytecie; nowy odczyt, ukrycie/minimalizacja okna
lub zamknięcie przerywają ją. Nie ma ciągłego odpytywania w bezczynności.

Biblioteka ma tryby Lista/Miniatury, wspólne zaznaczenie i cztery sortowania.
Menu sortowania otwiera się pod przyciskiem. Miniatury są dekodowane poza GUI,
tylko na żądanie widocznych pozycji, z kolejką do 24 oczekujących i cache 48 MiB.
Podczas głównego odczytu są wstrzymane, a po ukryciu panelu/okna anulowane.
Duże TIFF-y i RAW-y również mają miniatury; brak osadzonego podglądu może
wymagać wolniejszego odczytu. Oryginały pozostają niezmienione.

Pliki FFF najpierw sprawdza LibRaw. Tylko jeśli zgłosi nieobsługiwany RAW,
przeglądarka dopuszcza rozpoznany pełny TIFF RGB/CMYK/Lab. Pomniejszony IFD
wewnątrz RAW nie jest podawany za pełny oryginał; przy braku wsparcia LibRaw
pozostaje miniatura w bibliotece oraz czytelny błąd po otwarciu. TIFF z dużymi
prywatnymi warstwami Photoshop jest czytany przez ograniczony adapter tylko do
odczytu. Adapter pomija duże prywatne tagi warstw 37724/34377, zachowuje offsety
obrazu, profil ICC i EXIF. Nie zmienia pliku i nie wyłącza limitów libtiff;
przeglądarka pokazuje złożony obraz pierwszej strony, nie edytowalne warstwy.

Pasek kart znika przy jednej karcie; ⊞ / Ctrl+T tworzy kolejną. W porównaniu
każde zdjęcie ma własne ×; drugie pozostaje otwarte. Otwarcie nowej pary
przywraca równe szerokości. Nagłówek biblioteki i przyciski mają paletę motywu,
lekki bevel/gradient oraz stany hover, fokus, wciśnięcie, wybór i wyłączenie.
Są malowane zdarzeniowo, bez stałej pętli animacji. Kontur ikony Chrome jest
cieńszy; kolorowa animacja uruchomienia pozostaje bez zmian.

## 0.10 — szkło, bezpośrednie akcje i sygnalizacja ładowania

Pasek nie zawiera pionowych separatorów ani menu „…”. Duplikaty mają własny
przycisk obok kopiowania. Cztery przyciski A–Z / MB / Utw. / Zmi. zmieniają
sortowanie bez okna wyskakującego; strzałka odwraca kolejność. Każdy przycisk
jest osiągalny Tabem, a Enter/Spacja go aktywuje. Wskaźnik zoomu pozostaje pusty,
gdy nie ma zdjęcia; lupy służą do przybliżania i oddalania.

Wspólny materiał kontrolek ma półprzezroczyste wypełnienie, cienką krawędź,
miękki refleks oraz osobne stany fokusu, wciśnięcia, wyboru i niedostępności.
Ikony są wektorowe, inspirowane dostarczonymi przykładami; ich paleta zmienia
się wraz z Omarchy. Okna kopiowania i duplikatów mają spójny nagłówek, przycisk
zamknięcia, kartę celu i skalowalny rozmiar. Zmiana motywu obejmuje także
już otwarte okna. Alt+W nadal wybiera miejsce/katalog, Alt+Z zapisuje kopię.

Klepsydra 30 fps jest osobnym małym obszarem nad zdjęciem. Pojawia się od
rozpoczęcia odczytu, znika przy pierwszym podglądzie lub błędzie i nie wymusza
odświeżania całego obrazu. Ukrycie/minimalizacja zatrzymują timer; przywrócenie
wznawia go tylko podczas odczytu. Dekoder wybranego zdjęcia dostaje normalny
priorytet wątku, a miniatury i prefetch pozostają na niskim priorytecie.

Materiał jest cieniowany analitycznie przez QPainter na żądanie. Nie dodano
ciągłego shadera tła ani osobnego kontekstu OpenGL do każdego przycisku.
Istniejący renderer zdjęć OpenGL, ostre podglądy, ICC i limity cache zachowano.
Szczegóły pomiarów, analizy NVIDIA i ograniczeń: `reports/0.10-validation.txt`.

## 0.10.1 — obsługa myszy i przeciągania okien

Kliknięcie w nagłówek lub ramkę nie rozpoczyna już natychmiast systemowego
przesuwania/skalowania. Operacja zaczyna się po przekroczeniu progu
przeciągnięcia z nadal przytrzymanym lewym przyciskiem, w widocznym aktywnym
oknie. Zdarzenia syntetyczne i punkty spoza okna są odrzucane. Przyciski,
pola tekstowe, listy i zdjęcia zachowują własną obsługę myszy.

Zwolnienie przycisku, utrata aktywności, ukrycie i zamknięcie anulują
oczekujące przeciąganie. Zwalniane jest wyłącznie przechwycenie myszy należące
do danego okna. Ta sama logika obejmuje szklane okna operacji plikowych.


## 0.10.2 — stabilne miniatury przy zmianie szerokości biblioteki

Wczytana miniatura ma jeden stały, ograniczony do 512 px wpis cache dla pliku,
nie osobny wpis dla każdej chwilowej szerokości komórki. Przeciąganie separatora
skaluje gotowy obraz bez ponownego dekodowania i pustych mignięć. Limit cache
pozostaje 48 MiB. Jakość zdjęcia w głównym widoku i jego cache pozostają takie same.

Przeliczanie komórek jest łączone w jeden przebieg co najwyżej co 16 ms podczas
zmian rozmiaru; po zakończeniu nie ma aktywnego timera. Stałe miejsce paska
przewijania zapobiega zmianom szerokości viewportu podczas układania kolumn.
Uchwyt splittera i QSizeGrip mają własną obsługę myszy i są wyłączone z gestów
przesuwania/skalowania całego okna.

Separator biblioteki pokazuje podczas przeciągania linię położenia. Rozmiar
paneli zostaje zatwierdzony po puszczeniu przycisku, aby nie przebudowywać
bufora OpenGL zdjęcia przy każdym ruchu o piksel. To ustawienie dotyczy
separatora biblioteki, nie jakości renderowania fotografii.


## 0.11.0 — duża biblioteka miniaturek i GPU

Miniatury powstają poza wątkiem interfejsu, w 1–4 równoległych zadaniach
(zależnie od liczby dostępnych CPU), z niskim priorytetem i ograniczoną kolejką.
Widoczne komórki zamawiają obrazy; program nie otwiera od razu 800 oryginałów.
Przewijanie usuwa nieaktualną kolejkę, a kilka już rozpoczętych zadań może
zakończyć się i zasilić cache. Ukrycie/minimalizacja/lista zatrzymują pracę;
odczyt głównego zdjęcia ma pierwszeństwo. Po zakończeniu nie działa timer animacji.

Każdy plik ma jeden docelowy podgląd do 512 px. Najpierw odczytywane są
osadzone podglądy aparatu widocznych JPEG-ów, a potem dekodowane szczegółowe
wersje. Mała osadzona miniatura jest tylko przejściowym podglądem: zastępuje ją
wersja 512 px, bez pustej klatki i bez ponownego układania komórek. Nie jest
zapisywana jako końcowy podgląd w cache dyskowym. libvips/libjpeg-turbo wykonują zmniejszanie
przy dekodowaniu, zachowując orientację i konwersję ICC do sRGB. Oryginały i
renderowanie głównego zdjęcia pozostają niezmienione.

Cache RAM przydziela się na żądanie: domyślny budżet to 1/32 RAM, ograniczony
do 128–1024 MiB (od 0.20.0 więcej, gdy pamięć jest wolna).
`PRISM_THUMB_RAM_MIB=256 ky-prism` ustawia stały budżet. Osobny cache dyskowy (od 0.20.0 JPEG, wcześniej bezstratny) jest w
`~/.cache/ky-prism/thumbnails-v3` (lub XDG_CACHE_HOME). Ma około 1 GiB limitu,
który może być chwilowo przekroczony.
Usuwane są najstarsze zapisane pliki. Cache można bezpiecznie usunąć; nie jest
kopiowany jako źródło fotografii i nie jest potrzebny przy odtwarzaniu systemu.
`PRISM_THUMB_DISK_CACHE=0` wyłącza go. Pliki mają prywatne uprawnienia 0600;
nowy katalog 0700. Czytnik sprawdza geometrię, rozmiar i SHA-256 przed użyciem.

Siatka używa jednego viewportu OpenGL, tekstur RGBA8 i mipmap z filtrowaniem
trójliniowym. Gotowa tekstura pozostaje na GPU podczas przewijania i resize;
nie powstaje osobny kontekst dla każdego pliku. Limit własnych tekstur siatki
wynosi 512 MiB (osobno od buforów Qt i głównego zdjęcia). Przesyłane jest
maksymalnie osiem nowych tekstur na klatkę. Nie ma ciągłego odmalowywania po
zapełnieniu cache. Przepełnienie bardzo gęstej siatki korzysta z malowania Qt,
zamiast stale usuwać i ponownie przesyłać widoczne tekstury. Błąd inicjalizacji
OpenGL przełącza całą siatkę na Qt; ręcznie: `PRISM_THUMB_GPU=0 ky-prism`.
Ustawienia PRIME są tylko dla procesu; wspólny skrypt wyboru RTX jest nietknięty.

Nie jest wymagany CUDA/nvJPEG. Dekodowanie JPEG i ICC pozostaje na CPU,
wyświetlanie/skala/mipmapy korzystają z GPU. Nową jawną zależnością jest zlib,
dostępny już na badanym systemie; instalator uwzględnia też pakiet deweloperski
Debiana/Ubuntu. Nie pobierano nowych bibliotek z internetu.

Testy z katalogu głównego projektu:

```sh
./run.sh photos install
./run.sh photos gallery-bench --gpu
./run.sh photos gallery-bench /katalog/z/co/najmniej/80/jpg --gpu
./run.sh photos gallery-bench --stress
```

Test GPU otwiera na krótko okno z docelowym rozmiarem 3840×2160 i co najmniej
80 miniaturami, sprawdza tekstury, piksele, ponowne odmalowania i resize.
Wynik podaje faktyczny rozmiar framebufferu oraz renderer; menedżer okien może
ograniczyć żądany rozmiar. Z launcherem testu PRIME jest ustawiany lokalnie dla
procesu, tak jak w przeglądarce. Bez katalogu powstaje 800 małych syntetycznych
JPEG-ów; to test kolejki/cache/GL, nie pomiar 800 niezależnych plików po 20 MB.
Benchmark ma własny pusty cache dyskowy, więc rozdziela pierwsze utworzenie
miniaturek i kolejne wczytanie z dysku. Nie opróżnia cache plików systemu.

Zmierzone wyniki i ograniczenia: `reports/0.11-validation.txt`. Samo wyliczenie
800 plików i ponowny odczyt 80 podglądów są szybkie, jednak pierwsze utworzenie
szczegółowych miniaturek ogromnych JPEG-ów wymaga odczytu i dekodowania danych.
Nie deklarujemy natychmiastowego pierwszego odczytu 16 GB fotografii.


## 0.12.0 — nvJPEG GPU Hybrid, CUDA Lanczos3, AVX2

Pełne JPEG-i mogą teraz przejść przez `nvjpegJpegStreamParse`, dekoder
`NVJPEG_BACKEND_GPU_HYBRID`, `nvjpegDecodeJpegHost`, transfer i
`nvjpegDecodeJpegDevice`. To osobny dekoder GPU, obok renderowania OpenGL.
Po dekodowaniu własne dwa przebiegi CUDA zmniejszają RGB filtrem Lanczos3,
z preliczonymi wagami i pośrednim buforem float. Do RAM wraca tylko gotowa
miniatura do 512 px. ICC jest przeliczany do sRGB, a EXIF stosowany dokładnie
raz. Główne zdjęcie, RAW/TIFF i skrypt wyboru RTX pozostają bez zmian.

Na RTX 2060 używany jest backend GPU Hybrid. Parametr nvJPEG skalujący już
podczas dekodowania jest przeznaczony dla backendu HARDWARE; dlatego tutaj
pełny obraz RGB pozostaje w VRAM i jest zmniejszany własnym kernelem CUDA.
Nie zakładamy, że nvJPEG zawsze wygrywa ze zmniejszaniem JPEG na CPU — wynik
trzeba zmierzyć na rzeczywistym GPU i konkretnych plikach.
Dokumentacja: https://docs.nvidia.com/cuda/nvjpeg/index.html

Zasoby mają ograniczenia: dwa równoległe konteksty dekodera ze strumieniami o
niskim priorytecie, współdzielony budżet alokacji device do 3 GiB i najwyżej
2/3 wolnego VRAM przy inicjalizacji; pinned host do 512 MiB. Bufory są
wielokrotnie używane i zwalniane po zakończeniu pracy GPU. Budżet nie obejmuje
pamięci sterownika/OpenGL ani pozostałych cache aplikacji. Oryginalny JPEG
jest odczytywany w wątku roboczym, do 512 MiB, z kontrolą anulowania;
nie używamy mmap narażającego proces na SIGBUS przy skróceniu pliku.
Granica dekodera GPU to 250 MP i 65535 px na bok. CMYK, ICC szarości oraz
nieobsługiwane kodowania korzystają z dotychczasowej ścieżki CPU w trybie auto.

CPU wykorzystuje własną funkcję AVX2 konwersji RGB do RGBA (8 pikseli na
przebieg), z wykrywaniem dostępności podczas działania i wersją skalarną.
Działa w ścieżce CPU oraz po odczycie miniatury z GPU. Nie wymusza instrukcji
AVX2 na całej binarce ani na komputerze, który ich nie obsługuje. Samo
rozpakowanie JPEG na CPU nadal realizuje libvips/libjpeg-turbo. Nowy klucz
cache `512-v4` oddziela wyniki od wcześniejszej implementacji; format zapisu
cache pozostaje v3, wspólny limit dyskowy i porządkowanie nadal działają.

CUDA Toolkit >=12, nvcc i nvJPEG są opcjonalnymi zależnościami dla kompilacji
modułu. Na Omarchy/Arch zapewnia je pakiet `cuda`; w badanym środowisku już
był zainstalowany, niczego nie pobierano. Moduł `libprism_nvjpeg.so` jest
ładowany dynamicznie, więc aplikacja CPU działa też bez bibliotek NVIDIA.
Instalacja i archiwa obejmują własny moduł oraz metadane jego kompilacji,
źródła `.cu`, ABI, testy i niniejsze instrukcje. Biblioteki/headers NVIDIA
nie są redystrybuowane; ich powiadomienia są w `src/NVIDIA-NVJPEG-NOTICE.txt`.
Na innym systemie należy zbudować program z lokalnymi zależnościami.

```sh
# Wymaga skompilowania modułu I udanego testu na prawdziwym GPU przed instalacją:
PRISM_WITH_NVJPEG=ON ./run.sh photos install

# Kolory, EXIF, porównanie z CPU, równoległa praca i anulowanie na GPU:
./run.sh photos nvjpeg-test

# Cały podany katalog JPEG, bez CPU rozgrzewającego wcześniej każdy oryginał:
./run.sh photos nvjpeg-bench ~/Pictures/Sample-jpg

# Opcjonalne porównanie pikseli i czasów z CPU (CPU czyta każdy plik pierwszy):
./run.sh photos nvjpeg-bench ~/Pictures/Sample-jpg --reference
./run.sh photos cpu-bench ~/Pictures/Sample-jpg

# Sprawdzenie pamięci kerneli CUDA na rzeczywistym GPU:
./run.sh photos nvjpeg-sanitize
```

Benchmark nvJPEG jest rygorystyczny: brak urządzenia/sterownika lub brak
rzeczywistego dekodowania GPU daje kod błędu. Pokazuje `gpu_decodes`, błędy
poszczególnych plików i `diagnostic`; nie zalicza awaryjnego CPU jako pracy
GPU. Tryb porównania ma jawnie oznaczone `cpu_reference_before_gpu=true`.
Pusty cache miniaturek nie oznacza zimnego cache plików systemu operacyjnego.
Nie deklarujemy natychmiastowego pierwszego odczytu dowolnej liczby GB.

Zmienne tylko dla danego procesu:
`PRISM_JPEG_BACKEND=auto|cpu|nvjpeg` (ostatni jest rygorystyczny),
`PRISM_CUDA_DEVICE=0` (indeks urządzenia CUDA, Intel nie jest urządzeniem CUDA).
Budowanie CPU: `PRISM_WITH_NVJPEG=OFF ./run.sh photos install`.
Tooltip renderera pokazuje liczbę dekodowań nvJPEG, fallback CPU i SIMD;
odczyt diagnostyki nie czeka na inicjalizację CUDA w wątku interfejsu.

Status bieżącej weryfikacji: `reports/0.12-validation.txt`. W środowisku agenta
brak urządzenia CUDA, więc wykonania kerneli na RTX i przyspieszenia nie
potwierdzono. Testy z kontrolowanym modułem zastępczym dotyczą ABI/ICC/EXIF,
nie stanowią testu NVIDIA. Dopiero po testach na pulpicie wykonać
`./run.sh finish --validated`.

## 0.12.1 — menu i otwarcie terminala

Menu kontekstowe korzystają z własnych powierzchni alpha i wspólnej palety.
Fotografie, silnik nvJPEG i cache pozostają bez zmian. Widget Alacritty
ma jednorazową animację Matrix (1450 ms, bez rysowanej konsoli), bez przechwytywania wejścia.
Grupa startowa: menu, Pliki, ky-prism, Alacritty, Chrome.
Globalne style GTK/Qt: `../run.sh desktop-effects install`.

Terminal 0.14.1: aktywne komponenty `WarpTerminalWidget.qml` i `WarpFlight.qml`
mają nowe adresy, aby powłoka nie używała poprzednich komponentów QML z pamięci.
Instalator jawnie odświeża rejestr pluginów po zapisaniu kompletu plików.
Scena zawiera wyłącznie radialny kod warp; bez dekoracyjnego terminala i napisu CONNECTED.

## Terminal 0.15.5 — zielona podróż warp

Animacja trwa 1450 ms. Stała droga głębokości 2,4 jednostki daje około 64%
niższą prędkość niż wariant 0.15.4 (4,2 jednostki przez 925 ms). Nie ma
przyspieszania ani etapu slow motion. Perspektywa nadal naturalnie zwiększa
pozorną prędkość bliższych znaków. Stała pula 324 torów jest rozłożona na
całej głębokości od początku: widz przemieszcza się przez gotowe pole kodu,
zamiast oglądać gwałtowny wybuch liter ze środka.

Drobniejsze znaki 12–14 px, cieńsze smugi, ciemniejsze dalsze warstwy i dwa
subtelne echa budują głębię. Kierunkowa poświata jest słabsza, a fade dotyczy
wyłącznie początku i końca widoczności. Katakana pozostaje odbita jak w Matrix,
cyfry i symbole terminala czytelne. Fonty wybierane są z lokalnych rodzin,
bez pobierania i zmieniania liter co klatkę.

Zgodnie z nową decyzją efekt jest zawsze zielony. Ciemne i jasne tło motywu
wybierają odpowiednio jaśniejsze lub ciemniejsze odcienie zieleni; korekta
kontrastu miesza wyłącznie zielone kolory. Loader usuwa scenę po zakończeniu,
a prawdziwy Alacritty uruchamia się raz. Nakładka przepuszcza wejście i nie
pracuje w tle po zakończeniu; watchdog 2100 ms służy tylko odzyskaniu po błędzie.

ky-prism 0.12.2: okno Qt6 do otwierania zdjęć ma pełną paletę aplikacji (również nieaktywne
okno i zaznaczenie), własną powierzchnię alpha ~89% i ostre napisy. Tło jest
rysowane jawnie, aby `WA_TranslucentBackground` nie pozostawiało pustego
dialogu mimo CSS. Ikony nawigacji przyjmują kolor tekstu zamiast pozostawać
czarne w ciemnym motywie. Aktualizacja następuje przy otwarciu/zmianie palety,
bez timera. Blur zapewnia istniejąca reguła kompozytora dla ky-prism; fotografie
zachowują własny, nieprzezroczysty renderer. Test sprawdza rzeczywistą alpha
tła i kontrast tekstu/zaznaczenia, nie tylko deklaracje CSS.

Instalator utrzymuje Media Glass za pulpitami. Poprawka samego pomiaru jest
osobno w `./run.sh media install`; opis w
[media-stability-update](../media-stability-update/README.md).

Pełne odtworzenie aplikacji z CUDA i pakietami systemowymi opisuje
[OFFLINE-RECOVERY.md](../migration/OFFLINE-RECOVERY.md). Główne backup/export
obejmują wszystkie zainstalowane paczki, nie tylko wykryte zależności pluginów.

Cały rysunek jest przycięty do środkowej połowy szerokości i połowy wysokości
ekranu (25% jego powierzchni). Limit obejmuje także shader i rozmycie.
Shader kierunkowego blur pracuje na teksturze maksymalnie 768×432, a ostre
glify renderowane są osobno. Backend programowy pomija shader. Kolory
pozostają zielone. Odcień dopasowuje się do jasności tła motywu, z celem
kontrastu 3:1 względem bazowego tła. Nie jest to gwarancja kontrastu na dowolnej
tapecie. Wybór odcienia przelicza się przy zmianie tła, bez odczytów plików
co klatkę.

Gotowe `WarpGlow.frag.qsb` jest częścią instalacji i eksportu; instalacja nie
wymaga Shader Bakera ani pobierania biblioteki efektów. Po zmianie GLSL
opiekun źródeł odtwarza plik za pomocą:

```bash
/usr/lib/qt6/bin/qsb --qt6 --glsl '100 es,120,150,330' --qsbversion 64 \
  -o terminal-plugin/WarpGlow.frag.qsb terminal-plugin/WarpGlow.frag
```

Następnie aktualizuje sumy w `WarpGlow.meta.json` i głównym manifeście.
Test OpenGL renderuje kod wyciągnięty z gotowego `.qsb`; sprawdza blur,
przezroczystość i ograniczenie alpha. Test klatek sprawdza rzeczywiste
piksele w 15 kombinacjach czasu i rozdzielczości, w tym 8K, ultrawide i pion,
a następnie wszystkie lokalne palety stockowe z nakładkami użytkownika.
To testy poza sesją pulpitu; nie potwierdzają pomiarów na fizycznym RTX.

Wgranie samej aktualizacji animacji wraz z bieżącym programem:

```bash
./run.sh photos install  # z głównego katalogu remote-desktop
omarchy restart shell
```

Restart powłoki zapewnia odrzucenie starej sceny QML z pamięci. Po kontroli
wyglądu na pulpicie wykonaj `./run.sh finish --validated`.

## Osobna paczka do GitHub — Ubuntu i RHEL

```bash
./run.sh photos publish # z głównego katalogu remote-desktop
```

Generator przygotowuje `photo-viewer/exports/github/ky-prism` i archiwum źródeł
z sumą SHA-256. Na GitHub trafia wyłącznie ten osobny katalog aplikacji.
Źródła publikacji obejmują instalator Ubuntu 24.04/26.04 i RHEL 9/10,
instrukcje dodatkowych repozytoriów RHEL, testy, workflow budowania DEB/RPM
oraz analizę licencji. nvJPEG domyślnie używa AUTO: kompiluje się przy obecnym
lokalnym SDK i próbuje dekodować JPEG-y przed fallbackiem CPU. Brak SDK nie
blokuje instalacji ani renderowania OpenGL. Sterowniki i biblioteki NVIDIA
nie są dołączane do archiwum źródeł.

Paczka zawiera konkretną propozycję MIT do przeglądu przed publikacją.
Autor zachowuje prawa autorskie. Zależności zachowują odrębne licencje.
Szczegóły i granice wykonanych testów: [publication/README.md](publication/README.md).

## Okno „Załaduj zdjęcie”

Okno wyboru zdjęcia ma miniatury oraz podgląd zaznaczonego pliku. Dotyczy to
wyłącznie dialogu otwieranego przez „Załaduj zdjęcie” / „Otwórz” / Ctrl+O.
Główna galeria, renderer, jakość zdjęć i animacje zachowują dotychczasowy kod.
Miniatury korzystają z obecnego dekodera libvips/LibRaw i opcjonalnego nvJPEG;
nie uruchamiają dekoderów obrazu z wtyczek Qt. Mają własny cache obrazów
48 MiB, kolejkę do 96 żądań i najwyżej dwa zadania dekodujące. Odczyty są
asynchroniczne, a zamknięcie okna anuluje oczekujące zadania. Nie ma timera
odpytywania ani pracy w bezczynności. Uszkodzony obraz pokazuje brak podglądu.
Zaznaczenie nie zmienia kolorów miniatury. W trybie szczegółów nadal działa
standardowa lista Qt i podgląd zaznaczonego pliku.

Ikona okna i systemowa ikona aplikacji odwzorowują siedem łopatek z „About”.
Wersja SVG ma przezroczyste tło; ikona Qt jest rysowana wektorowo z palety
aplikacji. Napis przycisku pozostaje dokładnie „Załaduj zdjęcie”.

## Język PL / EN

Przycisk obok „About” pokazuje bieżący język i flagę Polski albo Wielkiej
Brytanii. Kliknięcie lub Ctrl+Alt+L obraca przycisk i przełącza cały interfejs
bez zamykania zdjęcia. Po 340 ms animacja kończy pracę; nie działa w tle.
Domyślny język to polski. Wybrany język jest zapamiętywany w
`~/.local/share/omarchy-prism/language.json` (respektuje XDG_DATA_HOME).
Backup/eksport programu zachowuje ten wybór, a instalacja nie nadpisuje
istniejącej preferencji. Nazwy plików, ścieżki i dane zdjęć nie są tłumaczone.

Zaawansowane uruchomienie: `PRISM_LANGUAGE=en ky-prism` lub
`PRISM_LANGUAGE=pl ky-prism` ustawia język startowy dla danego procesu.
Własny katalog tłumaczeń: `i18n/en.json`; po edycji uruchom
`python3 i18n/generate.py`. Gotowy program nie wymaga Qt Linguist ani sieci.
Polskie teksty wbudowanych dialogów Qt korzystają z tłumaczeń Qt z systemu;
podstawowe etykiety mają też własny fallback. To nie zmienia języka systemu.

### Diagnostyka procesu, który pozostał po zamknięciu

`./run.sh diagnose-hang PID --seconds 3` zapisuje na standardowe wyjście JSON
z użyciem CPU całego procesu i każdego wątku, kanałem oczekiwania, RAM oraz
liczbą deskryptorów. Z katalogu nadrzędnego użyj `./run.sh photos diagnose-hang PID`.
Podaj PID widoczny w `top`. Narzędzie tylko odczytuje `/proc`: nie zatrzymuje
ani nie zabija procesu, nie otwiera zdjęć i nie wysyła raportu do sieci.
400% oznacza cztery w pełni zajęte rdzenie, a nie wyciek pamięci sam w sobie.

Zamykanie najpierw anuluje wszystkie kolejki, następnie dołącza wątki i zwalnia
zasoby dekoderów oraz nvJPEG przed zakończeniem bibliotek. Nie używa wymuszonego
przerywania wątków. Test `shutdown` sprawdza zakończenie osobnych procesów,
łącznie z zamknięciem podczas odczytu, porównania, pracy miniaturek,
otwartego dialogu zdjęć i przełączania języka.

# Przeniesienie samego ky-prism na Ubuntu 26.04.1

Regulacja krycia interfejsu: `PRISM_UI_OPACITY=95 ky-prism` (0–100; 100 daje
pełne krycie). Na stałe: `~/.config/ky-prism/appearance.json` z zawartością
`{"ui_opacity_percent":95}`. Uruchom program ponownie po zmianie. Parametr
dotyczy teł paneli, nagłówków i okien dialogowych; fotografie zachowują pełne
krycie i kolory. Brak ustawienia zachowuje dotychczasowy materiał.

Z katalogu `remote-desktop`:

```bash
./run.sh photos export /ścieżka/do/paczki --target ubuntu
./run.sh photos backup /ścieżka/do/kopii --target ubuntu
```

Powstaje prywatna, zweryfikowana paczka źródeł z instalatorem Ubuntu,
testami i preferencjami. Po rozpakowaniu na Ubuntu:

```bash
bash run.sh install --install-cuda --nvjpeg ON --test
bash run.sh restore-data
bash run.sh doctor --gpu
```

Wymagany działający sterownik NVIDIA. CUDA jest opcjonalna; `--nvjpeg ON`
wymaga jej działania, `AUTO` pozwala na fallback CPU. Dołączono natywny
kod sm_89 dla RTX 4070, zachowując sm_75 i PTX. Instrukcje CPU dobierane są
bezpiecznie podczas działania (AVX2/scalar), bez wymuszania AVX-512.
Szczegóły: [przenoszenie i zależności](publication/templates/docs/TRANSFER-PL.md).

**To nie jest pełny eksport offline Ubuntu**: jego zależności `.deb` są
instalowane z repozytoriów Ubuntu. Główne `./run.sh backup/export` nadal
służą do odtworzenia Omarchy z pakietami Arch. Nie instaluj ich na Ubuntu.

