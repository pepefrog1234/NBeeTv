# NBeeTV

**Con solo 3 kHz de ancho de banda en onda corta, el mundo puede oírte y verte.**

[繁體中文](README.md) · [简体中文](README.zh-CN.md) · [日本語](README.ja.md) · **Español** · [English](README.en.md)

NBeeTV es un programa de televisión de banda estrecha (NBTV) para radioaficionados: envía y recibe imágenes en color a través del audio de tu equipo, y además puedes hablar al mismo tiempo. En SSB de onda corta (HF) puede llegar una imagen cada 0,67 segundos como máximo, y en FM de VHF o UHF, una imagen de 192×144 aproximadamente cada segundo. Si quieres una foto nítida, también puede completar una imagen de 288×216 por etapas en 10 segundos. Tiene interfaz gráfica para macOS, Windows y Linux.

[Descargar la última versión](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [Novedades de v0.8.5](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.8.5)

![NBeeTV recibiendo en macOS: la imagen recibida, los datos de la señal, las imágenes recibidas y la cascada de audio](docs/images/app-receiving.es.png)

## Puntos destacados

- **Cuando la señal se debilita, la imagen se vuelve borrosa, pero no desaparece.** Una red neuronal codifica la imagen directamente como valores sobre las portadoras OFDM, sin cuantificación y sin un código de corrección de errores que descarte la imagen entera cuando no se puede decodificar. Cuanto menor es la relación señal/ruido, menos detalle hay, pero normalmente se sigue reconociendo el contenido. Cuando la escena no se mueve, el receptor combina las últimas tramas, lo que da una imagen más clara con señales débiles.
- **Probado con radios reales.** Ocho grabaciones en HF de 7 y 14 MHz, recibidas con SDR web públicos (KiwiSDR) y de 13 minutos en total, dieron 734 imágenes. Dos horas de grabaciones en FM entre un par de equipos, con la estación receptora en movimiento, dieron más de 1200.
- **Rapidez o nitidez, tú eliges.** En HF puede llegar una imagen de 96×72 cada 0,67 segundos, ideal para cámaras y vídeo. Los modos 8, 9 y 10 envían una foto de 192×144 o 288×216 por grupos: el primer grupo ya da una vista previa, cada grupo siguiente añade detalle y, si se pierden algunos, la imagen se reconstruye con los que llegan.
- **Voz e imagen a la vez.** Al marcar «Añadir voz», la voz digital RADE V2 de FreeDV y la imagen comparten un mismo canal de voz, cada una en su parte de la banda. El diálogo de un vídeo también puede ser la fuente de voz. Para hablar sin imágenes, puedes elegir RADE V1 o V2.
- **Decodifica grabaciones directamente (v0.6.0).** Arrastra a la ventana un archivo de audio grabado en la tarjeta SD de tu equipo o con un SDR web y la decodificación empieza. La app detecta el modo de imagen y convierte la frecuencia de muestreo.
- **Todo lo necesario para salir al aire está en la app.** Puedes transmitir desde una cámara, un vídeo o una secuencia de imágenes. «Lienzo» pone tu indicativo en la imagen y «TX programada» fija las horas de emisión. El PTT funciona con el VOX del equipo, las líneas RTS/DTR del puerto serie, órdenes CAT enviadas con Hamlib o un `rigctld` que ya esté en marcha. Con CAT o `rigctld`, si la app se cierra inesperadamente, un proceso vigilante libera el PTT por ti.
- **Tres plataformas, cinco idiomas.** La app para macOS está notarizada por Apple. Windows (x64, Arm64) y Linux (x86_64, arm64) tienen una app de escritorio con la misma disposición, además de las herramientas de línea de comandos. La interfaz está disponible en cinco idiomas: 繁體中文, 简体中文, 日本語, Español, English. La app avisa de las versiones nuevas y, si aceptas, las descarga y comprueba su SHA-256.
- **Totalmente abierto.** El código es GPL-3.0, y los pesos de los modelos de imagen y el código de entrenamiento están en el repositorio.

## Descarga e instalación

En la [página de versiones](https://github.com/pepefrog1234/NBeeTv/releases/latest), elige el archivo según tu sistema operativo y tu procesador: `arm64` para los Mac con chip de Apple y los equipos Windows con procesador Arm, y `x86_64` para Intel o AMD. Los paquetes incluyen los modelos de imagen y el códec de voz RADE.

| Plataforma | Terminación del nombre del archivo | Cómo empezar |
| --- | --- | --- |
| macOS 14 o posterior | `-macos-arm64-app.zip` o `-macos-x86_64-app.zip` | Descomprime el archivo y arrastra `NBTV.app`, notarizada por Apple, a Aplicaciones. |
| Windows 10/11 x64 o Windows 11 Arm64 | `-windows-x86_64.zip` o `-windows-arm64.zip` | Extrae primero todo el ZIP y abre el `nbtv-gui.exe` extraído (no lo abras desde dentro del ZIP). Deja la carpeta `models/` junto al ejecutable. Se incluyen las herramientas de línea de comandos y FFmpeg. |
| Linux x86_64 o arm64 | `-linux-x86_64.tar.gz` o `-linux-arm64.tar.gz` | Descomprime el archivo y ejecuta `./nbtv-gui`. Deja la carpeta `models/` junto al ejecutable. La interfaz gráfica requiere glibc 2.35 o posterior. Para transmitir desde un vídeo, guardar vídeos o decodificar grabaciones que no sean WAV, instala FFmpeg. |
| macOS 11 o posterior, solo línea de comandos | `-macos-arm64.tar.gz` o `-macos-x86_64.tar.gz` | Descomprime el archivo y ejecuta las herramientas desde Terminal. |

- A partir de v0.4.0, la app avisa cuando hay una versión nueva. Si aceptas, la descarga, comprueba su SHA-256 y espera a que no haya ninguna recepción ni transmisión en curso para reiniciarse. Desde versiones anteriores, descarga la nueva manualmente una vez.
- Si el menú de modos de la app para Windows o Linux no se abre y muestra «No hay modos disponibles», la app no encuentra la carpeta `models/` a su lado. Extrae por completo el archivo descargado y abre la app desde la carpeta extraída.

## Primera recepción y transmisión

Al abrir la app por primera vez tras una instalación nueva, el **Asistente de radio** te guía para conectar tu equipo, elegir la entrada y la salida de audio y ajustar el modo de funcionamiento según el modelo. También puedes abrirlo desde **Ajustes**.

1. **Conecta el audio del equipo.** Introduce tu indicativo en «Ajustes». En «Audio», el dispositivo de entrada recibe el sonido de la radio y el de salida lo envía al equipo. En macOS, concede acceso al micrófono la primera vez que recibas. En SSB, [transmite y recibe en banda lateral superior (USB) en todas las bandas](docs/HF-SSB.md), incluidas las de 160, 80 y 40 m. Para datos, selecciona USB-D o DATA-U. Ajusta el filtro para que deje pasar de 352 a 2648 Hz y desactiva la compresión de voz y la reducción de ruido. Ajusta el nivel de transmisión para que no actúe el ALC del equipo. En **Ajustes → Audio** puedes elegir por separado la entrada y la salida de la radio, el micrófono con el que hablas y el altavoz donde escuchas la voz recibida. Elige **Predeterminado del sistema** solo para los dispositivos que deban seguir la configuración de la computadora. [Ver los cuatro dispositivos en Ajustes → Audio](docs/images/audio-settings.es.png).
2. **Recibe primero.** Selecciona la entrada de audio de la radio y pulsa «Imagen» a la derecha. La app reconoce automáticamente las imágenes de HF y FM y la voz RADE V2. Las imágenes aparecen en la vista principal y en «Recibidas».
3. **Configura el PTT.** Si usas el VOX del equipo, elige «Sin control (VOX)». También puedes usar las líneas RTS/DTR del puerto serie, enviar órdenes CAT con Hamlib o conectarte a un `rigctld` que ya esté en marcha. Al pulsar «Probar PTT por CAT», el equipo transmite brevemente y vuelve a recepción.
4. **Transmite una imagen.** A la derecha, elige una cámara, un vídeo o una secuencia de imágenes, comprueba la vista previa y pulsa «Transmitir». Con una secuencia, la app prepara la imagen siguiente por adelantado para que la señal no se corte al cambiar de imagen. «Lienzo» añade texto a la imagen (el texto largo se ajusta solo) y «TX programada» fija la hora de emisión.

**Ajusta el equipo por CAT.** Con VOX o RTS/DTR, el botón CAT queda oculto. Ajusta la frecuencia en el equipo. Para ver el botón, elige CAT por puerto serie o `rigctld` en «Control del PTT». Desactiva «TX programada» y abre «CAT» mientras el equipo esté en recepción. El panel lee el estado del equipo una vez al abrirse. Pulsa «Leer equipo» para actualizarlo. La lectura no envía órdenes de PTT. Introduce la frecuencia en kHz (por ejemplo, `7128,005`) y pulsa la tecla Enter o Return, o haz clic en «Fijar frecuencia». Si el equipo admite USB-D (DATA-U) o FM-D, basta con pulsar el modo deseado para cambiar al instante. Los modos USB y FM convencionales son de solo lectura. La aplicación vuelve a leer el ajuste para verificar cada cambio.

**FLEX-6600 con [SmartSDR for Mac](https://documents.roskosch.de/smartsdr-mac/)** — Activa el servidor Hamlib (rigctld) y elige el Slice en VFO A. En el mismo Mac, usa `127.0.0.1` y el puerto indicado por el servidor (p. ej., `4532`). En «Programs may», elige «Read and tune» para sintonizar o «Read, tune and transmit» si también usas esta conexión para el PTT. Comprueba el Slice que aparece al abrir «CAT». Si cambias de Slice en SmartSDR, pulsa «Leer equipo» para actualizarlo.

Al controlar el PTT mediante un servidor `rigctld` externo, NBeeTV mantiene la misma conexión desde que pulsa el PTT hasta que lo suelta. Si un servidor antiguo cierra la conexión tras responder, NBeeTV puede abrir otra para soltar el PTT al terminar la transmisión. Si se pierde la conexión, la aplicación no vuelve a pulsar el PTT automáticamente. La prueba del PTT por CAT en los ajustes dura medio segundo.

Antes o durante la transmisión se puede elegir una etiqueta de contacto. Los códigos son **1 = CQ, 2 = QSY y 3 = 73**. El 0 indica que no hay etiqueta. Para QSY, introduce la frecuencia de destino en kHz (p. ej., `7128.005`). Para los anuncios y los cambios de frecuencia (QSY) en SSB, usa la frecuencia del dial en USB sin sumar ni restar la frecuencia de audio. Desde la siguiente imagen que se codifique, la etiqueta se repite en cada imagen y grupo HQ hasta que vuelvas a pulsar la etiqueta activa para quitarla, elijas otra o termines la transmisión. El receptor la muestra junto al indicativo.

Puedes guardar una imagen recibida como PNG, o pulsar «Seleccionar» en «Recibidas», marcar varias y guardarlas como MP4 en el orden de recepción. Para la vista principal y para el vídeo puedes elegir por separado si se muestran en la esquina superior izquierda la relación señal/ruido y el nombre del modelo de recepción de cada imagen. Si activas la etiqueta del vídeo, también se muestra la fecha local de recepción de cada imagen (AAAA-MM-DD).

Para vaciar «Recibidas», pulsa «Borrar…» y confirma con «Borrar todo». Se conservan los archivos guardados y las imágenes recibidas mientras el diálogo está abierto.

## Modos de transmisión y recepción

En «Imagen», elige el modo de salida en «Modo de transmisión». El receptor detecta automáticamente los modos 8–14 de HF y 3–7 y 15 de FM. La tabla indica el tamaño y la duración de cada imagen cuando se transmite sin voz.

| Canal | Modo | Imagen | Tiempo por imagen | Uso o diferencia |
| --- | --- | --- | --- | --- |
| HF | 14 | 96×72 | 0,67 s | El más rápido; ideal para una cámara o una secuencia de imágenes. |
| HF | 12 | 96×72 | 1,04 s | Aproximadamente una imagen por segundo, con más detalle que el modo 14. |
| HF | 11 y 13 | 96×72 | 2,72 s | Tardan lo mismo; la red del modo 13 es mayor y requiere más cálculo al decodificar. |
| HF | **8** | **192×144** | **5,44 s** | Se envía en dos grupos (2,72 s cada uno); con el primero ya hay vista previa. |
| HF | **9** | **288×216** | **10,00 s** | Se envía en cuatro grupos; con el primero ya hay vista previa. |
| HF | **10** | **288×216** | **10,88–29,92 s** | De 4 a 11 grupos por imagen (2,72 s cada uno); los grupos posteriores añaden detalle a la misma imagen. |
| FM | 3 | 96×72 | 0,67 s | Envío rápido de imágenes pequeñas. |
| FM | 4 | 192×144 | 1,01 s | Una imagen grande aproximadamente cada segundo; requiere más capacidad de cálculo. |
| FM | 5, 6 y 7 | 192×144 | 2,29, 2,88 y 4,43 s | Tres velocidades; cuanto más lento, más detalle. |
| FM | 15 | 192×144 | 2,72 s | La versión con pilotos; hay un registro de recepción real con un IC-705 (más abajo). |

Ambas estaciones necesitan los mismos modelos de imagen (todos los paquetes los incluyen). En los modos 8, 9 y 10, si se pierden algunos grupos, la imagen se reconstruye igualmente con los recibidos; cuantos más grupos lleguen, más nítida será.

## Voz e imagen a la vez

En la estación transmisora, pulsa «Imagen», marca «Añadir voz» y elige la disposición. Desmarca «Añadir voz» para enviar solo imágenes. Si la fuente de transmisión es un vídeo, puedes cambiar «Fuente de voz» de «Micrófono» a «Audio del vídeo» para enviar también su diálogo. Al cambiar la fuente de transmisión a una cámara o a una secuencia de imágenes, «Fuente de voz» vuelve sola a «Micrófono».

| Canal | Disposición | Reparto de frecuencias | Tiempo por imagen |
| --- | --- | --- | --- |
| Modos de HF 8–14 | «Separada HF V2» | Voz en 360–1220 Hz, imagen en 1335–2611 Hz | Modos 11–14: 4,896, 1,872, 4,896 y 1,200 s, respectivamente; modos 8, 9 y 10: un solo grupo (4,896, 4,608 y 4,896 s) o los grupos múltiples originales |
| FM | «Estándar» o «Estrecha» | La voz y la imagen ocupan cada una su propia banda | 1,5 veces (Estándar) o 1,8 veces (Estrecha) los tiempos de la tabla anterior |

- Estas disposiciones usan RADE V2 de FreeDV para la voz. El receptor reconstruye voz a 16 kHz, adecuada para diálogos. [FreeDV considera estable la forma de onda de RADE V2](https://github.com/freedv/rade_c/blob/28d4483acf7e4926a198b55d4efe1727d1b8dec5/README.md#rade-v2-status). Las dos estaciones deben usar disposiciones de bandas compatibles.
- En macOS, Windows y Linux puedes exportar las imágenes recibidas en formato MP4. Si se decodificó voz durante los intervalos de las imágenes seleccionadas, el vídeo incluye una pista de audio AAC.
- v0.6.0 eliminó «Superpuesta V1» y «Superpuesta V2» para HF, que dieron malos resultados en pruebas reales. Los ajustes que las usaban pasan automáticamente a «Separada HF V2». Si la otra estación todavía transmite con la opción superpuesta de una versión anterior, recibirás la imagen, pero no la voz.

### Pausar las imágenes y seguir hablando

Durante una transmisión manual con «Separada HF V2» y «Micrófono», pulsa «Pausar imagen». La aplicación termina de enviar la imagen actual. En los modos HQ 8–10 solo espera a que termine el grupo en curso (hasta unos 4,9 segundos). Al omitir los grupos restantes se pierde algo de detalle. Pulsa «Reanudar imagen» para enviar la siguiente imagen o «Detener transmisión» para terminar. Esta función no está disponible en FM, con el audio del vídeo ni en transmisiones programadas.

De forma predeterminada, al terminar de enviar la imagen, la voz pasa de la banda separada de 790 Hz a RADE V2 estándar (centro nominal de 1500 Hz). Antes de reanudar las imágenes vuelve a la banda original. NBeeTV mantiene activado el PTT. Con VOX, la continuidad de la transmisión depende del equipo. **La voz se interrumpe brevemente en cada cambio.** Espera a que la otra estación recupere la sincronización antes de hablar. Usen USB en ambas estaciones sin cambiar la frecuencia del dial.

- **NBeeTV v0.8.1 o posterior** — Deja el receptor en «Imagen». Una vez recibida la voz en la banda separada, los cambios se siguen automáticamente tanto en directo como al decodificar una grabación. Si empiezas a escuchar durante la pausa, selecciona «Solo voz V2».
- **Otros programas** — Elige RADE V2 estándar (**RADEV2** en Horizon) para escuchar la voz durante la pausa. Para comunicarte con estaciones que solo admiten V1, inicia otra transmisión en «Solo voz V1».
- **Para mantener la voz sin interrupciones o usar receptores de versiones anteriores en banda separada**, desactiva «Cambiar a RADE V2 estándar al pausar la imagen» en «Ajustes → Audio» antes de transmitir. La voz permanecerá en la banda original.

## Llamadas de solo voz

Encima del botón de transmisión puedes alternar entre «Imagen» y «Solo voz». El cambio no activa el PTT. Los botones se bloquean durante la transmisión.

1. Pulsa ▾ junto a «Solo voz» y elige la misma versión en ambas estaciones. La opción predeterminada es V2. La aplicación recuerda tu elección al reiniciarla. En «Imagen», elegir V1 o V2 solo configura el botón y sigues recibiendo imágenes.
2. Pulsa «Solo voz V1» o «Solo voz V2». El vídeo se pausa. La aplicación decodifica solo la voz, tanto en directo como en las grabaciones, y conserva las imágenes de «Recibidas». Para las grabaciones, elige la versión usada al grabarlas.
3. Pulsa «Transmitir» para hablar por el micrófono y «Detener transmisión» al terminar. Las transmisiones programadas siguen enviando solo las imágenes del vídeo, sin activar el micrófono.
4. Pulsa «Imagen» para volver a recibir imágenes. Se recuperan la fuente de transmisión, el número de grupos por imagen en HQ, los ajustes de voz y la fuente de voz. El vídeo sigue en pausa en la misma posición.

### Si no se oye la voz en V2

- Selecciona **Solo voz V2** si la otra estación transmite únicamente RADE V2 estándar. Elige **Imagen** si transmite voz e imágenes en bandas separadas. En HF, ambas estaciones deben usar USB.
- El receptor muestra el desvío de frecuencia de la voz. Si detecta una frecuencia demasiado alta o baja, intenta corregirla en el audio recibido e indica cuándo se aplica la corrección. Puede tardar unos dos segundos. La frecuencia del equipo, los ajustes de CAT y el decodificador de imágenes no cambian.
- Si hay sincronización de voz y no se oye nada, pulsa el aviso del altavoz o abre **Ajustes → Audio**. Elige dispositivos físicos distintos para el altavoz y la salida hacia el equipo. Si coinciden, NBeeTV silencia la reproducción para evitar que la voz recibida vuelva al transmisor.

## FreeDV Reporter

**El envío de informes está desactivado por defecto.** Si lo activas, [qso.freedv.org](https://qso.freedv.org/) publica tu indicativo, localizador, frecuencia, estado de transmisión o recepción, informes de recepción y el mensaje que hayas confirmado mientras usas la voz. La aplicación también envía el nombre del sistema operativo y la versión de NBeeTV.

1. En «Ajustes → Estación», introduce un indicativo de radioaficionado válido, activa FreeDV Reporter y escribe tu localizador Maidenhead de 4 o 6 caracteres.
2. La aplicación rellena la frecuencia por CAT aunque el panel CAT esté cerrado. No cambia la sintonía automáticamente. Con VOX, RTS/DTR o si falla la lectura por CAT, usa la frecuencia que guardaste a mano en **kHz** (p. ej., `7140`).
3. Con «Añadir voz» activado (voz e imágenes en banda dividida), la aplicación anuncia el modo `RADEV2` con `containing_mode` igual a `NBeeTV`, que aparece como **RADEV2 (NBeeTV)** en la web y en FreeDV Reporter. Al elegir «Solo voz V2» o «Solo voz V1», anuncia **RADEV2** o **RADEV1** respectivamente (sin `containing_mode`). Si pausas las imágenes mientras hablas, la estación sigue figurando en transmisión.
4. Al iniciar la aplicación, el mensaje público predeterminado es `NBeeTV` seguido de la versión actual, por ejemplo `NBeeTV 0.8.5`. Para personalizar la columna **Message** de la web, escribe en «Mensaje público de FreeDV», encima del espectro en la ventana principal. Los cambios solo se aplican al pulsar Enter o hacer clic en «Actualizar». Para eliminar el mensaje, haz clic en «Borrar» o vacía el campo y pulsa Enter.

NBeeTV admite una sola línea de hasta 80 puntos de código Unicode. Puedes confirmar el mensaje sin conexión. Con la voz activada, la aplicación envía el último mensaje confirmado al conectarse y lo vuelve a enviar cada vez que se reconecta. Solo lo conserva hasta que cierras la aplicación y no lo guarda en los ajustes.

Con rigctld, si activas la voz o abres la ventana de ajustes, la aplicación consulta la frecuencia cada 2 segundos aproximadamente mientras el equipo está en reposo. Con un puerto serie conectado directamente mediante Hamlib, consulta la frecuencia una vez al activar los informes, cambiar de equipo o activar la voz.

Al recibir RADE V2 estándar en directo, la aplicación comunica la SNR de voz en el modo `RADEV2` y deja vacío el indicativo de la otra estación. El modo **Imagen** también detecta V2 estándar, incluso cuando la otra estación pausa las imágenes y pasa a voz estándar. Para escuchar una transmisión independiente de V2 estándar, selecciona **Solo voz V2**.

Para la voz en banda dividida, la aplicación comunica la SNR en el modo `RADEV2` con `containing_mode: "NBeeTV"` (mostrado como `RADEV2 (NBeeTV)`). Solo incluye el indicativo de la otra estación si verifica la cabecera de la imagen y sincroniza la voz durante esa imagen. En «Solo voz V1» comunica `RADEV1` y deja vacío el indicativo. No envía informes de recepción mientras transmite o decodifica grabaciones.

### NBeeTV Spots

Haz clic en **Spots** en la barra superior de la ventana principal para ver las estaciones conectadas transportadas en **NBeeTV** (por ejemplo, **RADEV2 (NBeeTV)**). La lista muestra el indicativo, el localizador, la frecuencia (kHz), el estado, la SNR de voz y el mensaje público de cada estación. La ventana consulta los datos en tiempo real de qso.freedv.org de forma anónima solo mientras está abierta. No hace falta activar el envío de informes.

**TX** indica que la estación está transmitiendo. **RX** indica que informó de una recepción en los últimos 5 segundos. Si no hay un informe reciente, aparece un **punto gris**. Mientras transmites, un **punto verde** sustituye a RX si la estación está en tu misma frecuencia y envió el informe durante esta transmisión en los últimos 5 segundos. NBeeTV usa la frecuencia leída por CAT o, si no está disponible, la frecuencia guardada manualmente para los informes. El punto verde solo indica una coincidencia de tiempo y frecuencia. No confirma que haya recibido tu señal.

**SNR de voz (dB)** muestra la relación señal/ruido que midió la estación al recibir la voz. Tanto las filas con RX como las de punto verde pueden mostrar cero o valores negativos. Aparece una raya (—) si la estación transmite, si falta el dato o si el informe caduca al cabo de 5 segundos.

Si tu equipo permite cambiar de frecuencia por CAT, **haz doble clic en la fila de una estación** para sintonizar su frecuencia. NBeeTV solo solicita un cambio de frecuencia. No envía órdenes para cambiar el modo ni activar el PTT. No puedes cambiar de frecuencia mientras transmites. Con VOX o un equipo de sintonía manual, la lista es de solo lectura.

## Cómo comunicarte con una estación que usa Horizon FREEDV

**Ambas estaciones deben transmitir y recibir en banda lateral superior (USB) con la misma frecuencia en el dial.** Esto se aplica a todas las bandas de SSB, incluidas las de 160, 80 y 40 m. Para datos, selecciona **USB-D** o **DATA-U**.

Si Horizon controla la frecuencia y el modo por CAT, puede cambiar el equipo a DATA-L en esas tres bandas. En **Rig Control → Frequency/Mode Control**, selecciona **Enable frequency changes only** ([manual de Horizon, página 8](https://github.com/hb9tih/Horizon-FREEDV/releases/download/v3.0/Horizon-FREEDV-3.0-User-Manual-EN.pdf#page=8)). Ajusta el equipo a USB manualmente y comprueba la banda lateral en la pantalla cada vez que cambies de banda.

En NBeeTV, detén la transmisión antes de cambiar los ajustes. En Horizon, detén el módem, elige el modo correspondiente en el menú **MODEM** y vuelve a iniciar el módem.

| Tipo de contacto | NBeeTV | Horizon FREEDV |
| --- | --- | --- |
| Solo voz | Pulsa «Solo voz V2» tanto para transmitir como para recibir | **RADEV2** |
| Voz e imagen | Pulsa «Imagen» tanto para transmitir como para recibir. Para transmitir, elige un modo del 8 al 14, marca «Añadir voz» y selecciona «Separada HF V2». Al recibir, NBeeTV detecta automáticamente el modo de imagen y el número de grupos | **Voice + image (NBeeTV)** |

Horizon 3.0 puede recibir los modos del 8 al 14, incluido el 10. Sus preajustes para transmitir imágenes son **Fast** (modo 12), **High quality** (modo 8, un grupo) y **Max detail** (modo 9, cuatro grupos).

Verificamos ambas configuraciones en los dos sentidos con archivos de audio, NBeeTV y las bibliotecas de códecs de [Horizon FREEDV 3.0](https://github.com/hb9tih/Horizon-FREEDV/releases/tag/v3.0). Aún no hemos probado la comunicación por radio entre las dos aplicaciones.

## Decodificar grabaciones

Para grabar la señal de radio, abre «Grabación de señal» sobre el espectro, elige «Grabar señal de recepción en WAV…» o «Grabar señal de transmisión en WAV…» y selecciona dónde guardar el archivo. En ambos casos obtendrás un WAV PCM mono de 48 kHz y 16 bits. Arrástralo a la ventana principal para volver a decodificarlo. Para grabar toda la transmisión, elige el archivo de destino antes de transmitir. La grabación se guarda al terminar la transmisión.

Puedes decodificar señales grabadas dentro de la app: arrastra a la ventana principal un archivo de audio grabado en la tarjeta SD de tu equipo o con un SDR web, o pulsa «Decodificar grabación…» sobre el espectro. Puedes elegir varios archivos a la vez. En macOS también puedes elegir una carpeta entera; en la app para Windows y Linux, arrastra la carpeta a la ventana.

- Selecciona «Imagen» para buscar todos los modos de HF y FM. Las frecuencias de muestreo como 8 kHz o 12 kHz no necesitan conversión, y la decodificación tarda mucho menos que la propia grabación.
- Las imágenes decodificadas se añaden a «Recibidas» con la hora de la grabación: la del nombre del archivo, si este indica la hora de inicio (por ejemplo, `20261127_113349.wav` de un IC-705 o `…_2026-11-25T12_48_26Z_…` de KiwiSDR), o, si no, una calculada hacia atrás desde la fecha de modificación del archivo.
- La voz RADE V2 de las señales con bandas separadas se decodifica automáticamente. Al terminar, «Guardar voz…» permite guardar la voz decodificada en un WAV aparte.
- Formatos: en macOS, cualquier archivo de audio que admita el sistema (WAV, AIFF, M4A, MP3, FLAC…). La app para Windows y Linux lee WAV por sí misma y deja los demás formatos a FFmpeg. El FFmpeg incluido en el paquete de Windows no lee FLAC, MP3 ni AIFF, así que conviértelos antes a WAV.

## Resultados de recepción

![Calidad de una misma imagen en tres modos a distintas relaciones señal/ruido en un canal de HF simulado](docs/images/reception.png)

La primera columna muestra el original y las cuatro siguientes, una simulación de desvanecimiento con dos trayectos a 20, 10, 5 y 0 dB; de arriba abajo aparecen los modos 14, 12 y 11. Cada celda muestra la imagen de calidad mediana entre las recibidas. Al debilitarse la señal, los detalles se vuelven borrosos poco a poco; solo con una señal aún más débil el receptor pierde la sincronización y se pierden imágenes.

Registros de recepción reales por el aire (métodos y detalles en los [datos técnicos](docs/TECHNICAL.md)):

| Canal | Grabación | Resultado |
| --- | --- | --- |
| HF de 7 y 14 MHz (SSB) | Del 22 al 27 de noviembre de 2026, recibida con tres KiwiSDR públicos, ocho tramos con 13 minutos en total, modos 12, 13 y 14 | 734 imágenes recuperadas; incluso 31 en un tramo con una relación señal/ruido mediana de −3,3 dB |
| FM (un par de equipos, con la estación receptora en movimiento) | 27 de noviembre de 2026, cuatro recorridos con dos horas en total, modos 5 y 6 | Más de 1200 imágenes |
| FM en 430,300 MHz (grabación de un IC-705) | Del 28 al 29 de noviembre de 2026, 35 min 30 s, modo 15 | 285 imágenes decodificadas, 262 con cabecera válida; con señal fuerte, PSNR mediana de 34,3 dB frente al vídeo original |

## Probar desde la línea de comandos, sin radio

Ejecuta estas órdenes en la carpeta donde descomprimiste las herramientas de línea de comandos (aquí, en un terminal de macOS o Linux). Descargan la imagen de prueba de 96×72 del proyecto, la transmiten tres veces en el modo 14, añaden un desvanecimiento por multitrayecto de HF reproducible y guardan las imágenes decodificadas en formato PPM en `received/`.

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.8.5/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

Deberías recibir tres imágenes, todas con el indicativo N0CALL. `nbtv-rx` también decodifica las grabaciones de tu equipo (WAV de 12 o 48 kHz; convierte antes las de 8 kHz con `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav`). Otras herramientas: `nbtv-sim` mide por lotes la tasa de recepción y la calidad de imagen, `nbtv-learned` prueba los modelos de imagen por separado, y `nbtv-voice` y `nbtv-duplex` prueban, a partir de archivos, la voz sola y la voz junto con la imagen.

## Desarrollo y documentación

El núcleo está escrito en C++20 y requiere CMake 3.20 o posterior. Desde la raíz del código fuente, estas órdenes compilan las herramientas de línea de comandos y ejecutan las pruebas:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Para compilar tú mismo la interfaz gráfica, añade `-DNBTV_BUILD_MACOS_APP=ON` en macOS (requiere Ninja; consulta la guía de la app para macOS más abajo) o `-DNBTV_BUILD_DESKTOP_APP=ON` en Windows y Linux. Para incluir la voz, añade también `-DNBTV_VOICE=ON`.

Al compilar con voz para Windows o Linux se descarga y enlaza estáticamente libcurl 8.24.0. En Linux se necesitan las bibliotecas estáticas de OpenSSL para compilar y los certificados de CA del sistema para conectarse (`libssl-dev` y `ca-certificates` en Debian y Ubuntu). La aplicación para macOS usa Foundation.

- [Uso y compilación de la app para macOS](apps/macos/README.md) · [Uso y compilación de la app para Windows y Linux](apps/desktop/README.md)
- [Datos técnicos: OFDM, simulación de canales y datos de recepción](docs/TECHNICAL.md) · [Modelos de imagen, entrenamiento y pesos](tools/learned/README.md)
- [Tarjeta de recepción de BX4ACP](https://nbeetv.yakumo.tw): sube una grabación de radio para solicitar una tarjeta de recepción con firma digital ([cómo alojar tu propio sitio de tarjetas](apps/web/README.md)).

## Licencia

Copyright (C) 2026 Lee (BX4ACP) and NBeeTV contributors

El código de NBeeTV y los nuevos modelos de imagen se distribuyen bajo la [GNU GPL versión 3](LICENSE). Al distribuirlos hay que conservar los avisos de copyright e incluir el texto de la licencia. Si se modifican, hay que indicar qué se ha cambiado y cuándo, y ofrecer el código fuente bajo la misma licencia.

Hay dos generaciones de modelos de imagen y algunos pesos experimentales:

- **Nuevos (`models/261226-*`)**: bajo la GPL versión 3. Entrenados con fotografías CC0, tipografías de licencia abierta y gráficos generados por programa, sin usar los pesos antiguos.
- **Experimentales (`models/261224-*`, `models/261225-*`)**: también bajo la GPL versión 3 y entrenados con fotografías CC0, sin usar los pesos antiguos. Se conservan como referencia para pruebas y no se incluyen en los paquetes.
- **Antiguos (`models/261202-*` y anteriores)**: entrenados con fotografías de COCO, cuya licencia depende de cada autor. Se siguen incluyendo durante la transición y se retirarán después.

Al distribuir los modelos nuevos hay que conservar este aviso:

> NBeeTV image models © 2026 Lee (BX4ACP), https://github.com/pepefrog1234/NBeeTv, GPL-3.0

Los paquetes contienen además los programas de terceros que se indican a continuación, y todos incluyen sus licencias: en la app para macOS, en `NBTV.app/Contents/Resources`; en la app para Windows y Linux y en las herramientas de línea de comandos, en `THIRD-PARTY-LICENSES.txt`; la de FFmpeg, en `FFMPEG-LICENSE.txt`.

| Programa | Dónde se usa | Licencia |
| --- | --- | --- |
| [rade_c](https://github.com/freedv/rade_c): implementación en C y pesos del códec de voz RADE de FreeDV, © Peter B Marks, David Rowe, Mooneer Salem, Amazon | Voz (todos los paquetes) | BSD de 2 cláusulas |
| [Opus](https://github.com/xiph/opus): características de la voz (LPCNet) y síntesis (FARGAN), © Xiph.Org y otros | Voz (todos los paquetes) | BSD de 3 cláusulas |
| [Dear ImGui](https://github.com/ocornut/imgui) (© Omar Cornut), [SDL 3](https://libsdl.org) (© Sam Lantinga), [stb](https://github.com/nothings/stb) (© Sean Barrett) | App para Windows y Linux | MIT, zlib y dominio público o MIT, respectivamente |
| [FFmpeg](https://ffmpeg.org), con x264, dav1d y zlib | El `ffmpeg.exe` incluido en el paquete de Windows: un programa independiente, no enlazado con NBeeTV | GPL versión 2 o posterior; el código fuente completo es el archivo `windows-ffmpeg-source.tar` de la [página de cada versión](https://github.com/pepefrog1234/NBeeTv/releases) |

Consulta las versiones de rade_c y Opus, sus licencias y los cambios que se aplican al compilar en [voice/LICENSES](voice/LICENSES/README.md).
