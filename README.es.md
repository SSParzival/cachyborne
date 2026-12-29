# Cachyborne 0.8.8 — Midnight para CachyOS

**Español** · [English](README.md)

Bloodborne nativo en Linux x86-64, basado en bbport estable 0.7. El código del
juego se ejecuta en la CPU; el runtime C implementa servicios de PS4 y el renderer
C++ traduce comandos y shaders a Vulkan. Midnight es la interfaz GTK4/Libadwaita.
Necesitas tu dump descifrado de Bloodborne **1.09**, con la actualización y el DLC
combinados. No se distribuyen el juego, partidas ni binarios propietarios de AMD.

Esta versión revisa los ports comunitarios y añade protección de memoria también
en copias/clears GPU, tablas SRT nulas sin señales por draw, motion vectors finitos,
assets de **AMD FSR 4.1.2** y dos iconos propios con los colores de Sweet Purple.
El writeback conserva todos los mips residentes y su relleno; los hooks corrigen
el tiempo de partículas a altos FPS y los eventos online sin datos.
Los menús del port funcionan en español e inglés; las voces son independientes.

La [auditoría de convergencia del 01-11-2026](docs/CONVERGENCE_AUDIT_2026-11-01.md)
añade validación DCX paralela con memoria acotada, corrección periódica de afinidad
de hilos de bibliotecas, caducidad del staging del host y publicación inmediata
de las finalizaciones Vulkan. Completa el catálogo español actual y los errores
de preparación de Midnight. Se validaron 26 pruebas C++, 239 pruebas Python y
FSR FP8 nativo en la RX 9070 XT; el informe detalla las pruebas de físicas y
viajes entre lámparas que siguen pendientes.

La [auditoría consolidada de seguimiento](docs/CONVERGENCE_AUDIT_FINAL.md)
documenta el hook nativo libdeflate comparado con el guest original, sombras de
contacto y PCSS opcionales, HUD de latencia de software (`BB_LATENCY_HUD=1`) y
herramientas de trayectorias y viajes repetidos sobre copias del guardado. Las
opciones «Sombras de contacto» y «Sombras direccionales suaves (PCSS)» están en
Midnight; `BB_CONTACT_SHADOWS=1` y `BB_PCSS=1` permiten activarlas por entorno.
Ambas empiezan desactivadas. El HUD no mide la presentación física en
pantalla. La equivalencia Havok completa, POM y las salas Lantern siguen sin
certificación; el informe detalla el trabajo pendiente.

[Notas de versión](docs/RELEASE_0.8.8.md) ·
[Validación y límites](docs/VALIDATION_0.8.3.md) ·
[Auditoría de forks](docs/COMMUNITY_AUDIT_0.8.3.md) ·
[Auditoría de rendimiento en forks](docs/FORK_PERFORMANCE_AUDIT_2026-11-21.md)

## Perfil de este PC

| Componente | Configuración |
| --- | --- |
| GPU | Radeon RX 9070 XT, RDNA4/GFX1201, Mesa RADV |
| CPU | i5-14600KF; P-Cores 0–11, E-Cores 12–19, verificados en este equipo |
| RAM | 16 GB; assets/cachés en disco, sin precarga completa en tmpfs |
| Imagen | FSR 4.1 Native AA (1×); escena y salida 2560×1440 |
| Modelo | Automático por capacidades Vulkan; FP8 nativo en este equipo |
| Calidad | Texturas full, GT-VBAO (SSAO activado), bloom y RCAS 0.35; sombras dinámicas, de contacto y PCSS desactivadas |
| Presentación | Mailbox, VRR activado, objetivo 90 FPS base con generación de cuadros FSR 3.1 2× (180 FPS objetivo) |
| Caché | Purga automática de generaciones previas, ramdisk obsoleto y cachés de shaders/Mesa al aplicar una configuración nueva |
| Compilación | Clang, instrucciones nativas, ThinLTO y mold |

