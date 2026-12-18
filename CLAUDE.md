# CLAUDE.md

Sutge-Render: renderer UPnP AV nativo en C++20 (HTTP → FFmpeg → ALSA `hw:`),
pensado para sustituir a `gmrender-audirvana` como renderer de Audirvāna.

## Sistema donde corre

- Raspberry Pi 4 (1 GB), DietPi sobre Debian 13 (Trixie), 64 bits.
- DAC Topping E30 II Lite, `hw:CARD=Lite,DEV=0`: PCM hasta 768 kHz y DSD nativo
  `DSD_U32_BE` hasta DSD512 (705,6 kHz en palabras). Mezclador ALSA `E30 II Lite`, índice 0.
- Servicio `sutge-render` (unidad en `packaging/systemd/`, instalada con
  `packaging/install-service.sh`): binario `/usr/local/bin/sutge-play`, cuenta
  `sutge-render` (grupo `audio`), ajustes en `/var/lib/sutge-render/settings.conf`.
  Sin interfaz web (retirada en 0.3.0): los ajustes se cambian editando ese
  archivo; se releen en cada Play, salvo el nombre (reiniciar el servicio).
- `gmrender-audirvana` (repo `~/gmrender-audirvana`, servicio del mismo nombre)
  queda instalado como reserva. **Solo un renderer puede usar el DAC a la vez.**
- Trabajo como `dietpi` (grupo `audio`); `sudo` sin contraseña. Registro:
  `sudo journalctl -u sutge-render`.

## Repositorio

- `main` es la rama de desarrollo. Las versiones usan además una rama
  `release/vX.Y.Z` y una etiqueta `vX.Y.Z`; en esas ramas la CI comprueba
  también que el renderer sirve su descripción UPnP, la versión y ASan/UBSan.
- Compilar y probar:
  ```sh
  cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
  cmake --build build --parallel 2
  ctest --test-dir build --output-on-failure
  ```
  Los tests de ALSA usan un sumidero de archivo y un plugin de mezclador de
  pruebas (`tests/mixer_control.cpp`), nunca el DAC.
- Versión en `CMakeLists.txt`; notas de versión en `docs/releases/`.

## Lo que Audirvāna hace (observado en esta Pi, 2026-12-18)

- Usa `SetAVTransportURI`, `SetNextAVTransportURI`, `Play`, `Pause`, `Stop`,
  `GetPositionInfo` (~1 por segundo), `GetTransportInfo`, `GetMediaInfo`,
  volumen/mute y `GetVolumeDBRange`, y se suscribe a los eventos.
- Tras cada Stop y antes de cada pista deja cargado `audioTest.pcm`
  (`audio/L16`) sin reproducirlo: hay que aceptarlo sin error.
- Envía PCM como `audio/wav` (p. ej. 352,8 kHz/32 bits) y DSD como `audio/dff`
  (DSD64 y, con upsampling, DSD512).
- Sirve un flujo a la vez y casi al ritmo de reproducción: cada pista termina
  de descargarse ~1 s antes de sonar la siguiente.

## Reglas

1. **Bit-perfect.** Nada de conversiones de formato, dither, mezcla ni efectos.
   Solo `hw:`; nunca `plughw:`, `default`, dmix ni PulseAudio/PipeWire.
2. **Sin remuestreo.** Frecuencia y profundidad de origen; DSD nativo sin
   conversión a PCM.
3. **Sin volumen por software.** Solo el mezclador ALSA del DAC.
4. **No tocar los servicios en marcha sin preguntar**, salvo autorización
   expresa para la tarea en curso.
