# SmartGarden IoT — Firmware ESP32

Firmware desarrollado en C/C++ (Arduino IDE) para la placa **ESP32 DevKit V1**, encargado de la lectura física de sensores ambientales, visualización local en LCD 16x2 I2C, control de actuadores (motores DC vía transistores + buzzer) y sincronización Wi-Fi en tiempo real con **Firebase Realtime Database**.

---

## 🔌 Diagrama de Conexiones y Pines (Pinout)

| Componente | Tipo | Pin ESP32 | Descripción |
| :--- | :--- | :--- | :--- |
| **DHT11 / DHT22** | Sensor Digital | **GPIO 15 (D15)** | Temperatura y Humedad Ambiental (`DHT11` físico azul, `DHT22` en Velxio) |
| **Fotoresistencia (LDR)** | Sensor Analógico | **GPIO 35 (ADC1)** | Medición de luminosidad / radiación solar (`0 - 100%`) |
| **Humedad de Suelo** | Sensor Analógico | **GPIO 34 (ADC1)** | Medición de humedad del sustrato *(se usa ADC1 para no chocar con el Wi-Fi)* |
| **Motor DC 1 (Bomba)** | Actuador Digital | **GPIO 25 (D25)** | Bomba de agua (conectar vía transistor + resistencia de base + diodo `1N4007`) |
| **Piezo / Buzzer** | Actuador Sonoro | **GPIO 26 (D26)** | Alarma sonora por calor crítico (`> 35°C`) o riesgo de helada (`<= 0°C`) |
| **Motor DC 2 (Nebulizador)** | Actuador Digital | **GPIO 27 (D27)** | Simula dosificador / nebulizador (vía transistor + resistencia + diodo `1N4007`) |
| **Pantalla LCD 16x2 I2C** | Bus I2C (`0x27`) | **GPIO 21 / 22** | `SDA -> GPIO 21`, `SCL -> GPIO 22` |
| **LED de Estado** | Indicador Visual | **GPIO 2** | LED integrado (Encendido = Wi-Fi conectado) |

---

## 📚 Librerías Requeridas (Arduino IDE)

Instala estas librerías desde el **Gestor de Bibliotecas** (`Ctrl+Shift+I`):
- `LiquidCrystal I2C` (ej. Frank de Brabander)
- `DHT sensor library` (Adafruit)
- `Adafruit Unified Sensor` (Adafruit)

*(Las librerías `WiFi.h`, `HTTPClient.h` y `Wire.h` ya vienen incluidas con el paquete de placa ESP32).*

---

## ⚙️ Configuración Rápida antes de Subir

En [smartgarden_esp32.ino](smartgarden_esp32.ino), edita únicamente:

```cpp
// 1. Red Wi-Fi (usa el Hotspot 2.4 GHz de tu celular en el laboratorio)
const char* WIFI_SSID     = "TU_RED_WIFI";
const char* WIFI_PASSWORD = "TU_PASSWORD_WIFI";

// 2. Usuario de SmartGarden (en minúsculas, igual que en la App y Web)
const char* SMARTGARDEN_USUARIO = "sicosis3dfx";

// 3. Tipo de sensor DHT
#define DHTTYPE DHT11 // Usa DHT11 para el sensor azul físico, o DHT22 en Velxio
```

---

## 📡 Protocolo en Tiempo Real (Firebase RTDB)

Cada 2 segundos, el ESP32 realiza:
1. **`PATCH /telemetria/<SMARTGARDEN_USUARIO>/actual.json`**: publica `temperatura`, `humedad` (suelo), `humedadAmbiente`, `luz` y `nodo`.
2. **`GET /telemetria/<SMARTGARDEN_USUARIO>/actuadores.json`**: lee `bombaAgua`, `nebulizador` y `paradaEmergencia` fijados desde la Web o la App Android.
   * Si `paradaEmergencia` es `true`, apaga inmediatamente ambos motores y muestra `PARADA EMERGENC.` en el LCD.

---

## 🛠️ Instrucciones de Flasheo (Arduino IDE)

1. Abre **Arduino IDE** (versión 2.x recomendada).
2. Ve a **Archivo** > **Preferencias** y en *Gestor de URLs Adicionales de Tarjetas* añade:
   ```text
   https://raw.githubusercontent.com/espressif/arduino-esp32/gh-pages/package_esp32_index.json
   ```
3. En **Herramientas** > **Placa**, selecciona **ESP32 Dev Module**.
4. Conecta el ESP32 por USB y selecciona el puerto COM correspondiente.
5. Haz clic en **Subir (Upload)** y abre el **Monitor Serie** a `115200 baudios`.


Qué incluye este firmware unificado:
Tus sensores y pines reales (compatibles con Wi-Fi):
DHT11 (sensor azul físico) en GPIO 15 (con comentario para cambiar a DHT22 si pruebas en Velxio).
LDR (Luz) en GPIO 35 (ADC1).
Humedad de Suelo movido a GPIO 34 (ADC1, evitando el GPIO 2 para que el Wi-Fi no bloquee la lectura).
LCD 16x2 I2C (0x27) en SDA -> GPIO 21 / SCL -> GPIO 22.
Resistencia a fallos: si el DHT falla una lectura puntual, conserva el último valor válido en lugar de congelar el bucle.
Control híbrido (Autónomo + Remoto desde Web/Android):
Motor DC 1 (GPIO 25 — Bomba): se enciende si la Web/App activa bombaAgua o si el suelo baja de 30%.
Motor DC 2 (GPIO 27 — Nebulizador): se enciende si la Web/App activa nebulizador o si la temperatura supera 35.0°C.
Piezo (GPIO 26): alarma sonora por calor crítico (> 35°C) o riesgo de helada (<= 0°C).
Parada de Emergencia (paradaEmergencia): si la activas en la Web o Android, corta ambos motores y el buzzer al instante y muestra PARADA EMERGENC. en el LCD.
Sincronización con Firebase (PATCH + GET):
Publica los sensores cada 2 segundos en /telemetria/sicosis3dfx/actual.json usando PATCH (sin pisar otros campos) y lee los actuadores de /telemetria/sicosis3dfx/actuadores.json.