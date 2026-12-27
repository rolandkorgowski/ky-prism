# Karta NVIDIA w ky-prism: co jest możliwe i co wybraliśmy

Zanim coś się tu zmieni, trzeba to najpierw zmierzyć. Kolejność jest stała:
stabilność, potem szybkość. Większa zmiana w silniku wymaga zgody właściciela
projektu. Każda droga przez kartę musi mieć drogę zastępczą przez procesor.

Pomiary: GeForce RTX 4070 (Ada), Intel i9-11900KB, Ubuntu 26.04, sterownik
620.73, GStreamer 1.28.2, o ile nie napisano inaczej. Data przy wierszu mówi,
kiedy to sprawdzono; starsze wyniki są w [HISTORY.md](HISTORY.md).

## Co karta robi dzisiaj

| Zadanie | Droga | Gdy się nie da |
| --- | --- | --- |
| Rysowanie, powiększanie, obracanie zdjęcia | OpenGL (`photo_view.cpp`) | podgląd bez OpenGL |
| Miniatury JPEG | nvJPEG `GPU_HYBRID` i zmniejszanie w CUDA (`nvjpeg_cuda.cpp`) | libjpeg-turbo |
| Całe zdjęcie JPEG od 20 Mpx | nvJPEG, do ośmiu wątków podaje kawałki | wszystkie rdzenie, potem jeden |
| Filmy: dekodowanie | NVDEC przez `nvcodec` w naszym odtwarzaczu | dekoder procesora |
| Filmy: zamiana kolorów, obrót, zmniejszanie | CUDA (`cudaconvertscale`) | procesor |
| Filmy: NV12 na RGB przy rysowaniu | GTK 4.20 i nowsze, na karcie | procesor |

Odtwarzacz (`src/gtk/video_player.cpp`) jest własny. Z GStreamera bierze
czytanie plików, dźwięk i dostęp do NVDEC. Nie używa odtwarzacza z GTK
(`GtkVideo`, `GstPlay`), który się wyłączał i zostawiał wątki (0.18.0).

## Filmy: którego dekodera używa program

Sprawdzone 2026-12-27 na filmach 1080p, 30 klatek na sekundę.

| Format | Dekoder | Uwagi |
| --- | --- | --- |
| H.264 8-bit 4:2:0 | NVDEC | z przeplotem też |
| HEVC 8 i 10-bit, także 4:4:4 | NVDEC | |
| AV1, VP8, VP9 (8 i 10-bit) | NVDEC | |
| MPEG-1, MPEG-2, MPEG-4 | NVDEC | |
| H.264 10-bit, H.264 i HEVC 4:2:2 | procesor | ta karta tego nie potrafi |
| Motion JPEG | procesor | niżej |
| WMV, H.263, ProRes | procesor | GStreamer nie ma do nich NVDEC |

## Sprawdzone możliwości i decyzje

| Możliwość | Wynik | Decyzja |
| --- | --- | --- |
| Osobny układ JPEG (`NVJPEG_BACKEND_HARDWARE`) | nvJPEG 12 i 13 odmawiają go na RTX 4070 | nie ma czego użyć; `GPU_HYBRID` jest właściwy |
| Próg 20 Mpx dla całego zdjęcia | 13 Mpx: karta 38–40 ms, jeden rdzeń 27–35 ms; 27 Mpx: 53–60 i 52–74 ms; 53 Mpx: 90 i 147 ms; 99 Mpx: 109 i 560 ms, wszystkie rdzenie 102 ms | próg zostaje |
| Miniatury JPEG na karcie | 2 Mpx: 5–6 ms zamiast 11–14 ms; 12 Mpx: 10–16 zamiast 18–26; 48 Mpx: 30–53 zamiast 42–77 | zostaje |
| Miniatury filmów przez NVDEC | jedna klatka: karta 182–204 ms, procesor 37–69 ms, bo samo uruchomienie CUDA trwa dłużej | procesor |
| Motion JPEG przez `nvjpegdec` | 4K: 26 % rdzenia zamiast 37 %. Nie zna 4:2:2 i 4:4:4; taki film startuje wtedy 160 ms zamiast 85–90 ms | procesor |
| HEIC i AVIF przez NVDEC | jedno zdjęcie: nie szybciej niż FFmpeg na rdzeniach; cały folder: do 2,5 raza szybciej i mniej pracy procesora; uszkodzeń zwykle nie zgłasza (niżej) | do decyzji, tylko dla miniatur |
| nvImageCodec | dla JPEG używa tego samego nvJPEG; dochodzi zależność spoza systemu | nie |
| Bezpośrednie wywołania Video Codec SDK (NVDECODE) | `nvcodec` używa tego samego NVDEC; doszłoby własne czytanie plików i synchronizacja dźwięku | nie |
| Vulkan Video, `nvidia-vaapi-driver` | inna droga do tego samego NVDEC | nie |
| nvTIFF, nvCOMP | duże TIFF bez kompresji czytają już wszystkie rdzenie (117 Mpx: podgląd po 0,16 s) | nie |
| nvJPEG2000 | program nie otwiera JPEG 2000 | nie dotyczy |
| Obraz z CUDA prosto do okna (bez kopii) | mały zysk, duże ryzyko dla okna | odrzucone przez właściciela |
| CUDA 13.3 zamiast 12.4 | ten sam czas; nie obsługuje GeForce 750, 900 i 10 | zostaje 12.4 |

