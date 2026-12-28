# Auditoría, Optimizaciones y Esquema de Testeo (Intel i5-14600KF + AMD RX 9070 XT RADV / CachyOS)

Registro técnico de la comparación entre **Cachyborne**, `droogie/bbhost` (hasta `v0.3.1`), `Awakenchan/LanternEngine` (hasta `v0.9.44-beta1`) y `deadinside28/bloodborne_pc` (`0.8-pre1`), los cambios aplicados en el repositorio, su verificación automatizada y los pasos pendientes que requieren una sesión de juego en vivo.

## Hardware objetivo

- **CPU:** Intel Core i5-14600KF (6 P-cores / 12 hilos `0-11`, 8 E-cores / 8 hilos `12-19`).
- **GPU:** AMD Radeon RX 9070 XT (Navi 48, RDNA 4 / GFX1201, 16 GB VRAM, Mesa RADV con SAM/ReBAR y FP8).
- **RAM:** 16 GB del sistema (perfil `16gb` con assets/cachés en disco, sin precarga completa a tmpfs).
- **SO / Toolchain:** CachyOS / Arch Linux, Clang + `-march=native` + ThinLTO + `mold`.

## Comparación de forks y selección aplicada

| Origen | Hallazgo / versión revisada | Decisión en Cachyborne |
| --- | --- | --- |
| `droogie/bbhost` `v0.2.35..v0.3.1` | Cierre limpio ante `SIGTERM`/`SIGHUP` conservando guardado en curso y caché de shaders; limpieza de `.tmp` huérfanos de caché de shaders; corrección de vibración en `bbhost` (verificado en código: `src/runtime_pad.c` ya usa el orden oficial `largeMotor`/`smallMotor` de Orbis SDK y rechaza `scePadOpen` duplicado). | Integrado cierre limpio ante `SIGTERM`/`SIGHUP`, espera acotada de guardados montados y `BlobStore::Flush()` en cierre de ventana y terminación externa; limpieza automática de `*.tmp` regulares huérfanos en `BlobStore::Open()`. |
| `Awakenchan/LanternEngine` `v0.9.43..v0.9.44-beta1` | Priorización de personajes en slots de motion vectors; guarda contra bloqueos prolongados de AMD Anti-Lag 2; menor contención al abrir archivos en paralelo. | Integrada reserva del 25 % superior de capacidad de vértices y parámetros en `Motion::History` / `ObjectMotion` para esqueletos de personajes (`BufferRole::Skeleton`); circuito `AntiLagStallGuard` en `LowLatency`; `pthread_rwlock_t` separado para la tabla de montajes en `src/runtime_file.c`. |
| `deadinside28/bloodborne_pc` `0.8-pre1` | Contadores de frame congelados cuando `BB_UPSCALER=none`; clamping de rangos de subrecursos en `TransitSampled`; traductor `v2` + precompilación GPL. | Corregido `NoteFrameStart()` independiente de `camera_motion->Enabled()` para mantener activos los presupuestos por cuadro (`BB_PROMOTE_MB_PER_FRAME`); clamping uniforme en `ClampSubresourceRange` / `ClampViewSubresourceRange` para `TransitSampled`, `Image::GetBarriers` e `ImageView`. Traductor `v2` + GPL quedan documentados como siguiente fase por su alcance arquitectónico. |
| Auditoría directa de `src/` y `gpu/` para i5-14600KF + RADV + 16 GB RAM | Fuga de chunks dma-buf/importados en rutas de error de `runtime_memory_commit`; colas RADV `shloN` y varios workers de fondo cayendo en P-cores; asignaciones en heap cada 250 ms en `KeepHybrid()`; `BlobStore::ReadAhead()` sin afinidad E-core y con hasta 16 hilos; `#88 plugin-host-test` sin `SKIP_RETURN_CODE 77`; ausencia de `pytest.ini` en la raíz del repo. | Todos corregidos y cubiertos con tests de regresión. |

## Cambios implementados

