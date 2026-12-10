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
  * Transporte HTTPS sobre **`HTTP/1.0` + `Connection: close` + `client.stop()`**, autenticado mediante cabecera `X-API-Key` y validación de cadena TLS (`setCACert(ROOT_CA_CERT)`) respaldada por reloj UTC sincronizado vía **NTP** (`configTime()`).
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
const String BACKEND_BASE  = "[https://smart-garden-api-django.vercel.app](https://smart-garden-api-django.vercel.app)";
const char*  IOT_API_KEY   = "IOT_API_KEY"; // Reemplazar localmente con la clave privada X-API-Key