El perfil predeterminado apunta a **90 FPS base** con **generación de cuadros FSR 3.1 2× (180 FPS objetivo)**, **VRR activado** y **sombras dinámicas y de alta calidad desactivadas** (`effect_dynamic_shadows=0`, `contact_shadows=0`, `pcss=0`); la estabilidad se mide en juego.
SMAA queda seleccionado y se ejecuta sin escalador; FSR utiliza antialiasing temporal.
Aberración cromática, motion blur y DoF quedan desactivados. El predeterminado
`preset=0` significa **Native AA (1×)**; `preset=1` selecciona Quality (1,5×).
Al aplicar una configuración distinta, la preparación elimina automáticamente la
generación anterior, cualquier staging obsoleto en `/dev/shm` y los cachés de
shaders/Mesa previos sin tocar `savedata/`. Consulta la
[auditoría de rendimiento en forks (2026-11-21)](docs/FORK_PERFORMANCE_AUDIT_2026-11-21.md).
Los heaps gráficos dimensionados por resolución usan un pool guest de 5936 MiB
a 1440p nativo. Los datos usados por CPU conservan caché; los recursos y mirrors
GPU usan VRAM. Se comprueba el presupuesto GTT local antes de preparar y lanzar.
El audio usa reloj monotónico, cola SDL precargada y P-Cores. Activa
`BB_AUDIO_STATS=1` para medir vaciados de cola en hardware.

90 FPS base (180 FPS con FG 2×) es un objetivo, no una garantía por escena. La numeración de CPU
no es universal: revisa las máscaras al cambiar de máquina. Los hilos principales,
físicas, audio y render usan P-Cores; compilación/descompresión nombradas usan
E-Cores, respetando el cpuset permitido.

El perfil de 60 FPS usa cadencia estable, margen de sueño adaptativo y workers
que duermen cuando están ociosos. La [auditoría de BBHost](docs/BBHOST_0.2.24_AUDIT.md)
registra tres barridos de cámara de 120 segundos en Mensis, Viejo Yharnam y
Bosque Prohibido, cada uno con 7.200 frames y p99 de 16,71 ms. Una comparación
A–B–B–A en Catedral redujo el tiempo CPU un 12,5% con esta política. Son escenas
y binarios concretos. Una compilación anterior también pasó un barrido de
600 segundos en Mensis sobre monitor físico 1440p con audio USB: 36.000 frames,
59,993 FPS, p99 16,72 ms y peor 16,95 ms.

La compilación del 6 de noviembre pasó 120 segundos en Mensis sobre el monitor
físico con audio USB: 7.200 frames, 59,995 FPS, p99 16,71 ms y peor 16,98 ms.
Otra ventana de 120 segundos con movimientos cortos en el Sueño del Cazador,
headless y con telemetría, dio 59,992 FPS, p99 16,71 ms y peor 16,86 ms.
Incluye enumeración nativa de IDs de parámetros y correcciones de propiedad
y publicación de caché; pasan 123 pruebas C++ retail sin omisiones y 333 Python.
El [seguimiento](docs/BBHOST_FOLLOWUP_2026-11-06.json) conserva hashes y límites.
El [prefijo nativo de plugins](docs/BBHOST_PLUGIN_HOST_V1_AUDIT.json) implementa
los 12 servicios de la API 1 y pasa pruebas de DSO, HLE real, ASan/UBSan y TSan.
Un adaptador de prueba verificó sus fases en el juego real; la activación desde
el lanzamiento normal y los servicios restantes de la API 16 siguen pendientes.
Siguen pendientes otras situaciones de juego, la integración completa de BBHost
y la release final.

## Instalar y preparar

```sh
git submodule update --init --recursive && ./cachyborne-install.sh
```

El instalador instala con pacman y sudo solo las dependencias que faltan (un
proveedor como `zlib-ng-compat` cubre `zlib`), compila y enlaza `cachyborne-setup`,
`cachyborne-launch` y `cachyborne-gui` en `~/.local/bin`, junto con el menú y los
accesos directos. Con dependencias ya instaladas usa `--user`; con una compilación
lista, `--user --skip-build`. Conserva este checkout y `out/`: los enlaces apuntan
aquí. Si el instalador falla, los comandos no quedan instalados; corrige el error
indicado y vuelve a ejecutarlo.

```sh
cachyborne-setup /ruta/al/app0 --performance-profile 90
cachyborne-launch --dry-run
cachyborne-launch
```

