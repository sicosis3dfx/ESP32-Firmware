# SmartGarden IoT — Firmware ESP32 (`nodo_central_01` v4.1)

Firmware desarrollado en C/C++ (Arduino / FreeRTOS) para la placa **ESP32 DevKit V1**, con arquitectura **Dual-Core** de baja latencia (`1–3 s` extremo a extremo), visualización local en pantalla **OLED SSD1306**, control autónomo y remoto de actuadores, consola Serial segura, almacenamiento temporal offline y comunicación cifrada **HTTPS/TLS con validación de certificado (ISO 27000)** hacia el backend **Django REST (Vercel) + Supabase**.

* **Simulación en Vivo (Velxio):** [https://velxio.dev/estebanescaratedual/smartgarden/](https://velxio.dev/estebanescaratedual/smartgarden/)

---

## 🏗️ Arquitectura Dual-Core FreeRTOS

El firmware desacopla físicamente el control de hardware en tiempo real de las operaciones de red para evitar bloqueos durante los handshakes TLS:

* **Núcleo 1 (`loop()` — Tiempo Real Hardware, OLED y Serial Seguro):**
  * Muestreo ADC de 12 bits (`ADC_11db`) con **media recortada de 5 muestras** (descarta mínimo y máximo, promedia los 3 centrales) cada `300 ms` en simulador o `1000 ms` en placa física.
  * Lectura de `DHT11` cada `1000 ms` en simulador (`force = true`) o `2050 ms` en hardware físico, con validación `isnan()` (*fail-safe* de nebulizador si el sensor falla).
  * Control autónomo con histéresis y jerarquía estricta: **`E-STOP` > `modoManual*` (remoto) > Control autónomo**.
    * **Bomba de agua:** `ON` si humedad de suelo `< 30%`, `OFF` si `>= 45%`.
    * **Nebulizador:** `ON` si temperatura `> 35.0 °C` (con alerta sonora única en piezo), `OFF` si `<= 32.0 °C`.
  * Refresco de pantalla OLED optimizado mediante *dirty flag* (solo transmite por I2C cuando cambia algún dato visible) y tolerancia a fallo (`oledDisponible`).
  * Consola Serial no bloqueante con buffer estático de `24` bytes y lista blanca estricta (`STATUS`, `STOP`, `AUTO`).

* **Núcleo 0 (`tareaRedCore0` — Pila 10 KB dedicada a Red/TLS):**
  * Transporte HTTPS sobre **`HTTP/1.0` + `Connection: close` + `client.stop()`**, autenticado mediante cabecera `X-API-Key` y validación de cadena TLS (`setCACert(ROOT_CA_CERT)` con certificado de Google Trust Services `WR1`) respaldada por reloj UTC sincronizado vía **NTP** (`configTime()`).
  * **Envío por variación:** Dispara `POST /api/iot/telemetry/` ante cambios relevantes en sensores o actuadores (cooldown mínimo `700 ms` en simulador / `2000 ms` en placa física) o latido periódico (`5000 ms` / `15000 ms`).
  * **Control bidireccional con ACK:** Procesa `pending_commands` desde la respuesta del `POST` y mediante polling complementario `GET /api/iot/commands/?nodo=...`, transfiere órdenes al Núcleo 1 vía spinlock `portMUX_TYPE`, confirma con `POST /api/iot/commands/<id>/ack/` y emite un **eco inmediato** de telemetría tras aplicar el GPIO (`80 ms`).
  * **Buffer Offline FIFO estático:** Arreglo de `30` estructuras `LecturaSensor` en RAM (~600 bytes fijos) con drenaje automático al recuperar conectividad.
  * **Backoff exponencial:** Pausa reintentos ante caídas de red/DNS (`4 s → 8 s → 16 s → 25 s`) sin afectar nunca al Núcleo 1.

---

## 🔌 Diagrama de Conexiones y Pines (ESP32 DevKit V1)

| Componente | Pin ESP32 | Notas Técnicas |
| :--- | :--- | :--- |
| **Sensor DHT11 (Temp / Hum. Amb.)** | `GPIO 4` | Pin digital de datos |
| **Sensor Humedad de Suelo** | `GPIO 34` | `ADC1_CH6` (solo entrada; bloque ADC1 sin conflicto con Wi-Fi) |
| **Fotoresistencia / LDR** | `GPIO 35` | `ADC1_CH7` (solo entrada; bloque ADC1 sin conflicto con Wi-Fi) |
| **Actuador Bomba de Agua** | `GPIO 25` | Salida digital hacia etapa de potencia NPN `2N2222` (arranque seguro `LOW`) |
| **Buzzer Piezoeléctrico** | `GPIO 26` | Alerta sonora por alta temperatura y tono grave en `E-STOP` |
| **Actuador Nebulizador** | `GPIO 27` | Salida digital hacia etapa de potencia NPN `2N2222` (arranque seguro `LOW`) |
| **Pantalla OLED SSD1306 (128×64)** | `GPIO 21` / `GPIO 22` | Bus I2C (`SDA = 21`, `SCL = 22`, dirección `0x3C`) |

---

## 📚 Librerías Requeridas (Arduino IDE / Velxio)

Instalar desde el **Gestor de Bibliotecas**:
* `Adafruit GFX Library`
* `Adafruit SSD1306`
* `DHT sensor library` (Adafruit)
* `Adafruit Unified Sensor` (dependencia de DHT)

*(Las librerías `WiFi.h`, `HTTPClient.h`, `WiFiClientSecure.h`, `Wire.h` y `time.h` vienen incluidas en el core de ESP32).*

---

## ⚙️ Configuración y Portabilidad (Simulador ↔ Placa Física)

En [smartgarden_esp32.ino](smartgarden_esp32.ino), configura las constantes de entorno antes de compilar:

```cpp
// --- INTERRUPTORES DE ENTORNO ---
#define MODO_SIMULADOR          true   // true = Velxio | false = placa física
#define DEBUG_CALIBRACION       false  // true = RAW ADC + payload en Serial (pausa HTTP)
#define VALIDAR_CERTIFICADO_TLS true   // Validación TLS con ROOT_CA_CERT + NTP (activa en Velxio y placa física)
#define PERMITIR_ENVIO_SIN_DHT  false  // Regla de integridad: evita enviar nulos si falla el DHT11

// --- CONFIGURACIÓN DE RED, NODO Y BACKEND (ZERO-LEAK) ---
const char*  WIFI_SSID     = "Wokwi-GUEST"; // Red 2.4 GHz en placa física
const char*  WIFI_PASS     = "";            // Contraseña Wi-Fi local
const String NODO_ID       = "nodo_central_01";
const String BACKEND_BASE  = "https://smart-garden-api-django.vercel.app";
const char*  IOT_API_KEY   = "TU_IOT_API_KEY"; // Reemplazar localmente con la clave privada X-API-Key
```

### Consola Serial Segura (Comandos Permitidos)
Al abrir el Monitor Serial a `115200` baudios, el microcontrolador acepta únicamente tres instrucciones sanitizadas:
* `STATUS`: imprime un resumen técnico del nodo (`Temp`, `HumAmb`, `Suelo`, `Luz`, `Bomba`, `Neb`, `ESTOP`, `WiFi`, `OLED`, `ColaOffline`) sin revelar credenciales.
* `STOP`: activa el paro de emergencia (`E-STOP`) localmente, apaga ambos actuadores y sincroniza el estado con la nube.
* `AUTO`: libera `E-STOP` y el modo manual, restaurando el control autónomo por histéresis.
* Cualquier otra entrada o cadena que supere `23` caracteres es rechazada con `[SERIAL] Comando no autorizado` o `excede longitud maxima`.

### Arquitectura 1:1 (Un Dispositivo por Maceta / Planta)
* En el modelo de datos (`GardenModule` ↔ `UserPlant`), la vinculación es **1 a 1**: cada maceta física o simulada corresponde a un nodo ESP32 dedicado.
* Este firmware usa `NODO_ID = "nodo_central_01"`, afiliado al módulo principal de la cuenta **`admin`**. Para agregar nuevas plantas basta registrar un nuevo `nodo_id` (por ejemplo, `nodo_central_02`) y actualizar únicamente esa constante manteniendo la misma `IOT_API_KEY`.

### Paso a Hardware Físico Real
1. Cambia `#define MODO_SIMULADOR` a `false` para activar las curvas físicas de 3 puntos (`0%`, `50%`, `100%`), el ahorro **Modem Sleep** y los intervalos energéticos conservadores.
2. Configura `WIFI_SSID` y `WIFI_PASS` con una red **Wi-Fi 2.4 GHz** y reemplaza `"TU_IOT_API_KEY"` localmente.
3. Opcionalmente activa `#define DEBUG_CALIBRACION true` para calibrar las constantes `SUELO_*` y `LUZ_*` con tu sustrato real.

---

## 🔋 Evaluación y Optimización Energética

El ecosistema aplica estrategias diferenciadas para prolongar la autonomía tanto en el nodo IoT como en el dispositivo móvil:

* **Microcontrolador ESP32:**
  * **Wi-Fi Modem Sleep:** bajo `#if !MODO_SIMULADOR`, `tareaRedCore0` habilita `WiFi.setSleep(true)` para reducir el consumo del radio Wi-Fi entre transmisiones en placa física.
  * **Intervalos diferenciados por entorno:** en placa física se espacian automáticamente los ciclos (`INTERVALO_ENVIO_MS = 15000`, `INTERVALO_COMANDOS_MS = 5000`, `MIN_ENVIO_CAMBIO_MS = 2000`, `INTERVALO_ADC_MS = 1000`), reduciendo transmisiones innecesarias sin perder capacidad de respuesta.
  * **Transmisión orientada a cambios + reutilización de respuesta:** solo transmite fuera del latido cuando hay variaciones reales, y aprovecha la respuesta del `POST` (`pending_commands`) para reiniciar el temporizador del `GET`, evitando handshakes TLS redundantes.
  * **Backoff exponencial ante desconexión:** frente a caídas de red o DNS, espacia reintentos de `4 s` hasta `25 s`, evitando consumo elevado por reconexiones continuas.
  * **Refresco OLED por cambios (*dirty flag*):** evita escrituras I2C redundantes cuando las lecturas y estados no han variado.
* **Aplicación Móvil Android (`SmartGarden-Client-Android`):**
  * **Push en tiempo real por WebSockets (WSS):** consume telemetría desde Supabase Realtime en lugar de realizar polling HTTP continuo, minimizando despertares del radio celular/Wi-Fi.
  * **Respaldo controlado y ciclo de vida:** el fallback REST (`45 s`) opera únicamente cuando cae el canal WebSocket, y las suscripciones se gestionan acordes al ciclo de vida de la app.

---

## 🔐 Seguridad (ISO 27000), Integridad, Almacenamiento Temporal y Contingencia

### 1. Confidencialidad (ISO/IEC 27000)
* **Validación criptográfica TLS con CA:** las tres operaciones HTTPS del ESP32 (`POST /telemetry/`, `GET /commands/`, `POST /ack/`) validan el certificado del servidor de Vercel mediante `client.setCACert(ROOT_CA_CERT)` y reloj UTC sincronizado por NTP (`configTime`), mitigando ataques *Man-in-the-Middle (MitM)*. Validado en vivo en Velxio y listo para placa física. *(El certificado PEM incluido en `ROOT_CA_CERT` es público y no compromete secretos).*
* **Separación de autenticación:** el microcontrolador se autentica con `X-API-Key` dedicada de máquina; la aplicación Android autentica usuarios mediante **SimpleJWT** sobre HTTPS (`cleartextTrafficPermitted="false"`, `allowBackup="false"`) almacenando tokens en `EncryptedSharedPreferences` en modo *fail-closed*.
* **Política Zero-Leak:** ninguna credencial real (`IOT_API_KEY`, `WIFI_PASS`, `SUPABASE_PUBLISHABLE_KEY`) se almacena en el repositorio ni en el código de entrega; `smartgarden_esp32.ino` se distribuye con el placeholder `"TU_IOT_API_KEY"`.

### 2. Integridad de Datos y Comandos
* **Filtrado y validación de sensores:** media recortada de 5 muestras en ADC, acotamiento `constrain(0, 100)` y detección `isnan()` en DHT11 para descartar lecturas corruptas.
* **Listas blancas estrictas:** tanto la consola UART (`STATUS`, `STOP`, `AUTO`) con buffer fijo de `24` bytes como el parser remoto (`emergency_stop`, `modo_auto`, `bomba_agua`, `nebulizador`) rechazan cualquier instrucción fuera de catálogo.
* **Trazabilidad cerrada:** cada comando remoto exige confirmación explícita (`POST /api/iot/commands/<id>/ack/` → `HTTP 200`) seguida de un eco inmediato de telemetría (`HTTP 201`) que confirma el estado real del hardware en Supabase y Android.

### 3. Disponibilidad y Plan de Contingencia
* **Operación autónoma sin internet:** el Núcleo 1 mantiene el riego por histéresis, la protección térmica y la visualización local aunque se pierda Wi-Fi o falle el backend.
* **Prioridad de seguridad física (`E-STOP`):** el paro de emergencia (vía App, Web o Serial) anula inmediatamente ambos actuadores y prevalece sobre órdenes manuales y automáticas.
* **Tolerancia a fallos de periféricos:** si falla la pantalla SSD1306 en `setup()`, el nodo pasa a modo *headless* (`oledDisponible = false`) sin detener la ejecución; si falla el DHT11, el nebulizador pasa a `OFF` (*fail-safe*) mientras el riego por suelo continúa activo.
* **Reconexión automática extremo a extremo:** el ESP32 reintenta Wi-Fi cada `15 s` con backoff HTTP (`4 s → 25 s`); la app Android reconecta Supabase Realtime con backoff exponencial (`2 s → 60 s`) coordinado por `NetworkMonitor`, mostrando estado offline visible y respaldo REST.

### 4. Evaluación de Almacenamiento Temporal
* **En el microcontrolador (ESP32):** se implementó un **buffer circular FIFO estático de 30 lecturas** (`LecturaSensor bufferOffline[30]`, ~600 bytes en RAM). Esta decisión técnica evita la fragmentación de heap propia de arreglos dinámicos de `String` y elimina el desgaste prematuro de la memoria Flash/NVS ante cortes prolongados de red. Al recuperar conectividad, las lecturas se drenan automáticamente (`2` registros por ciclo) sin bloquear los comandos en tiempo real.
* **En la app Android:** incorpora caché local (`OfflineCacheManager`) y cola saliente FIFO (*Outbox*) persistente para retener comandos y estado en modo offline, sincronizando automáticamente al recuperar conexión.

### 5. Protección de Datos Personales (PII) y Compatibilidad Multi-Android
* **Minimización de datos (PII):** el ESP32 no captura, almacena ni transmite datos personales de usuarios; toda telemetría circula únicamente vinculada al identificador técnico `nodo_central_01` y variables ambientales. La identidad de los usuarios se mantiene aislada en Django/Supabase bajo control de acceso JWT.
* **Compatibilidad Android:** `SmartGarden-Client-Android` está construida en Kotlin puro con Jetpack Compose sin librerías nativas restringidas por ABI, garantizando ejecución uniforme en distintos dispositivos y arquitecturas Android (`arm64-v8a`, `armeabi-v7a`, `x86_64`).

---

## ✅ Matriz de Cumplimiento — Evaluación Sumativa Unidad 3 (`TI3042`)

| Criterio | Evidencia Implementada |
| :--- | :--- |
| **3.1.1** Envío de información segura | HTTPS/TLS con `setCACert(ROOT_CA_CERT)` + sincronización NTP, autenticación `X-API-Key`, política Zero-Leak y validación de integridad (`constrain`, `isnan`, `ACK`). |
| **3.1.2** Comunicación Serial segura | Lector UART no bloqueante con buffer `char` fijo (`24 B`), control de desbordamiento, filtrado de caracteres no imprimibles, lista blanca (`STATUS`, `STOP`, `AUTO`) y `payload` oculto fuera de `DEBUG_CALIBRACION`. |
| **3.1.3** Envío y recepción inalámbrica en microcontrolador | ESP32 Dual-Core Wi-Fi enviando telemetría por variación/latido (`POST 201`) y recibiendo comandos remotos (`GET`/`POST` + `ACK 200` + eco inmediato) con buffer offline FIFO de 30 lecturas. |
| **3.1.4** Conexión segura App Android ↔ IoT (ISO 27000) | App Android sobre HTTPS/WSS (`cleartextTrafficPermitted="false"`), SimpleJWT en `EncryptedSharedPreferences` (*fail-closed*), reconexión automática, Outbox offline y separación de capas vía Django/Supabase. |

---

### Diagnóstico de Logs TLS en Velxio (`-76` / `004C`)
* En el Monitor Serial de Velxio pueden aparecer líneas `[E][ssl_client.cpp:41] ... (-76) UNKNOWN ERROR CODE (004C)` junto a `[HTTP] POST telemetria -> Codigo: 201`.
* **Comportamiento esperado e inofensivo:** el firmware usa intencionalmente `HTTP/1.0` + `Connection: close` para evitar cuelgues de sockets en Velxio; Vercel cierra la conexión al entregar la respuesta `200`/`201` y `NetworkClientSecure` registra ese cierre en `available()`. Para ocultarlos en Arduino IDE, selecciona **Herramientas > Core Debug Level: None**.

---

## 👥 Equipo e Información Académica

* **Integrantes:** Alexander Cortés y Angelo Zamora
* **Asignatura:** Aplicaciones Móviles para IoT (`TI3042`)
* **Docente:** Sebastián Morales Torres
* **Evaluación:** Sumativa Unidad 3
