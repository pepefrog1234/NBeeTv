# NBeeTV

[繁體中文](README.md) · [简体中文](README.zh-CN.md) · [日本語](README.ja.md) · **Español** · [English](README.en.md)

NBeeTV permite enviar y recibir imágenes en color por la conexión de audio de un equipo de radioaficionado. También puedes transmitir voz junto con las imágenes. En onda corta (HF) con SSB puedes enviar una imagen pequeña cada 0,67 segundos o una foto de 288×216 que aparece por etapas a lo largo de 10 segundos. En FM de VHF o UHF puedes enviar una imagen de 192×144 aproximadamente cada segundo. La fuente puede ser una cámara, un vídeo o una secuencia de imágenes.

[Descargar la aplicación y las herramientas de línea de comandos](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [Novedades de v0.5.4](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.5.4)

![NBeeTV en recepción en macOS. Se ven la imagen recibida, la cascada y el historial de imágenes.](docs/images/app-receiving.es.png)

Una red neuronal convierte cada imagen en una serie de valores que se transmiten en las portadoras OFDM. El receptor usa el modelo correspondiente para reconstruir la imagen. La relación señal/ruido y el estado de sincronización que aparecen en pantalla permiten comparar su calidad con las condiciones de recepción.

## Descarga e instalación

La versión oficial incluye los modelos de imagen y el códec de voz RADE. Elige el archivo adecuado para tu sistema y procesador. Para los Mac con chip de Apple y los equipos Windows con procesador Arm, elige `arm64`. Para Intel o AMD, elige `x86_64`.

| Plataforma | Terminación del nombre del archivo | Cómo empezar |
| --- | --- | --- |
| macOS 14 o posterior | `-macos-arm64-app.zip` o `-macos-x86_64-app.zip` | Descomprime el archivo y arrastra `NBTV.app` a Aplicaciones. La aplicación está notarizada por Apple. |
| Windows 10/11 x64 o Windows 11 Arm64 | `-windows-x86_64.zip` o `-windows-arm64.zip` | Extrae primero todo el ZIP y abre el `nbtv-gui.exe` extraído (no lo abras desde dentro del archivo ZIP). Deja `models/` junto al ejecutable. Se incluyen las herramientas de línea de comandos y FFmpeg. |
| Linux x86_64 o arm64 | `-linux-x86_64.tar.gz` o `-linux-arm64.tar.gz` | Descomprime el archivo y ejecuta `./nbtv-gui`. Deja `models/` junto al ejecutable. La interfaz gráfica requiere glibc 2.35 o posterior. Para leer o escribir vídeos, instala FFmpeg. |
| macOS 11 o posterior, solo línea de comandos | `-macos-arm64.tar.gz` o `-macos-x86_64.tar.gz` | Descomprime el archivo y ejecuta las herramientas desde Terminal. |

Para actualizar desde v0.3.1, descarga el paquete manualmente una vez. A partir de v0.4.0, la aplicación avisa cuando hay una nueva versión oficial. Si aceptas, la descarga, comprueba su SHA-256 y espera a que termine la recepción o transmisión en curso antes de reiniciarse.

Si el menú de modos de la aplicación de escritorio para Windows o Linux no se abre y muestra «No hay modos disponibles», falta la carpeta `models/` junto al programa. Extrae por completo el archivo descargado y abre la aplicación desde la carpeta extraída.

## Primera recepción y transmisión

1. **Conecta el audio del equipo.** Introduce tu indicativo en los ajustes. En «Audio», elige como entrada el dispositivo que recibe el sonido de la radio y como salida el que lo envía al equipo. En macOS, concede permiso de acceso al micrófono la primera vez que recibas. En HF, usa banda lateral superior (USB) o el modo de datos correspondiente. Ajusta el filtro para que deje pasar de 352 a 2648 Hz, desactiva la compresión de voz y la reducción de ruido y ajusta el nivel de transmisión para que no actúe el ALC.
2. **Recibe una imagen.** En la ventana principal, elige un modo de HF o FM en «Modo de transmisión y recepción». El receptor identifica automáticamente el modo de la otra estación dentro de esa familia. Las imágenes aparecen en la vista principal y en «Recibidas».
3. **Configura el PTT.** Si usas el VOX del equipo, selecciona «Sin control (VOX)». También puedes usar las líneas RTS/DTR del puerto serie, enviar órdenes CAT con Hamlib o conectarte a un servicio `rigctld` que ya esté en marcha. Con CAT, pulsa «Probar PTT por CAT» y comprueba que el equipo pase brevemente a transmisión y vuelva a recepción.
4. **Transmite una imagen.** A la derecha, elige «Cámara», «Video» o «Imágenes». Comprueba la vista previa y pulsa «Transmitir». Al enviar una secuencia, la aplicación prepara la imagen siguiente para mantener la continuidad de la señal. «Lienzo» permite añadir texto que se ajusta al ancho de la imagen y «TX programada» permite programar la hora de emisión.

Para guardar varias imágenes, pulsa «Seleccionar» en «Recibidas», marca las que quieras y guárdalas como MP4. Se ordenan por hora de recepción. Puedes elegir por separado si quieres mostrar en pantalla e incluir en el vídeo la relación señal/ruido (SNR) y el nombre del modelo de cada imagen. Ambos datos aparecen en la esquina superior izquierda.

También puedes decodificar grabaciones dentro de la app. Arrastra a la ventana principal un archivo de audio grabado en la tarjeta SD de tu equipo o con un SDR web (WAV, FLAC, MP3, etc.), o pulsa «Decodificar grabación…» sobre el espectro. La app busca en todos los modos de HF y FM y añade las imágenes decodificadas a «Recibidas» con la hora de la grabación. Con «Enviar voz a la vez» activado y la disposición correcta, también decodifica la voz, que puedes guardar como WAV. Sirve cualquier frecuencia de muestreo, incluidas 8 y 12 kHz, sin convertir antes.

## Elegir el modo de transmisión y recepción

Esta opción determina el modo de emisión y la familia de modos que busca el receptor. **Al seleccionar HF, el receptor busca solo los modos 8–14. Al seleccionar FM, busca solo los modos 3–7 y 15.** Puedes cambiar de modo dentro de una familia sin perder la sincronización. Al pasar de HF a FM o viceversa, el receptor inicia una nueva búsqueda. La tabla indica el tamaño y la duración de cada imagen cuando se transmite sin voz.

| Canal | Modo | Imagen | Tiempo por imagen | Uso o diferencia principal |
| --- | --- | --- | --- | --- |
| HF | 14 | 96×72 | 0,67 s | Actualización rápida de una cámara o una secuencia de imágenes. |
| HF | 12 | 96×72 | 1,04 s | Aproximadamente una imagen por segundo, con más detalle que en el modo 14. |
| HF | 11 y 13 | 96×72 | 2,72 s | Tardan lo mismo. La red neuronal del modo 13 es mayor y requiere más cálculo al decodificar. |
| HF | **8** | **192×144** | **5,44 s** | Dos grupos por imagen (2,72 s por grupo). La primera vista previa aparece al recibir el primer grupo. |
| HF | **9** | **288×216** | **10,00 s** | Cuatro grupos por imagen. La primera vista previa aparece al recibir el primer grupo. |
| HF | **10** | **288×216** | **10,88–29,92 s** | De 4 a 11 grupos por imagen, a 2,72 s por grupo. Cada grupo posterior añade detalle a la misma imagen. |
| FM | 3 | 96×72 | 0,67 s | Envío rápido de imágenes pequeñas. |
| FM | 4 | 192×144 | 1,01 s | Una imagen grande aproximadamente cada segundo. Requiere más capacidad de cálculo. |
| FM | 5, 6 y 7 | 192×144 | 2,29, 2,88 y 4,43 s, respectivamente | Tres velocidades. Los modos más lentos pueden conservar más detalle. |
| FM | 15 | 192×144 | 2,72 s | Incluye pilotos. Más abajo se describe una recepción real con un IC-705. |

Ambas estaciones necesitan modelos de imagen compatibles. En los modos 8, 9 y 10, el receptor puede reconstruir la imagen con los grupos que haya recibido. Si se pierden grupos, la calidad disminuye.

## Enviar voz o el diálogo de un vídeo

Activa «Enviar voz a la vez» en ambas estaciones y selecciona la misma disposición de voz. Para enviar el diálogo de un vídeo, elige «Video» como fuente de transmisión y cambia «Fuente de voz» de «Micrófono» a «Audio del vídeo». Al cambiar la fuente de transmisión a «Cámara» o «Imágenes», «Fuente de voz» vuelve sola a «Micrófono».

| Canal y disposición | Fuentes de voz disponibles | Efecto en la imagen |
| --- | --- | --- |
| HF «Superpuesta V1» | Micrófono o audio del vídeo | La potencia nominal de la voz está 2 dB por debajo de la imagen. La imagen conserva su velocidad original y también la pueden recibir las estaciones que solo reciben imágenes. |
| HF «Superpuesta V2» | Micrófono o audio del vídeo | La potencia de la voz está 4,5 dB por debajo de la imagen en el modo 11 y 3 dB por debajo en los demás modos de onda corta. La v0.4.0 usa 3 dB en todos ellos. La imagen conserva su velocidad y también la pueden recibir las estaciones que solo reciben imágenes. |
| Modos de HF 8, 9 y 10 «Separada HF V2» | Micrófono o audio del vídeo | La voz RADE V2 ocupa 360–1220 Hz y la imagen 1335–2611 Hz. Selecciona el mismo modo y la misma disposición en ambas estaciones. Con el modelo ajustado de un grupo, cada imagen tarda 4,896, 4,608 y 4,896 s, respectivamente. Los modelos originales permiten 2 grupos en el modo 8, 4 en el modo 9 y de 4 a 11 en el modo 10; el receptor identifica el modelo por la cabecera de la trama. |
| Modos de HF 11–14 «Separada HF V2» | Micrófono o audio del vídeo | Utiliza los modelos originales de 96×72 con combinación entre tramas; cada imagen tarda 4,896, 1,872, 4,896 y 1,200 s, respectivamente. En macOS, al exportar un vídeo recibido, la voz decodificada se incluye como pista AAC. |
| FM «Estándar» o «Estrecha» | Micrófono o audio del vídeo | La voz RADE V2 y la imagen ocupan bandas distintas. El tiempo por imagen se multiplica por 1,5 o por 1,8, respectivamente, respecto a la tabla anterior. |

Se ha comprobado la transmisión y la recepción con pistas de audio de 8 kHz y 16 kHz. La aplicación atenúa toda la pista de audio del vídeo en 5 dB después del limitador. El indicador muestra el pico a la entrada del codificador, con un máximo de −27 dBFS. En recepción, FARGAN reconstruye la voz a 16 kHz. Este modo resulta adecuado para transmitir diálogos. RADE V2 utiliza una forma de onda experimental, por lo que ambas estaciones deben usar versiones compatibles. En HF con desvanecimiento por multitrayecto, la mezcla puede reducir el número de grupos de imagen recibidos. El receptor de voz también puede pasar por alto la señal de fin de transmisión o detectarla dos veces. [Pruebas de superposición en HF y comparación de potencias](docs/TECHNICAL.md#hf-voice-overlay)

## Resultados de simulación

![Calidad de una misma imagen en tres modos a distintas relaciones señal/ruido en un canal de HF simulado.](docs/images/reception.png)

La primera columna muestra el original. Las demás corresponden a 20, 10, 5 y 0 dB en una simulación de desvanecimiento con dos trayectos. De arriba abajo aparecen los modos 14, 12 y 11. Cada celda muestra la imagen de calidad mediana entre las recibidas. Al debilitarse la señal, los detalles se vuelven borrosos y también pueden perderse imágenes si el receptor pierde la sincronización.

**Grabaciones de radio.** Hay dos conjuntos de datos para comparar con la simulación. Los modos 12, 13 y 14 cuentan con grabaciones KiwiSDR en las bandas de 7 y 14 MHz. En el modo 15, un IC-705 grabó 35 min 30 s en 430,300 MHz (FM-D). Se decodificaron 285 imágenes, de las cuales 262 pasaron la verificación de cabecera. Se desconoce cuántas imágenes se transmitieron en total. [Datos técnicos y comparación con el vídeo original](docs/TECHNICAL.md)

## Recibir una imagen desde la línea de comandos, sin radio

Abre un terminal en macOS o Linux y ejecuta este ejemplo en el directorio donde descomprimiste las herramientas. Descarga la imagen de prueba de 96×72 del proyecto, la transmite tres veces en modo 14 y simula un canal de HF con desvanecimiento por multitrayecto. La semilla fija permite repetir la prueba. Las imágenes decodificadas se guardan en formato PPM en `received/`.

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.5.4/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

Deberías recibir tres imágenes con el indicativo N0CALL. También puedes usar `nbtv-rx` con grabaciones de tu equipo en formato WAV de 12 o 48 kHz. Con `nbtv-sim` puedes medir en pruebas por lotes la tasa de recepción y la calidad de imagen. `nbtv-learned` permite probar el modelo de imagen por separado. Con `nbtv-voice` y `nbtv-duplex` puedes probar el códec de voz y la mezcla de señales a partir de archivos. En la línea de comandos, puedes ajustar la potencia de voz en HF con la opción `--voice-gain` de `nbtv-duplex mux`.

Si tu equipo graba archivos WAV a 8 kHz, como el IC-705, convierte la grabación a 12 kHz con `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav` y pasa `radio-12k.wav` a `nbtv-rx`.

## Desarrollo y documentación

El núcleo está escrito en C++20. Se necesita CMake 3.20 o posterior. Para compilar las herramientas de línea de comandos y ejecutar las pruebas, ejecuta lo siguiente desde la raíz del repositorio.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Para compilar la aplicación de escritorio, activa `NBTV_BUILD_MACOS_APP` en macOS o `NBTV_BUILD_DESKTOP_APP` en Windows o Linux. Para incluir la voz, añade `-DNBTV_VOICE=ON` al configurar CMake.

- [Uso y compilación en macOS](apps/macos/README.md) · [Uso y compilación en Windows y Linux](apps/desktop/README.md)
- [OFDM, simulación de canales y datos de recepción](docs/TECHNICAL.md) · [Modelos, entrenamiento y pesos](tools/learned/README.md)
- [Tarjeta de recepción de BX4ACP](https://nbeetv.yakumo.tw). Puedes subir una grabación de radio para solicitar una tarjeta de recepción con firma digital. [Cómo alojar tu propio sitio de tarjetas](apps/web/README.md)

El código se distribuye bajo la [GNU GPL versión 3](LICENSE). Los modelos de imagen se entrenaron con fotografías de COCO. La licencia de cada fotografía depende de su autor. El módulo de voz emplea rade_c y Opus, con sus respectivas [licencias de terceros](voice/LICENSES/README.md).