Si `~/.local/bin` no está en PATH (fish: `fish_add_path ~/.local/bin`), ejecuta
`./cachyborne-setup.sh`, `./cachyborne-launch.sh` y `./cachyborne-gui` desde el checkout.

La preparación valida identidad del ejecutable y archivos DCX, enlaza módulos y
parches, aplica mods en una vista separada y publica una generación solamente al
terminar. Un fallo conserva la generación anterior. Preparar no modifica el dump.
El lanzamiento normal consume el perfil preparado, sin reinstalar ni recompilar.
Repite la preparación después de cambiar ajustes, mods, parches o contenido.

## FSR 4.1.2 en Linux

```sh
# Extracción opcional: requiere herramientas MinGW/SPIR-V y un Proton utilizable.
bash tools/fetch_fsr412_assets.sh
cachyborne-setup /ruta/al/app0 --performance-profile 90
```

El helper descarga la DLL oficial **4.1.2.4555 del SDK 2.4.0**, verifica SHA-256 y
genera shaders/modelos locales en `local/data/fsr4_412` dentro del checkout (o XDG).
La DLL se usa durante la extracción; el juego ejecuta el modelo directamente en
Vulkan. La clave interna `fsr411` se conserva por compatibilidad. Si faltan assets
válidos, se informa y se prepara FSR3 como alternativa.

La comparación sintética a 1440p coincide byte a byte con la DLL en la prueba de
tres frames. Se detectaron diferencias en dos combinaciones 4K/ultrawide: esos
modos siguen siendo experimentales. No se afirma equivalencia universal ni una
ganancia de FPS por actualizar el SDK. [Detalles y otros escaladores](docs/upscaler.md).

## Ajustes, idiomas y contenido

Abre `cachyborne-gui`, guarda y prepara antes de jugar. Midnight reúne gráficos,
rendimiento, controles y bindings, mods/parches, multijugador, trofeos y diagnóstico.
Los iconos distinguen juego y configuración y se instalan sin descargar artwork.

El perfil recomendado usa textos españoles y voces inglesas. La selección de
voces redirige bancos existentes y audio de cinemáticas cuando hay una pista
compatible; conserva el original si no existe alternativa. El menú propio del
port tiene su selección español/inglés. No cambia los archivos del dump.

La selección de mods, parches, guardados y servidores se conserva al aplicar el
perfil recomendado. Los cambios de mods pueden generar una copia de guardados.
No confundas el co-op BBSC existente con el protocolo room de Lantern: no son
intercambiables. Los controles experimentales solo aparecen cuando tienen backend.

[Configuración](docs/CONFIGURATION.md) · [CachyOS y memoria](docs/CACHYOS.md) ·
[Mods](docs/MODS.md) · [Multijugador](docs/BBSC.md) ·
[Variables avanzadas](docs/ENVIRONMENT.md)

## Actualizar y comprobar

```sh
git pull --ff-only && git submodule update --init --recursive
bash scripts/check-all.sh && ./cachyborne-install.sh --user --skip-build
cachyborne-setup /ruta/al/app0
```

`check-all.sh` compila el runtime y los tests GPU, ejecuta CTest/Python y comprueba
SPIR-V y Vulkan real. `build.sh` aplica los parches versionados del submódulo FSR;
no dependas de cambios locales sin registrar en terceros. Los assets AMD y los
cachés generados no se suben a Git.

Para investigar un fallo puedes activar la espera de diagnóstico en Midnight y
usar `bash tools/debug_attach.sh PID`. El helper guarda un informe privado y se
desconecta sin terminar el proceso por defecto. La suite y los smoke tests no
sustituyen recorridos prolongados, pruebas de jefes o validación de todos los mods.

[Arquitectura](RESEARCH_AND_ARCHITECTURE.md) · [Trabajo pendiente](docs/ROADMAP.md)

## Licencia

La compilación de Cachyborne incluye adaptaciones de BBHOST bajo GPL-3.0-or-later;
consulta [NOTICE](NOTICE), el [texto GPLv3](LICENSES/GPL-3.0-or-later.txt) y el
[inventario de atribuciones](docs/BBHOST_LICENSE_AUDIT.json). El código original
de bbport conserva su permiso GPL-2.0-or-later en [LICENSE](LICENSE).
Los componentes de terceros conservan sus propias licencias.
