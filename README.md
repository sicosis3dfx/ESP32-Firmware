# SmartGarden IoT — Firmware ESP32 (`nodo_central_01` v4)

Firmware desarrollado en C/C++ (Arduino / FreeRTOS) para la placa **ESP32 DevKit V1**, con arquitectura **Dual-Core** de baja latencia para lectura de sensores ambientales, visualización local en pantalla **OLED SSD1306**, control autónomo y remoto de actuadores, almacenamiento temporal offline y comunicación segura **HTTPS** hacia el backend **Django REST (Vercel) + Supabase**.

* **Simulación en Vivo (Velxio):** [https://velxio.dev/estebanescaratedual/smartgarden/](https://velxio.dev/estebanescaratedual/smartgarden/)

---

## 🏗️ Arquitectura Dual-Core FreeRTOS

El firmware separa físicamente las tareas de tiempo real de las operaciones de red para evitar congelamientos durante handshakes TLS:

* **Núcleo 1 (`loop()` — Tiempo Real Hardware):**
  * Muestreo ADC de 12 bits (`ADC_11db`) cada `300 ms` con **media recortada de 5 muestras** (descarta mínimo y máximo, promedia los 3 centrales).
  * Lectura de `DHT11` cada `1000 ms` en simulador (`force = true`) o `2050 ms` en hardware físico, con validación `isnan()` (*fail-safe* de nebulizador si el sensor falla).
  * Control autónomo con histéresis y jerarquía estricta: **`E-STOP` > `modoManual*` (remoto) > Control autónomo**.
    * **Bomba de agua:** ON si humedad de suelo `< 30%`, OFF si `>= 45%`.
    * **Nebulizador:** ON si temperatura `> 35.0 °C` (con alerta sonora única en piezo), OFF si `<= 32.0 °C`.
  * Refresco de pantalla OLED optimizado mediante *dirty flag* (solo escribe por I2C cuando cambia algún dato visible).

* **Núcleo 0 (`tareaRedCore0` — Pila 10 KB dedicada a Red/TLS):**
  * Transporte HTTPS sobre **`HTTP/1.0` + `Connection: close` + `client.stop()`** autenticado con cabecera `X-API-Key`.
  * **Envío por variación:** Dispara `POST /api/iot/telemetry/` ante cambios relevantes (cooldown mínimo `700 ms`) o latido periódico cada `5000 ms`.
  * **Control bidireccional con ACK:** Lee `pending_commands` desde la respuesta del `POST` (y polling complementario `GET /api/iot/commands/?nodo=...` cada `3000 ms`), encola hacia el Núcleo 1 mediante spinlock `portMUX_TYPE`, confirma con `POST /api/iot/commands/<id>/ack/` y envía un **eco inmediato** de telemetría tras aplicar el GPIO (`80 ms`).
  * **Buffer Offline FIFO estático:** Arreglo de `30` estructuras `LecturaSensor` en RAM (~600 bytes fijos, sin fragmentación de heap) con drenaje progresivo al recuperar conectividad.
  * **Backoff exponencial:** Pausa reintentos ante fallos de red/DNS (`4 s → 8 s → 16 s → 25 s`) sin bloquear nunca el Núcleo 1.

---

## 🔌 Diagrama de Conexiones y Pines (ESP32 DevKit V1)

| Componente | Pin ESP32 | Notas Técnicas |
| :--- | :--- | :--- |
| **Sensor DHT11 (Temp / Hum. Amb.)** | `GPIO 4` | Pin digital de datos |
| **Sensor Humedad de Suelo** | `GPIO 34` | `ADC1_CH6` (solo entrada; bloque ADC1 sin conflicto con Wi-Fi) |
| **Fotoresistencia / LDR** | `GPIO 35` | `ADC1_CH7` (solo entrada; bloque ADC1 sin conflicto con Wi-Fi) |
| **Actuador Bomba de Agua** | `GPIO 25` | Salida digital hacia etapa de potencia NPN `2N2222` (arranque `LOW`) |
| **Buzzer Piezoeléctrico** | `GPIO 26` | Alerta sonora por alta temperatura y tono grave en `E-STOP` |
| **Actuador Nebulizador** | `GPIO 27` | Salida digital hacia etapa de potencia NPN `2N2222` (arranque `LOW`) |
| **Pantalla OLED SSD1306 (128×64)** | `GPIO 21` / `GPIO 22` | Bus I2C (`SDA = 21`, `SCL = 22`, dirección `0x3C`) |

---

## 📚 Librerías Requeridas (Arduino IDE / Velxio)

Instala desde el **Gestor de Bibliotecas**:
* `Adafruit GFX Library`
* `Adafruit SSD1306`
* `DHT sensor library` (Adafruit)
* `Adafruit Unified Sensor` (dependencia de DHT)

*(Las librerías `WiFi.h`, `HTTPClient.h`, `WiFiClientSecure.h` y `Wire.h` vienen incluidas en el core de ESP32).*

---

## ⚙️ Configuración y Portabilidad (Simulador ↔ Placa Física)

En [smartgarden_esp32.ino](smartgarden_esp32.ino), configura únicamente las constantes de entorno antes de compilar:

```cpp
// --- INTERRUPTORES DE ENTORNO ---
#define MODO_SIMULADOR    true   // true = Velxio | false = sensores físicos en laboratorio
#define DEBUG_CALIBRACION false  // true = imprime RAW del ADC en Serial y pausa envío HTTP

// --- CONFIGURACIÓN DE RED, NODO Y BACKEND ---
const char*  WIFI_SSID     = "Wokwi-GUEST"; // Red 2.4 GHz en placa física
const char*  WIFI_PASS     = "";            // Contraseña Wi-Fi local
const String NODO_ID       = "nodo_central_01";
const String BACKEND_BASE  = "https://smart-garden-api-django.vercel.app";
const char*  IOT_API_KEY   = "IOT_API_KEY"; // Reemplazar localmente con la clave privada X-API-Key
```

### Política de Secretos (Zero-Leak / ISO 27000)
* **Nunca** subas la clave real de `IOT_API_KEY` ni contraseñas reales de Wi-Fi (`WIFI_SSID` / `WIFI_PASS`) al repositorio Git ni al entregable académico.
* En el código versionado se mantiene el placeholder `"IOT_API_KEY"`; al ejecutar en **Velxio** o flashear una placa física, reemplaza localmente la constante con tu clave configurada en Vercel.

### Arquitectura 1:1 (Un Dispositivo por Maceta / Planta)
* En el modelo de datos del sistema (`GardenModule` ↔ `UserPlant`), la vinculación es **1 a 1**: en un despliegue físico real corresponde a **un módulo ESP32 dedicado por cada maceta/planta**.
* Este firmware tiene configurado `NODO_ID = "nodo_central_01"`, el cual se encuentra afiliado en la base de datos al módulo principal del usuario **`admin`**.
* Para conectar una segunda planta física o una instancia adicional en el simulador (del mismo usuario o de otra cuenta), se debe registrar un nuevo `nodo_id` único en su `GardenModule` (por ejemplo, **`nodo_central_02`**) y actualizar únicamente la constante `NODO_ID` en esa placa, manteniendo la misma `IOT_API_KEY`.

### Paso a Hardware Físico Real
1. Cambia `#define MODO_SIMULADOR` a `false` para activar las curvas de calibración de 3 puntos (`0%`, `50%`, `100%`) de sensores físicos reales.
2. Configura `WIFI_SSID` y `WIFI_PASS` con una red **Wi-Fi 2.4 GHz**.
3. Opcionalmente activa `#define DEBUG_CALIBRACION true` y abre el Monitor Serial a `115200` baudios para ajustar las constantes `SUELO_*` y `LUZ_*` según tu sustrato y LDR.

### Diagnóstico de Logs TLS en Velxio (`-76` / `004C`)
* En el Monitor Serial de Velxio (o Arduino IDE con *Core Debug Level* alto) pueden aparecer mensajes `[E][ssl_client.cpp:41] ... (-76) UNKNOWN ERROR CODE (004C)` seguidos de `[HTTP] POST telemetría -> Código: 201`.
* **Es un comportamiento esperado e inofensivo:** El firmware usa intencionalmente `HTTP/1.0` + `Connection: close` para evitar cuelgues de sockets TLS en Velxio. Vercel cierra el socket inmediatamente al terminar de enviar la respuesta `200`/`201`, y `NetworkClientSecure` registra ese cierre al verificar `available()` tras leer el cuerpo.
* Si deseas ocultar esos mensajes internos de diagnóstico al compilar en Arduino IDE, selecciona **Herramientas > Core Debug Level: None**.

---

## 👥 Equipo e Información Académica

* **Integrantes:** Alexander Cortés y Angelo Zamora
* **Asignatura:** Aplicaciones Móviles para IoT (`TI3042`)
* **Docente:** Sebastián Morales Torres
* **Evaluación:** Sumativa Unidad 3

