# ps5-native-mac — juegos de PS5 nativos en Apple Silicon

Fork personal de [**error9098x/ps5-native-mac**](https://github.com/error9098x/ps5-native-mac), el framework
experimental que ejecuta juegos de PlayStation 5 de forma nativa en Macs con Apple Silicon. No se emula la CPU: el
ejecutable x86-64 se recompila estáticamente a C, clang lo convierte en dylibs arm64, un loader enlaza los módulos
ELF/PRX, un runtime implementa las librerías del sistema (kernel, VideoOut, Pad, AudioOut, SaveData…) y un backend
Metal traduce los comandos de GPU. Sin Rosetta, sin JIT de CPU, sin emulador y sin Vulkan en tiempo de ejecución.

> [!CAUTION]
> Este repositorio no contiene código, assets, firmware, claves ni librerías del juego. Necesitas tu propia copia,
> extraída de tu consola o de una compra legal. No se da soporte a copias piratas. Es un proyecto de investigación e
> interoperabilidad, no afiliado ni respaldado por Sony Interactive Entertainment ni por los editores. Las marcas
> pertenecen a sus dueños.

> [!NOTE]
> Probado en un **MacBook Air (Mac17,3) con Apple M5**, 10 núcleos de CPU (4 de rendimiento y 6 de eficiencia), GPU de
> 8 núcleos, 16 GB de RAM y pantalla Liquid Retina de 2560×1664, con **macOS 27.2.1**. Se requiere Apple Silicon y
> macOS 26 o posterior; otras configuraciones no están probadas. Los módulos recompilados de un juego grande ocupan
> varios GB (3,7 GB para Sons of Sparta).

![God of War: Sons of Sparta](assets/cyclops.gif)

*Combate contra el jefe, build nativa en un M5 a 1080p interno; los fps se ven en la barra de título.*

## Estado

| Juego | Motor | Estado |
|---|---|---|
| God of War: Sons of Sparta (PPSA28997) | Unity IL2CPP, 2D | De principio a fin. **60 fps con la máquina fría, sin bajones**, con render interno 1080p. Audio y vibración de DualShock 4 funcionan. Queda un fallo conocido en la transición muerte→respawn (pantalla negra), documentado en las notas. |
| Silent Hill: The Short Message (PPSA10112) | Unreal Engine 4.27 | Arranca y renderiza en juego, pero a pocos fps. En progreso. |

## Rendimiento en este equipo

MacBook Air (Mac17,3) con Apple M5: 10 núcleos de CPU (4 de rendimiento y 6 de eficiencia), GPU de 8 núcleos,
16 GB de RAM, pantalla Liquid Retina de 2560×1664 y macOS 27.2.1.

| Juego | Ajuste | Rendimiento |
|---|---|---|
| God of War: Sons of Sparta | Render interno 1080p (`SOS_SCALE=0.5`) | **60 fps con la máquina fría, sin bajones** (59,9–60,0 en el contador de la ventana) |

Sesión de referencia: ~9,8 GB de footprint del juego en 16 GB de RAM y 0 FATAL tras más de 1,5 h. El MacBook Air no
tiene ventilador, así que el rendimiento sostenido depende del estado térmico: en frío mantiene los 60 fps.

## Cómo funciona

1. `recompc` (`recomp/`) traduce x86-64 a C, con SSE/AVX/MMX/x87 y landing pads de excepciones C++.
2. `ps5link` y el loader (`loader/`) aplican relocaciones, resuelven imports por NID, TLS y el orden de módulos.
3. El runtime (`runtime/`) implementa las librerías SCE, la memoria del invitado y el puente invitado/nativo.
4. El backend Metal (`gfx/metal/`) procesa PM4, gestiona recursos y render targets, y emite los draws.
5. `anyps5-shaderc` (`gfx/shaderc/`) convierte shaders GCN/RDNA a SPIR-V, MSL y `.metallib`.

Más detalle en [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## Requisitos

- Mac con Apple Silicon, macOS 26 o posterior, y Xcode con el toolchain de Metal (`xcodebuild -downloadComponent MetalToolchain`).
- CMake 3.20+, Ninja, Python 3 y zlib. Capstone se descarga al compilar `recomp`.
- Para `gfx/metal`: un checkout de [AnyPS5](https://github.com/boykopovar/AnyPS5) (`-DANYPS5_ROOT`) y
  SPIRV-Headers/SPIRV-Tools.
- Una copia del juego extraída por ti. [pkg-to-anyps5](https://github.com/awake-devel/pkg-to-anyps5) (GPL-3.0) es una
  opción para paquetes propios; este repositorio no descifra nada.

## Compilación

Cada componente tiene su propio proyecto CMake. El flujo completo está en
[loader/docs/LAUNCHER.md](loader/docs/LAUNCHER.md); en resumen (rutas de ejemplo):

```sh
cmake -S recomp -B recomp/build -G Ninja && cmake --build recomp/build
(cd runtime && python3 prx/tools/gen_ninja.py && ninja -f build/prx/build.ninja macoslib)
cmake -S gfx/shaderc -B gfx/build/shaderc -G Ninja && cmake --build gfx/build/shaderc
cmake -S gfx/metal -B gfx/build/metal -G Ninja -DANYPS5_ROOT=/ruta/a/AnyPS5 \
      -DANYPS5_SPIRV_HEADERS_INCLUDE=/ruta/a/spirv-headers/include && cmake --build gfx/build/metal
cmake -S loader -B loader/build/native -G Ninja -DLDR_RECOMPC=$PWD/recomp/build/recompc \
      -DLDR_RECOMP_RUNTIME=$PWD/recomp/runtime -DLDR_PRX_ARCHIVE=$PWD/runtime/build/prx/macos/libruntime_prx.a \
      '-DLDR_GFX_ARCHIVES=<libanyps5_metal_driver.a>;<libanyps5_metal.a>;<libanyps5_metal_core.a>'
ninja -C loader/build/native shtsm-native ps5link ldr-import-report
```

Añade `-DLDR_SOS_STUBS=ON` al configurar el loader para Sons of Sparta. Para recompilar el juego usa
`loader/tools/ldr/link_game.py` (los flags tras `--` van a `ps5link`). Los módulos IL2CPP grandes se compilan por
fragmentos con `./sos-compilar-grandes.sh`, incluido en este fork.

## Ejecución

```sh
./sos-arrancar.sh          # prueba de 5 min con pulsaciones automáticas de X
./sos-arrancar.sh jugar    # sesión real, sin entradas automáticas (hasta 4 h)
```

El script prepara `~/ps5-run/runtime.cfg`, los kernels de Metal, el manifiesto de shaders y el compilador en vivo, y
llama a `scripts/sos-boot.sh`. Los logs quedan en `~/ps5-run/bench/<etiqueta>-<fecha>/`. Variables útiles:

- `GAME=` carpeta del juego; `SOS_SCALE=0.5` (1080p interno) o `0.33` (≈720p, puede romper la composición).
- `SHOTS=0` sin capturas periódicas; `MANUAL=1` sin entradas automáticas.
- `APS5_LIVE_SHADERS=1` compila en segundo plano los shaders que falten; `APS5_FP_EXACT=1` vuelve al camino FP exacto.
- `APS5_AUDIO_DEBUG=1`, `APS5_TRACE_THREADS=1` y `APS5_TRACE_FLIP=1` para diagnóstico.

## Mejoras de este fork

Todo está documentado en [docs/notes/sons-of-sparta-bringup.md](docs/notes/sons-of-sparta-bringup.md):

- **Crash de ~24 min resuelto** (sección 17). El unwinder aplica `DW_CFA_GNU_args_size` antes de entrar en un landing
  pad; `ps5link`/`recompc` ahora comprueban `rsp + 8 + N` en los call sites con argumentos en pila. Validado con
  0 FATAL durante más de 1,5 h.
- **`GX-FP-NATIVE-AH0`** (sección 16). FP nativo ARM con `FPCR.AH=0` por defecto: elimina los helpers `xf_*` que
  hacían perder granos al mezclador de FMOD. `APS5_FP_EXACT=1` sigue disponible como camino exacto.
- **QoS de hilos** (sección 16). Las prioridades de `scePthreadCreate`/`scePthreadSetprio` se traducen a QoS de macOS;
  el hilo del título y el mezclador van por delante de los workers bajo carga.
- **Audio estable** (sección 16). Colchón de 80 ms (`APS5_AUDIO_CUSHION_MS`), limitador estéreo con lookahead de 2 ms
  y techo 0,95, y promoción del hilo mezclador en el primer push.
- **Vibración sin crash al salir** (`GX-PAD-RUMBLE`). Los motores CoreHaptics ya no se liberan desde sus propios
  callbacks; el singleton sobrevive al teardown.
- **Arranque y compilación**. `sos-arrancar.sh` y `sos-compilar-grandes.sh` cubren el flujo que el proyecto original
  dejaba fuera (el scheduler de shards no estaba publicado).

## Estructura

| Ruta | Contenido |
|---|---|
| `recomp/` | `recompc`, el lifter x86-64→C y su runtime |
| `loader/` | Parser ELF/PRX, `ps5link`, loader y launcher |
| `runtime/` | Plataforma, puente invitado/nativo y librerías SCE (`prx/`) |
| `gfx/metal/` | Backend Metal (PM4, recursos, draws, presentación) |
| `gfx/shaderc/` | Pipeline de shaders a MSL y `.metallib` |
| `difftest/` | Corpus diferencial de instrucciones y tests TSO |
| `scripts/` | Arranque, recolección de shaders y utilidades |
| `docs/` | Arquitectura, plan y notas de bring-up |

## Documentación

[Arquitectura](docs/ARCHITECTURE.md) · [Plan](docs/PLAN_NATIVE_MAC.md) · [Diseño Metal](gfx/METAL_DESIGN.md) ·
[Puente ABI](runtime/ABI_BRIDGE.md) · [Notas de Sons of Sparta](docs/notes/sons-of-sparta-bringup.md) ·
[Cómo contribuir](AGENTS.md)

## Créditos y licencia

- Proyecto original: [**error9098x/ps5-native-mac**](https://github.com/error9098x/ps5-native-mac). Sin su trabajo este
  fork no existiría; el diseño y la mayor parte del código son suyos.
- El runtime y parte de los gráficos derivan de [AnyPS5](https://github.com/boykopovar/AnyPS5) (GPL-2.0). Otras
  referencias citadas en los headers: shadPS4 y Kyty.
- [pkg-to-anyps5](https://github.com/awake-devel/pkg-to-anyps5) (GPL-3.0) para extraer paquetes propios.
- Licencia GPL-2.0 ([LICENSE](LICENSE)); componentes de terceros y sus licencias en [NOTICE](NOTICE).

Fork mantenido por [Stevenjoelrs](https://github.com/Stevenjoelrs).