Numerów najnowszych wersji bibliotek NVIDII tu nie ma, bo szybko się
starzeją. Przed użyciem nowej sprawdź dokumentację producenta.

## HEIC i AVIF: próba poza programem (2026-12-27)

Osobny program testowy, silnik bez zmian. Czas od pliku w pamięci do gotowego
RGB, mediana z 5–7 prób na wolnym komputerze. Pliki zrobione z próbek tak jak
w telefonie: siatka kafelków HEVC 512×512, 8 bitów, 4:2:0.

| Zdjęcie | Dzisiaj (libheif) | FFmpeg, 8 rdzeni | NVDEC |
| --- | --- | --- | --- |
| HEIC 12 Mpx, 0,3 MB | 163 ms | 31 ms | 51 ms |
| HEIC 12 Mpx, 1,5 MB | 207 ms | 54 ms | 60 ms |
| HEIC 24 Mpx, 4,7 MB | 493 ms | 130 ms | 116 ms |
| HEIC 48 Mpx, 1,5 MB | 595 ms | 130 ms | 165 ms |
| AVIF 12 Mpx, 0,7 MB | 250 ms | 71 ms | 77 ms |

- NVDEC doliczyłby raz 70–105 ms na uruchomienie CUDA.
- FFmpeg i NVDEC dają te same piksele. Od dzisiejszego obrazu różnią się średnio
  o 0,1–0,6 stopnia z 255, najwięcej o 52, przez inną zamianę kolorów.
- Więcej wątków w samym libheif prawie nie pomaga (12 Mpx: 128 ms zamiast 174 ms
  przy 16 wątkach zamiast 4), a w AVIF nie zmienia nic.
- 25 000 uszkodzonych plików, z tego 14 600 pod AddressSanitizer i UBSan: bez
  błędów pamięci i wycieków. FFmpeg odrzucił 72 % plików HEIC, NVDEC 38 %.
- `ffmpeg` jako osobny proces się nie nadaje: z siatki HEIC oddaje jeden kafelek.
- Próba nie obejmowała obrotu, profilu kolorów, 10 bitów ani prawdziwego pliku
  z telefonu.

Cały folder, czyli wiele zdjęć naraz w tle (48 zdjęć 12 Mpx, jedno zdjęcie na
rdzeń):

| Plik, ile naraz | Rdzenie | Karta |
| --- | --- | --- |
| 1,5 MB, 2 naraz | 8 zdjęć/s, 246 ms procesora na zdjęcie | 20 zdjęć/s, 72 ms |
| 1,5 MB, 4 naraz | 16 zdjęć/s, 253 ms | 35 zdjęć/s, 74 ms |
| 0,3 MB, 4 naraz | 34 zdjęcia/s, 117 ms | 37 zdjęć/s, 74 ms |

Wniosek: oglądane zdjęcie przez FFmpeg na rdzeniach, bo działa tak samo na AMD
i Intelu, a libheif zostaje dla wszystkiego, co nietypowe. Karta ma sens przy
miniaturach w tle, bo zostawia rdzenie wolne, ale najpierw trzeba umieć
wykryć uszkodzony plik. Zdjęcia z telefonu zwykle mają w środku małą
miniaturę, z której libvips korzysta, więc zysk w prawdziwym folderze trzeba
dopiero zmierzyć.

AVIF przyspieszył bez zmian w programie: z pakietem `libheif-plugin-dav1d`
libheif sam wybiera szybszy dekoder. 12 Mpx: 107 ms zamiast 250 ms, miniatura
113 ms zamiast 255 ms, piksele identyczne. Instalator proponuje go na Ubuntu
i Debianie.

## Bez karty NVIDIA (AMD, Intel, grafika zintegrowana)

- Zdjęcia rysuje ten sam kod OpenGL. Testy rysowania przechodzą na sterowniku
  Mesa, z którego korzystają AMD i Intel (tu bez karty, `llvmpipe`).
- JPEG dekodują wszystkie rdzenie. Program nie wymaga AVX: szybszą funkcję
  AVX2 włącza po sprawdzeniu procesora.
- Filmy dekoduje VA-API. Od GStreamera 1.24 te dekodery (H.264, HEVC, VP8,
  VP9, AV1, MPEG-2) mają pierwszeństwo przed procesorem. Potrzebny jest
  sterownik: `mesa-va-drivers` (AMD) albo `intel-media-va-driver` (Intel) na
  Ubuntu i Debianie, `intel-media-driver` na Arch (dla AMD wystarcza `mesa`).
- Na prawdziwej karcie AMD i Intel program nie był uruchamiany.