### 1. Estabilidad y prevención de fugas/crashes
- **`src/runtime_memory/heap_commit.c` (`runtime_memory_commit`)**: llama a `release_pre_chunks()` tras liberar `write_lock()` en todas las salidas de error tempranas, evitando fugas permanentes de descriptores dma-buf y bloques GPU de 256–320 MiB ante carreras de commit o fallos de `pread`. El hilo de precarga `ahead_main` se nombra `bb:MemAhead` y se fija en E-cores.
- **`src/runtime_quit.h`, `src/runtime_quit.c`, `src/probe.c`, `gpu/shim/bbgpu.cpp`**: manejo async-signal-safe de `SIGTERM` y `SIGHUP` (una segunda señal o señal previa a la ventana termina de inmediato con `128 + sig`). Al cerrar la ventana o recibir terminación externa, el hilo de ventana espera hasta 5 s si existe un guardado montado (`runtime_wait_saves_for_shutdown(5000)`) y ejecuta `BbCache::BlobStore::Instance().Flush()` antes de `_Exit(0)` para no perder shaders compilados en la sesión.
- **`gpu/textures/types.h`, `gpu/textures/image.cpp`, `gpu/textures/image_view.cpp`, `gpu/render/raster_textures.cpp`**: funciones `ClampSubresourceRange` y `ClampViewSubresourceRange` sin desbordamiento de `uint32_t`, aplicadas en `Rasterizer::TransitSampled`, `Image::GetBarriers` (antes de decidir seguimiento parcial y `settled_range`) e `ImageView` (incluyendo `minLod`).
- **`gpu/render/rasterizer.cpp`**: `NoteFrameStart()` se ejecuta en cada pase a buffer de pantalla aunque `camera_motion->Enabled()` sea falso (`BB_UPSCALER=none`), manteniendo operativos los presupuestos por frame de promoción a VRAM y subidas de texturas.
- **`gpu/render/vk_low_latency.h`, `gpu/render/vk_low_latency.cpp`**: circuito `AntiLagStallGuard` que desactiva AMD Anti-Lag 2 para el resto de la sesión si `vkAntiLagUpdateAMD(eInput)` bloquea `>= 100 ms` durante 3 cuadros consecutivos.

### 2. Reducción de CPU/RAM para Intel híbrida (i5-14600KF) + RADV + 16 GB RAM
- **`src/cachy_affinity.h`**: `cachy_mesa_worker()` reconoce la cola de compilación de shaders de baja prioridad de Mesa RADV (`shloN`) además de `disk$N` y `shN`. Los hilos de fondo `bb:Affinity`, `bb:StallWatch`, `bb:MemAhead`, `ImageSpares`, `bbFreeCheck`, `ShadNet:` y `Matching2:` se asignan a E-cores (`12-19`), reservando los P-cores (`0-11`) para simulación, render (`bb:GpuComm`, `bb:DrawRec`, `bb:FrameGen`, `bb:Present`), `cs0` y audio/FMOD.
- **`gpu/shim/bbport_affinity.cpp`**: `KeepHybrid()` corre con prioridad de fondo (`BbThreads::MakeBackground()`) y lee `/proc/self/task/<tid>/comm` con `opendir`/`openat`/`read` sobre búfer de pila sin asignaciones de heap por ciclo de 250 ms.
- **`gpu/render/blob_store.cpp`**: `BlobStore::Open()` limpia ficheros regulares `*.tmp` huérfanos sin tocar directorios ni FIFOs; `BlobStore::ReadAhead()` nombra sus hilos como `bb:PipeCacheIO` (ubicándolos en E-cores) y limita el pool a 8 hilos en lugar de 16 para no sobresuscribir los 8 E-cores.
- **`src/runtime_file.c`**: `mounts_lock` (`pthread_rwlock_t`) desacopla las lecturas concurrentes de la tabla de montajes en `translate()` del mutex `lock` de descriptores, reduciendo contención entre hilos FIOS2 al cargar mapas.

