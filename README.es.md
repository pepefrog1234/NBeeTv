# NBeeTV

**Con solo 3 kHz de ancho de banda en onda corta, el mundo puede oírte y verte.**

[繁體中文](README.md) · [简体中文](README.zh-CN.md) · [日本語](README.ja.md) · **Español** · [English](README.en.md)

NBeeTV es un programa de televisión de banda estrecha (NBTV) para radioaficionados: envía y recibe imágenes en color a través del audio de tu equipo, y además puedes hablar al mismo tiempo. En SSB de onda corta (HF) alcanza hasta una imagen de 96×72 cada 0,67 segundos, y en FM de VHF/UHF aproximadamente una imagen de 192×144 por segundo; si quieres fotos detalladas, también completa una imagen de 288×216 por etapas en 10 segundos. Ofrece la misma interfaz gráfica y herramientas de línea de comandos para macOS, Windows y Linux.

[Descargar la última versión](https://github.com/pepefrog1234/NBeeTv/releases/latest) · [Novedades de v0.8.7](https://github.com/pepefrog1234/NBeeTv/releases/tag/v0.8.7)

![NBeeTV recibiendo: imagen recibida, etiqueta de contacto, datos de señal, recibidas y cascada de audio](docs/images/app-receiving.es.png)

## Puntos destacados

- **Cuando la señal se debilita, la imagen se difumina en lugar de desaparecer.** Una red neuronal codifica la imagen directamente como valores sobre las portadoras OFDM, sin cuantificación ni códigos de corrección que descarten la imagen entera al fallar. Con menor SNR hay menos detalle, pero suele distinguirse el contenido; si la escena no se mueve, el receptor combina las últimas tramas para ganar claridad.
- **Probado con equipos reales.** Ocho grabaciones en HF de 7 y 14 MHz recibidas con KiwiSDR públicos (13 minutos en total) recuperaron 734 imágenes; dos horas en FM con la estación receptora en movimiento dieron más de 1200.
- **Rapidez o nitidez, tú eliges.** En HF llega una imagen de 96×72 cada 0,67 s, ideal para cámara y vídeo. Los modos 8, 9 y 10 envían fotos de 192×144 o 288×216 por grupos: el primero ofrece una vista previa, los siguientes suman detalle y, si se pierden algunos, se reconstruye con los recibidos.
- **Nuevos modelos de imagen GPL-3.0 y transición fluida.** Los paquetes incluyen a la vez los nuevos modelos libres de derechos y los anteriores para compatibilidad; el receptor identifica y decodifica ambas generaciones automáticamente y el transmisor puede cambiar cuando quieras en **Ajustes → Modelo de imagen**.
- **Voz e imagen juntas, o llamadas de solo voz.** Al marcar «Añadir voz», la voz digital RADE V2 de FreeDV o NORA V2 y la imagen comparten un canal en bandas separadas. Puedes pausar la imagen y seguir hablando. Para solo voz se admiten RADE V1 y RADE V2. La versión en desarrollo también admite NORA V1, NORA V2 y Mondrian.
- **Graba señales y decodifica grabaciones al instante.** Graba la señal de RX o TX en WAV de 48 kHz, o arrastra a la ventana grabaciones de la tarjeta SD del equipo o de un Web SDR para decodificarlas detectando automáticamente el modo, la voz y la frecuencia de muestreo.
- **Todo lo necesario para operar al aire.** Incluye asistente de configuración, sintonía CAT con aviso automático si el equipo está en LSB/LSB-D, atajo de transmisión personalizable, lienzo de texto, etiquetas de contacto (CQ/QSY/73), TX programada, FreeDV Reporter y NBeeTV Spots (doble clic para sintonizar, clic derecho para abrir QRZ.com), más proceso vigilante de PTT para CAT y `rigctld`.
- **Tres plataformas, cinco idiomas y totalmente abierto.** La app de macOS está notarizada por Apple; Windows (x64, Arm64) y Linux (x86_64, arm64) ofrecen la misma interfaz y herramientas CLI. Interfaz en 5 idiomas, actualizaciones verificadas con SHA-256, y código junto con los nuevos modelos bajo GPL-3.0.

## Descarga e instalación

En la [página de versiones](https://github.com/pepefrog1234/NBeeTv/releases/latest), elige el archivo según tu sistema y procesador: `arm64` para Mac con chip Apple y Windows on Arm, `x86_64` para Intel o AMD. Todos los paquetes incluyen los modelos de imagen completos y el códec de voz RADE.

| Plataforma | Terminación del archivo | Cómo empezar |
| --- | --- | --- |
| macOS 14 o posterior | `-macos-arm64-app.zip` o `-macos-x86_64-app.zip` | Descomprime y arrastra `NBTV.app` (notarizada por Apple) a Aplicaciones. |
| Windows 10/11 x64, Windows 11 Arm64 | `-windows-x86_64.zip` o `-windows-arm64.zip` | Extrae primero todo el ZIP y abre `nbtv-gui.exe` (no lo ejecutes desde dentro del ZIP). Conserva la carpeta `models/` al lado. Incluye herramientas CLI y FFmpeg. |
| Linux x86_64/arm64 | `-linux-x86_64.tar.gz` o `-linux-arm64.tar.gz` | Extrae y ejecuta `./nbtv-gui`, conservando la carpeta `models/` junto al ejecutable. Requiere glibc 2.35 o posterior; instala FFmpeg para vídeos o grabaciones que no sean WAV. |
| macOS 11 o posterior (solo CLI) | `-macos-arm64.tar.gz` o `-macos-x86_64.tar.gz` | Extrae y ejecuta las herramientas en Terminal. |

- La app avisa de nuevas versiones y, con tu aprobación, las descarga, verifica su SHA-256 y reinicia cuando no hay transmisión ni recepción activa.
- Si en Windows o Linux el menú de modos no se abre y muestra «No hay modos disponibles», falta la carpeta `models/` junto al ejecutable: extrae el archivo completo y ábrelo desde la carpeta extraída.

## Primeros pasos

Al abrir una instalación nueva, el **Asistente de radio** te guía para conectar tu equipo (admite USB/puerto serie y equipos en red como Icom LAN nativo o `rigctld`), elegir los dispositivos de audio y comprobar el modo del transceptor; también puedes abrirlo cuando quieras desde **Ajustes**.

1. **Conecta el audio del equipo.** Introduce tu indicativo en **Ajustes → Estación** y asigna por separado en **Ajustes → Audio** los cuatro dispositivos: entrada del equipo, salida hacia el equipo, micrófono de voz y altavoz de recepción (elige **Predeterminado del sistema** solo si debe seguir la configuración del equipo). [Ver los cuatro dispositivos en Ajustes → Audio](docs/images/audio-settings.es.png). En macOS, concede acceso al micrófono al recibir por primera vez. En SSB de HF, [transmite y recibe siempre en banda lateral superior (USB)](docs/HF-SSB.md), incluidas las bandas de 160, 80 y 40 m; en datos usa **USB-D** o **DATA-U**. Abre el filtro para cubrir 352–2648 Hz, desactiva compresión de voz y reducción de ruido, y ajusta el nivel TX sin activar el ALC.
2. **Empieza recibiendo.** Selecciona la entrada de audio del equipo y deja «Modo de recepción» en «Auto» en el panel derecho. NBeeTV detecta imágenes, imágenes con voz y señales compatibles de solo voz. Las imágenes aparecen en la vista principal y en «Recibidas».
3. **Configura el PTT.** Para VOX elige «Sin control (VOX)»; también admite RTS/DTR serie, CAT por Hamlib o un `rigctld` ya activo. «Probar PTT por CAT» pulsa el PTT medio segundo para comprobar el enlace; con CAT o `rigctld`, un proceso vigilante libera el PTT si la app se cierra inesperadamente.
4. **Transmite una imagen.** Selecciona «Imagen» en la fila TX y elige cámara, vídeo o secuencia de imágenes. Comprueba la vista previa y pulsa «Transmitir» (o tu atajo de teclado). Las secuencias preparan la imagen siguiente por adelantado sin cortar la señal. «Lienzo» imprime texto adaptable y «TX programada» programa emisiones.

### Atajos de teclado, etiquetas de contacto y exportación

- **Atajo de transmisión personalizable.** Por defecto, **`⌘⇧T`** (macOS) o **`Ctrl+Shift+T`** (Windows/Linux) inicia y detiene la transmisión. En **Ajustes → Atajos de teclado** puedes grabar otra combinación con modificadores o tecla de función (`F1–F12`), borrarla o restablecer el valor predeterminado; rechaza teclas sueltas y atajos críticos del sistema, y se ignora al escribir texto o con cuadros modales abiertos.
- **Etiquetas de contacto (CQ/QSY/73).** Seleccionables antes o durante la transmisión (códigos **1 = CQ, 2 = QSY, 3 = 73**; 0 sin etiqueta). Para QSY indica la frecuencia en kHz (hasta 0,001 kHz, p. ej. `7128.005`), usando siempre la frecuencia del dial USB sin sumar ni restar el audio. Se repite en cada imagen y grupo HQ desde la siguiente trama codificada; vuelve a pulsarla para quitarla o al detener la transmisión.
- **Guardar PNG, exportar MP4 y limpiar.** Guarda la imagen principal como PNG o pulsa «Seleccionar» en «Recibidas» para exportar varias en orden como MP4 (con pista AAC si hubo voz sincronizada). Puedes activar por separado la marca de SNR y nombre del modelo en la vista principal y en el vídeo (el vídeo añade además la fecha local AAAA-MM-DD y la SNR de voz). Para vaciar la lista pulsa «Borrar… → Borrar todo» (los archivos guardados y nuevas recepciones durante el diálogo se conservan).

### Control CAT y aviso de LSB

- **Sintonía y cambio de modo por CAT.** Con CAT serie o `rigctld` (y «TX programada» desactivada) aparece el botón **CAT** en la barra superior (oculto con VOX o RTS/DTR). Al abrir «CAT» en recepción lee el equipo una vez sin tocar el PTT; pulsa «Leer equipo» para actualizar. Introduce una frecuencia en kHz (p. ej. `7128.005`) y pulsa Enter/Return o «Fijar frecuencia»; en equipos compatibles, **USB-D (DATA-U)** o **FM-D** cambia de modo al instante y vuelve a leer para confirmarlo (USB y FM normales son de solo lectura).
- **Aviso automático de LSB/LSB-D.** Mientras CAT está activo, la app supervisa el modo en segundo plano; si detecta **LSB** o **LSB-D**, muestra una barra de aviso en la parte inferior de la ventana principal recordando cambiar a USB/USB-D en HF.
- **FLEX-6600 con [SmartSDR for Mac](https://documents.roskosch.de/smartsdr-mac/).** Activa el servidor Hamlib (`rigctld`), selecciona el Slice en VFO A y usa `127.0.0.1` con el puerto mostrado (p. ej. `4532`). En «Programs may», elige «Read and tune» para sintonizar o «Read, tune and transmit» si también controla el PTT. Si cambias de Slice en SmartSDR, pulsa «Leer equipo».
- **Protección de PTT con `rigctld` externo.** Mantiene la misma conexión desde que pulsa hasta que suelta el PTT; si un servidor antiguo cierra la conexión tras responder, abre otra para soltarlo al terminar y nunca vuelve a activar el PTT automáticamente tras desconexiones.

**¿Quieres que tu IA te guíe paso a paso?** En **Ajustes → [Asistente de conexión con IA](docs/ai-setup.md)**, elige las notificaciones de Muse, la consulta de imágenes en Claude u otra conexión MCP de solo lectura. Si tienes dudas, selecciona **No sé qué opción elegir**. Revisa las instrucciones, pulsa **Copiar instrucciones** y pégalas en el chat de tu IA. Copiarlas no activa servicios ni envía datos.

En **Ajustes → Agentes de IA (MCP) → Historial de imágenes de Claude** puedes ampliar el intervalo predeterminado de 10 minutos hasta 24 horas. Mantén abiertos NBeeTV y el conector. Claude puede consultar hasta las 1.024 imágenes más recientes.

## Modos de imagen y transición de modelos

Si eliges «Imagen» en la fila TX, «Modo de transmisión» determina el formato de las imágenes que envías. Tanto «Auto» como «Imagen» en recepción detectan todos los modos de imagen de HF y FM. La tabla indica la resolución y el tiempo por imagen sin voz.

| Canal | Modo | Imagen | Tiempo por imagen | Uso o diferencia |
| --- | --- | --- | --- | --- |
| HF | 14 | 96×72 | 0,67 s | El más rápido; ideal para cámara o secuencias. |
| HF | 12 | 96×72 | 1,04 s | Aproximadamente una por segundo, con más detalle que el modo 14. |
| HF | 11 y 13 | 96×72 | 2,72 s | Misma duración; el modo 13 usa una red mayor y exige más CPU al decodificar. |
| HF | **8** | **192×144** | **5,44 s** | Dos grupos (2,72 s cada uno); vista previa con el primer grupo. |
| HF | **9** | **288×216** | **10,00 s** | Cuatro grupos; vista previa con el primer grupo. |
| HF | **10** | **288×216** | **10,88–29,92 s** | De 4 a 11 grupos por imagen (2,72 s cada uno); los siguientes añaden detalle. |
| FM | 3 | 96×72 | 0,67 s | Envío rápido de imágenes pequeñas. |
| FM | 4 | 192×144 | 1,01 s | Casi una imagen grande por segundo; mayor carga de CPU. |
| FM | 5, 6 y 7 | 192×144 | 2,29, 2,88 y 4,43 s | Tres velocidades; cuanto más lento, mayor nitidez. |
| FM | 15 | 192×144 | 2,72 s | Versión con pilotos; cuenta con registro real con IC-705 (más abajo). |

En los modos 8, 9 y 10, aunque falten grupos, la imagen se reconstruye con los recibidos y gana nitidez con cada grupo adicional.

### Período de transición entre modelos

NBeeTV está en transición desde los modelos anteriores hacia los nuevos modelos libres de derechos (GPL-3.0):

- **Recepción automática de ambas generaciones.** Cada paquete incluye las 38 ponderaciones (19 anteriores + 19 nuevas `261226-*`). El receptor identifica y decodifica ambas generaciones automáticamente (incluso con señal muy débil o HQ de un solo grupo) y muestra el nombre real del modelo decodificado.
- **Cambio libre en transmisión.** Durante la transición se transmite por defecto con el modelo anterior para mantener compatibilidad con versiones previas, mostrando un aviso único no bloqueante al iniciar. Puedes cambiar en cualquier momento desde el aviso («Cambiar al modelo nuevo») o en **Ajustes → Modelo de imagen** a **Modelo nuevo** (la estación receptora requiere **v0.8.5** o posterior para decodificar los nuevos modelos). Los modelos anteriores se retirarán más adelante.

## Voz e imagen y llamadas de solo voz

### Voz e imagen a la vez

En la fila TX, elige «Imagen», marca «Añadir voz» y selecciona **RADE V2** (predeterminado) o **NORA V2** en el menú desplegable. En FM, elige también «Estándar» o «Estrecha». Desmarca «Añadir voz» para enviar solo imágenes.

| Canal | Disposición | Reparto de frecuencias | Tiempo por imagen |
| --- | --- | --- | --- |
| HF modos 8–14 | Bandas separadas en HF | RADE V2 en 360–1220 Hz o NORA V2 en unos 390–1190 Hz, imagen 1335–2611 Hz | Modos 11–14: 4,896, 1,872, 4,896 y 1,200 s; modos 8, 9 y 10: un grupo (4,896, 4,608 y 4,896 s) o grupos múltiples |
| FM | «Estándar» o «Estrecha» | Bandas independientes para voz e imagen | 1,5 veces (Estándar) o 1,8 veces (Estrecha) la tabla anterior |

**Imágenes con NORA V2.** La voz ocupa unos 800 Hz. La banda y el tiempo de transmisión de la imagen se mantienen. Para recibir, elige «Auto» o «Imagen». Durante la transmisión manual con micrófono, pulsa «NORA V2» en TX para pausar las imágenes y mantener la voz en su banda. Pulsa «Imagen» para reanudar. Esta combinación no envía informes a FreeDV Reporter ni a HamDV.

- **Reglas de fuente de voz.** Con fuente «Vídeo», «Fuente de voz» permite alternar entre «Micrófono» y «Audio del vídeo». En modo «Cámara», la fuente de voz queda bloqueada en «Micrófono», y al cambiar a «Imágenes» (secuencia) también vuelve automáticamente a «Micrófono».
- **Forma de onda RADE V2 y exportación con audio.** Estas disposiciones usan por defecto FreeDV RADE V2 (voz reconstruida a 16 kHz), considerada forma de onda estable en la [documentación oficial de rade_c v2.0.0](https://github.com/freedv/rade_c/blob/9d7a950dd6139d3a054a57a98aa19fae52471f6c/README.md#rade-v2-status). Al exportar MP4 en las tres plataformas se incluye pista AAC si hubo voz sincronizada.

### Pausar las imágenes y seguir hablando

Durante una transmisión manual con «Separada HF V2» y «Micrófono», pulsa «RADE V2» en TX para pausar el envío de imágenes. NBeeTV termina primero la imagen en curso, o solo el grupo actual en los modos HQ 8–10 (hasta unos 4,9 s). Pulsa «Imagen» para continuar con la imagen siguiente o «Detener transmisión» para terminar.

Por defecto, al pausar las imágenes la voz pasa de la banda separada (790 Hz) a RADE V2 estándar (centro 1500 Hz) y vuelve a la banda separada antes de reanudar, manteniendo el PTT y la frecuencia del dial. **Habrá una breve interrupción en cada cambio**; espera a que la otra estación resincronice antes de hablar.

- **En recepción**, «Auto» sigue los cambios en directo y al decodificar grabaciones. Detecta V2 estándar aunque empieces a escuchar durante la pausa. «Imagen» solo sigue los cambios si ya ha recibido voz en banda dividida.
- **Otros programas** pueden recibir la voz durante la pausa en RADE V2 estándar (**RADEV2** en Horizon). Si la otra estación solo admite RADE V1, elige «RADE V1» en TX.
- **Sin interrupciones o con receptores antiguos de banda separada:** desactiva «Cambiar a RADE V2 estándar al pausar la imagen» en **Ajustes → Audio** antes de transmitir.

### Llamadas de solo voz

NBeeTV guarda el «Modo de recepción» del panel derecho por separado. Si la otra estación cambia de modo, tu próxima transmisión seguirá usando el modo que elegiste en TX.

**En desarrollo.** NORA V1, NORA V2 y Mondrian permiten llamadas de solo voz. NORA V2 también admite imágenes. Ninguno envía informes a FreeDV Reporter. Estos modos son incompatibles entre sí y con RADE. Puedes dejar la recepción en «Auto» o elegir el modo a mano. Por ejemplo, si recibes NORA V2, selecciona «NORA V2» en TX para responder y di tu indicativo por voz.

- **Auto** (predeterminado) permite empezar a recibir en cualquier modo compatible. Sigue buscando imágenes y reproduce una sola señal de voz a la vez.
- **Imagen** recibe imágenes con o sin voz en banda dividida. Si sintonizas directamente una llamada de solo voz, no oirás la voz.
- **Al elegir un modo de voz concreto**, solo se decodifica ese modo. Se suspende la búsqueda de imágenes para reducir la carga de la CPU y se conservan las imágenes de «Recibidas».

Para responder, elige en TX un modo de voz que pueda recibir la otra estación. Pulsa «Transmitir» para hablar y «Detener transmisión» al terminar. Elegir el modo en reposo no activa el PTT. Al volver a «Imagen» se conservan la fuente, los grupos HQ y los ajustes de voz. La TX programada solo envía imágenes.

### Si no se oye la voz en RADE V2

- Comprueba que «Modo de recepción» esté en «Auto». Para elegir el modo manualmente, usa «RADE V2» para RADE V2 estándar o «Imagen» para imágenes con voz en banda dividida. En HF usa USB en ambos extremos.
- El receptor muestra el desvío de frecuencia de la voz y, si está alto o bajo, intenta corregirlo automáticamente en unos dos segundos sin tocar el equipo, CAT ni la imagen.
- Si sincroniza pero no suena, pulsa el aviso del altavoz o abre **Ajustes → Audio** y asigna dispositivos físicos **distintos** al altavoz y a la salida hacia el equipo (si coinciden, se silencia automáticamente para evitar retransmitir el audio recibido).

## FreeDV Reporter y NBeeTV Spots

### Informes para el mapa de HamDV

Pulsa **HamDV** junto a **Spots** en la ventana principal para ver las estaciones de todos los modos. La lista solo se conecta mientras la ventana está abierta y no requiere activar el envío de informes. También hay un enlace al mapa de HamDV.

- **Sintonización con doble clic**. Con CAT configurado y en recepción, haz doble clic en el indicativo de la estación o en cualquier punto de su fila. NBeeTV sintoniza la frecuencia indicada en esa fila sin cambiar de modo ni activar el PTT. Haz clic derecho en un indicativo para consultarlo en QRZ.com.
- **Recepción**. Las estaciones que transmiten aparecen primero. RX indica una recepción en los últimos 5 segundos. Un punto verde indica que otra estación en la misma frecuencia ha notificado una nueva recepción durante tu transmisión. Solo indica coincidencia de tiempo y frecuencia. El indicativo recibido y la SNR corresponden a la última recepción en los últimos 5 minutos.

**Publicar los datos de tu estación**

En **Ajustes → Estación**, introduce tu indicativo, marca **Activar informes para el mapa de HamDV** e indica tu localizador Maidenhead de 4 o 6 caracteres. NBeeTV usa la frecuencia que lee por CAT o, si no está disponible, el valor guardado en kHz. Esta opción está **desactivada de forma predeterminada**. Puedes activar HamDV y FreeDV Reporter por separado o a la vez.

- Se admiten los modos de solo voz RADE V1, RADE V2, NORA V1, NORA V2 y Mondrian. La recepción automática informa del modo detectado y, en espera, del modo de solo voz elegido para transmitir. Al transmitir se informa del modo en uso. Se excluyen las imágenes, la transmisión simultánea de imagen y voz en bandas separadas y la decodificación de grabaciones.
- El [mapa de HamDV](https://hamdv.rfcake.com/) publica el indicativo, el localizador, la frecuencia, el modo, el estado de transmisión o recepción, la SNR y el indicativo de la otra estación si se decodifica. Permite reproducir unas 24 horas de actividad. Al conectarse, NBeeTV también envía el nombre del sistema operativo y la versión de la aplicación. No envía a HamDV audio, imágenes ni mensajes personalizados de FreeDV.

### Informes en FreeDV Reporter

**Desactivado por defecto.** Al activarlo mientras usas voz RADE, publica en [qso.freedv.org](https://qso.freedv.org/) tu indicativo, localizador, frecuencia, estado TX/RX, informes de recepción, mensaje público, sistema operativo y versión de NBeeTV.

1. En **Ajustes → Estación**, introduce tu indicativo válido, activa FreeDV Reporter y escribe tu localizador Maidenhead de 4 o 6 caracteres.
2. Toma automáticamente la frecuencia por CAT (sin abrir el panel CAT ni cambiar la sintonía) o, con VOX/RTS/DTR o sin lectura CAT, el valor manual en **kHz** (p. ej. `7140`). Con `rigctld` consulta cada 2 s en reposo cuando hay voz activa o Ajustes abierto; con Hamlib serie directo lee al activar informes, cambiar de equipo o activar la voz.
3. Con «Añadir voz» en RADE V2 anuncia `RADEV2` con `containing_mode: "NBeeTV"` (**RADEV2 (NBeeTV)**). En llamadas de solo voz RADE anuncia **RADEV2** o **RADEV1** sin `containing_mode`. Al pausar imágenes mantiene el estado en transmisión.
4. Al arrancar, el mensaje predeterminado es `NBeeTV <versión>` (p. ej. `NBeeTV 0.8.7`). Puedes cambiarlo en «Mensaje público de FreeDV» (una línea, máx. 80 puntos Unicode) con Enter o «Actualizar», y eliminarlo con «Borrar»; no se guarda al cerrar la app.
5. En recepción de RADE V2 en banda dividida informa SNR bajo `RADEV2 (NBeeTV)` e incluye el indicativo recibido solo si verifica la cabecera de imagen y sincroniza la voz durante esa trama; en RADE V2 estándar o V1 deja el indicativo vacío. No envía informes durante TX ni al decodificar grabaciones.

### NBeeTV Spots

Pulsa **Spots** en la barra superior para ver estaciones en línea transportadas en **NBeeTV** (p. ej. **RADEV2 (NBeeTV)**) con indicativo, localizador, frecuencia (kHz), estado, SNR de voz y mensaje público. Solo consulta datos anónimos mientras la ventana está abierta, sin necesidad de activar los informes.

- **Estado y SNR.** **TX** = transmitiendo; **RX** = informe de recepción en los últimos 5 s; **punto gris** = sin informe reciente. Mientras transmites, un **punto verde** marca estaciones en tu misma frecuencia con informe en los últimos 5 s (solo indica coincidencia de tiempo y frecuencia). **SNR de voz (dB)** incluye 0 y negativos; muestra «—» en TX, sin dato o pasados 5 s.
- **Doble clic para sintonizar.** Con CAT compatible, **haz doble clic en la fila de una estación** para cambiar a su frecuencia (sin cambiar de modo ni activar PTT; deshabilitado en TX).
- **Clic derecho para abrir QRZ.com.** Haz **clic derecho sobre el indicativo** para abrir directamente su ficha en `qrz.com` en el navegador (sin interferir con el doble clic de sintonía).

## Comunicación con Horizon FREEDV

**Ambas estaciones deben usar USB y la misma frecuencia de dial** en todas las bandas de SSB (incluidas 160, 80 y 40 m; en datos **USB-D** o **DATA-U**). Si Horizon controla frecuencia y modo por CAT, puede cambiar a DATA-L en esas tres bandas: elige **Enable frequency changes only** en **Rig Control → Frequency/Mode Control** ([manual de Horizon, página 8](https://github.com/hb9tih/Horizon-FREEDV/releases/download/v3.0/Horizon-FREEDV-3.0-User-Manual-EN.pdf#page=8)) y mantén USB manualmente.

Detén la transmisión antes de cambiar ajustes y empareja los modos en el menú **MODEM** de Horizon:

| Contacto | NBeeTV | Horizon FREEDV |
| --- | --- | --- |
| Solo voz | «Auto» en recepción y «RADE V2» en TX | **RADEV2** |
| Voz e imagen | «Auto» en recepción. En TX, elige «Imagen», selecciona un modo del 8 al 14 y marca «Añadir voz» | **Voice + image (NBeeTV)** |

Horizon 3.0 recibe los modos 8–14 (incluido el 10) y transmite con los preajustes **Fast** (modo 12), **High quality** (modo 8, un grupo) y **Max detail** (modo 9, cuatro grupos). Ambas configuraciones se probaron bidireccionalmente sin conexión con las bibliotecas de [Horizon FREEDV 3.0](https://github.com/hb9tih/Horizon-FREEDV/releases/tag/v3.0); la prueba real al aire entre ambas apps queda pendiente.

## Grabación de señal y decodificación de grabaciones

- **Grabar señal.** En «Grabación de señal» sobre el espectro, elige «Grabar señal de recepción en WAV…» o «Grabar señal de transmisión en WAV…» para guardar un WAV PCM mono de 48 kHz y 16 bits (para capturar toda una TX, elige el archivo antes de transmitir). Arrástralo a la ventana para volver a decodificarlo.
- **Decodificar grabaciones.** Arrastra grabaciones de la tarjeta SD o de un Web SDR a la ventana principal o pulsa «Decodificar grabación…» (en macOS puedes elegir carpetas completas; en Windows/Linux arrastra la carpeta).
- Elige el «Modo de recepción» antes de abrir el archivo. Se usa el mismo ajuste que en directo. Para grabaciones con varios modos, elige «Auto». Durante la decodificación no se reproduce el audio. Al terminar, pulsa «Guardar voz…» para exportarlo en WAV.
- «Auto» e «Imagen» detectan ambas generaciones de modelos de imagen de HF y FM. No hace falta convertir las grabaciones de 8 o 12 kHz. Las imágenes se añaden a «Recibidas» según la hora del nombre del archivo (p. ej. `20261127_113349.wav` en IC-705 o `…_2026-11-25T12_48_26Z_…` en KiwiSDR) o su fecha de modificación.
- **Formatos.** macOS admite cualquier audio del sistema (WAV, AIFF, M4A, MP3, FLAC…). Windows y Linux leen WAV directamente y pasan el resto a FFmpeg (el FFmpeg compacto incluido en Windows no lee FLAC, MP3 ni AIFF: conviértelos a WAV o usa un FFmpeg completo).

## Resultados de recepción

![Calidad de los nuevos modelos GPL-3.0 en tres modos y cuatro SNR tras un canal simulado de desvanecimiento multitrayecto en HF](docs/images/reception.png)

La primera columna es el original y las cuatro siguientes muestran la mediana de calidad de los nuevos modelos GPL-3.0 (modo 14 `261226-25`, modo 12 `261226-23`, modo 11 `261226-16`) tras un canal simulado de dos trayectos a 20, 10, 5 y 0 dB (sin fusión entre tramas). Al bajar la señal, el detalle se suaviza gradualmente y solo se pierden tramas cuando la señal cae aún más.

Registros reales por el aire (métodos y detalles en los [datos técnicos](docs/TECHNICAL.md)):

| Canal | Grabación | Resultado |
| --- | --- | --- |
| HF 7 y 14 MHz (SSB) | 22–27 nov 2026, tres KiwiSDR públicos, 8 tramos (13 min), modos 12, 13 y 14 | 734 imágenes recuperadas (incluidas 31 en un tramo con SNR mediana de −3,3 dB) |
| FM (dos equipos, RX móvil) | 27 nov 2026, 4 recorridos (2 horas), modos 5 y 6 | Más de 1200 imágenes |
| FM 430,300 MHz (IC-705) | 28–29 nov 2026, 35 min 30 s, modo 15 | 285 imágenes decodificadas, 262 con cabecera válida (PSNR mediana de 34,3 dB con señal fuerte) |

## Probar desde la línea de comandos

Sin radio, desde la carpeta extraída de las herramientas CLI (ejemplo en macOS/Linux), descarga la foto de prueba de 96×72, transmite 3 cuadros en modo 14, añade multitrayecto HF reproducible y guarda las imágenes PPM en `received/`:

```sh
curl -fL https://raw.githubusercontent.com/pepefrog1234/NBeeTv/v0.8.7/core/tests/data/coffee.ppm -o coffee.ppm
./nbtv-tx --mode 14 --call N0CALL --frames 3 --out tx.wav coffee.ppm
./nbtv-chan --channel poor --snr 10 --seed 42 tx.wav rx.wav
mkdir -p received
./nbtv-rx --out-dir received rx.wav
```

Recibirás tres imágenes con el indicativo `N0CALL`. Añade `--model models/261226-25.bin` a `nbtv-tx` y `nbtv-rx` para probar los nuevos modelos GPL-3.0. `nbtv-rx` también decodifica grabaciones WAV de 12 o 48 kHz (convierte las de 8 kHz con `ffmpeg -i radio-8k.wav -ar 12000 -ac 1 -c:a pcm_s16le radio-12k.wav`). Otras herramientas: `nbtv-sim`, `nbtv-learned`, `nbtv-voice` y `nbtv-duplex`.

## Desarrollo y documentación

El núcleo está escrito en C++20 y requiere CMake 3.20 o posterior. Desde la raíz del repositorio:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

Para compilar la interfaz gráfica añade `-DNBTV_BUILD_MACOS_APP=ON` en macOS (con `-G Ninja`, ver guía macOS) o `-DNBTV_BUILD_DESKTOP_APP=ON` en Windows/Linux; añade `-DNBTV_VOICE=ON` para incluir voz y FreeDV Reporter/Spots.

Las compilaciones con voz para Windows/Linux descargan y enlazan estáticamente libcurl 8.24.0 y yyjson 0.12.0; Linux requiere bibliotecas estáticas de OpenSSL al compilar y certificados CA del sistema al ejecutar (`libssl-dev` y `ca-certificates` en Debian/Ubuntu). macOS usa Foundation y yyjson 0.12.0.

- [App para macOS: uso y compilación](apps/macos/README.md) · [App para Windows y Linux: uso y compilación](apps/desktop/README.md)
- [Interoperabilidad SSB en HF](docs/HF-SSB.md) · [Datos técnicos: OFDM, simulación y recepción real](docs/TECHNICAL.md) · [Modelos de imagen, entrenamiento y pesos](tools/learned/README.md)
- [Tarjetas de recepción de BX4ACP](https://nbeetv.yakumo.tw): sube una grabación para solicitar tu tarjeta firmada digitalmente ([aloja tu propio sitio](apps/web/README.md)).

## Licencia

Copyright (C) 2026 Lee (BX4ACP) and NBeeTV contributors

El código de NBeeTV y los nuevos modelos de imagen se distribuyen bajo la [GNU GPL versión 3](LICENSE). Al distribuirlos hay que conservar los avisos de copyright e incluir el texto de la licencia. Si se modifican, hay que indicar qué se ha cambiado y cuándo, y ofrecer el código fuente bajo la misma licencia.

Hay dos generaciones de modelos de imagen y algunos pesos experimentales:

- **Nuevos (`models/261226-*`)**: bajo la GPL versión 3. Entrenados con fotografías CC0, tipografías de licencia abierta y gráficos generados por programa, sin usar los pesos antiguos.
- **Experimentales (`models/261224-*`, `models/261225-*`)**: también bajo la GPL versión 3 y entrenados con fotografías CC0, sin usar los pesos antiguos. Se conservan como referencia para pruebas y no se incluyen en los paquetes.
- **Antiguos (`models/261202-*` y anteriores)**: entrenados con fotografías de COCO, cuya licencia depende de cada autor. Se siguen incluyendo durante la transición y se retirarán después.

Al distribuir los modelos nuevos hay que conservar este aviso:

> NBeeTV image models © 2026 Lee (BX4ACP), https://github.com/pepefrog1234/NBeeTv, GPL-3.0

Los paquetes contienen además los siguientes programas de terceros, con sus licencias completas adjuntas (`NBTV.app/Contents/Resources` en macOS, `THIRD-PARTY-LICENSES.txt` en Windows/Linux y CLI, y `FFMPEG-LICENSE.txt` para FFmpeg):

| Programa | Dónde se usa | Licencia |
| --- | --- | --- |
| [rade_c](https://github.com/freedv/rade_c) (v2.0.0): implementación en C y pesos del códec RADE de FreeDV, © Peter B Marks, David Rowe, Mooneer Salem, Amazon | Voz (todos los paquetes) | BSD de 2 cláusulas |
| Código y pesos de [NORA V1/V2](https://github.com/ibelinp/nora-vocoder) y [Mondrian Full](https://github.com/ibelinp/mondrian-vocoder), © Pieter Ibelings (N4IP) | Solo voz e imágenes con NORA V2 (en desarrollo) | MIT |
| [Opus](https://github.com/xiph/opus) (1.6.1): características de voz (LPCNet) y síntesis (FARGAN), © Xiph.Org y otros | Voz (todos los paquetes) | BSD de 3 cláusulas |
| [yyjson](https://github.com/ibireme/yyjson) (0.12.0): análisis JSON de FreeDV Reporter/Spots | Apps de macOS, Windows y Linux | MIT |
| [libcurl](https://curl.se) (8.24.0) y [OpenSSL](https://openssl-library.org/) (TLS estático en Linux) | FreeDV Reporter/Spots en Windows y Linux | Licencia curl, Apache-2.0 |
| [Dear ImGui](https://github.com/ocornut/imgui) (© Omar Cornut), [SDL 3](https://libsdl.org) (© Sam Lantinga), [stb](https://github.com/nothings/stb) (© Sean Barrett) | App para Windows y Linux | MIT, zlib y dominio público o MIT, respectivamente |
| [FFmpeg](https://ffmpeg.org), con x264, dav1d y zlib | `ffmpeg.exe` incluido en Windows (programa independiente, no enlazado en NBeeTV) | GPL v2 o posterior; código fuente completo en `windows-ffmpeg-source.tar` en cada [página de versión](https://github.com/pepefrog1234/NBeeTv/releases) |

Consulta las versiones de rade_c, Opus, NORA y Mondrian, sus licencias y los cambios de integración en [voice/LICENSES](voice/LICENSES/README.md).
