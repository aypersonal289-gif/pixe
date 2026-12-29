# MUSICDRAW 0.1 (VST3)

## Obtener el .vst3 para Windows
Opción A (sin instalar nada): sube esta carpeta a un repositorio de GitHub (incluida `.github`),
abre Actions > Windows VST3 y descarga el artefacto MUSICDRAW-VST3.
Opción B: con Visual Studio 2022 (C++) y CMake:

    cmake -B build -A x64
    cmake --build build --config Release

Copia `MUSICDRAW.vst3` a `C:\Program Files\Common Files\VST3` y en FL Studio busca plugins nuevos.

## Uso
1. Ponlo en el canal de la voz y reproduce una vez: la onda se captura (máx. 3 minutos).
2. Elige Dibujar y arrastra en el carril de un efecto. Mover arrastra; su borde derecho redimensiona.
3. "Arrastrar al DAW" genera un WAV desde el compás 1 (con la reproducción parada).

## Limitaciones de esta versión
- Reverse invierte el audio anterior a la región.
- Sin MIDI, bucle ni previsualización propia; usa el transporte del DAW.
- Sin presets de fábrica; zoom solo horizontal.
- Cambios de tempo a mitad de canción desalinean la onda capturada.