### 3. Calidad visual bajo escalado temporal y generación de cuadros
- **`gpu/upscale/motion_history.h`, `gpu/upscale/vk_object_motion.h`, `gpu/upscale/vk_object_motion.cpp`, `gpu/render/rasterizer.cpp`**: reserva del 25 % superior de capacidad de vértices y de slots de parámetros por cuadro para draws con esqueleto de personaje (`BufferRole::Skeleton`), evitando que escenas densas de follaje o props degraden los vectores de movimiento de enemigos/jugador en FSR 4.1, FSR 3.1 y generación de cuadros 2×.

## Esquema de testeo fijado en el repositorio

Para iterar mejoras futuras sin derivar fuera del repo ni depender de configuración global:

1. **`pytest.ini`** en la raíz fija `testpaths = tests` y excluye `out`, `local`, `CUSA03173`, `third_party`, `gpu/third_party`, `user`, `pgo` y `.git` (evita recoger tests de dependencias FetchContent como `bb_xbyak`).
2. **`scripts/check-all.sh`** ofrece tres modos reproducibles:
   - `bash scripts/check-all.sh --fast`: sintaxis bash, AST de Python, `python3 scripts/env_vars.py --check` y `pytest -v`.
   - `bash scripts/check-all.sh --native`: `bash build.sh --test` (incluyendo `heap-commit-leak-test`), compilación de `cachyborne-tests` + `fsr4-bench`, `ctest --test-dir out/gpu --output-on-failure -L cachyborne`, validación SPIR-V con `spirv-val` y prueba Vulkan `out/bb-probe --vulkan-only`.
   - `bash scripts/check-all.sh` (o `--full`): ejecuta `--fast` y `--native`.
3. **Nuevos tests registrados**:
   - C (en `build.sh --test`): `tests/test_heap_commit_leak.c`, ampliaciones de `tests/test_cachy_affinity.c` y `tests/test_quit.c`.
   - C++ (en `gpu/CMakeLists.txt` → `CACHYBORNE_TEST_TARGETS`): `subresource-clamp-test`, `anti-lag-guard-test`, ampliaciones de `test_hybrid_affinity.cpp`, `test_blob_store.cpp`, `test_motion_history.cpp`, y corrección de `SKIP_RETURN_CODE 77` en `plugin-host-test`.
   - Python (`pytest -v`): `tests/test_testing_scheme.py`.

## Pendientes (requieren sesión real con juego / perfilado en vivo)

1. **Clang LLVM PGO (`-fprofile-generate` / `llvm-profdata` / `-fprofile-use`)**: `build.sh` rechaza GCC PGO por diseño, pero instrumentar Clang PGO con una ruta de Central Yharnam + Catedral + Mensis y recompilar `libbbgpu.so` + `bb-probe` es el mayor salto de CPU pendiente (+10–20 % reportado en `bbport`/`bbhost` en zonas limitadas por CPU).
2. **Medición A/B de `BB_FG_ASYNC=1` en RX 9070 XT (90 FPS → 180 FPS)**: el soporte en cola compute secundaria ya existe en `gpu/upscale/vk_frame_generation.cpp`; conviene medir frametimes p99 y latencia real en Yharnam Central y Pesadilla de Mensis antes de cambiarlo a predeterminado.
3. **Reinicio del escalador tras viaje en lámpara / reaparición**: verificar con capturas si los frames de transición producen artefactos residuales con FSR 4.1.2 FP8 y, de confirmarse, forzar `reset = true` al salir de pantalla de carga.
4. **Traductor `v2` y precompilación GPL (`VK_EXT_graphics_pipeline_library`) de `bbport 0.8-pre1`**: evaluar una vez que `0.8` salga de pre-release `testing`, comparando tiempo de arranque, uso de RAM en 16 GB y p99 de compilación en RADV GFX12.
5. **Validación en juego con dump real (`scripts/verify_native.py` y `tools/bench.sh`)**: ejecutar ruta repetible a 1440p FSR 4.1.2 FP8 + 90 FPS 2× FG midiendo RSS total (<16 GB), temperatura/uso por núcleo P vs E (`perf`/`turbostat`) y p99 frametime.
