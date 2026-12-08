/*
 * ============================================================================
 * SMARTGARDEN IoT — FIRMWARE NODO ESP32 (Bidireccional + Buffer Offline)
 * ============================================================================
 * Descripción general:
 *   1. Mide 4 variables: temperatura, humedad ambiente, humedad de suelo y luz.
 *   2. Opera de forma autónoma con histéresis en bomba de agua y nebulizador.
 *   3. Recibe comandos remotos desde Django/Web/App (bomba, nebulizador,
 *      paro de emergencia E-STOP y retorno a modo automático) y confirma
 *      su ejecución mediante ACK.
 *   4. Almacena temporalmente hasta 15 lecturas en un buffer circular en RAM
 *      si se pierde el Wi-Fi o falla el servidor, sincronizándolas al reconectar.
 *   5. Muestra sensores, actuadores, estado Wi-Fi, E-STOP y cola offline en OLED.
 * ============================================================================
 */

// --- LIBRERÍAS REQUERIDAS ---
#include <Wire.h>              // Comunicación I2C para la pantalla OLED
#include <Adafruit_GFX.h>      // Librería gráfica base (texto, fuentes, coordenadas)
#include <Adafruit_SSD1306.h>  // Controlador de la pantalla OLED SSD1306 (128x64)
#include <DHT.h>               // Lectura del sensor digital de temp/humedad (DHT11)
#include <WiFi.h>              // Gestión de conectividad Wi-Fi en el ESP32
#include <HTTPClient.h>        // Cliente HTTP/HTTPS para peticiones POST
#include <WiFiClientSecure.h>  // Capa de transporte segura TLS/SSL (HTTPS)

// --- INTERRUPTORES DE ENTORNO ---
// true  = Usa constantes de calibración para el simulador Velxio.
// false = Usa constantes de calibración para los sensores físicos reales.
#define MODO_SIMULADOR    true

// true  = Muestra valores crudos (RAW) del ADC en Serial y desactiva envíos HTTP.
// false = Modo operativo normal (telemetría JSON + comandos remotos).
#define DEBUG_CALIBRACION false

// --- CONFIGURACIÓN DE RED Y BACKEND ---
const char*  WIFI_SSID     = "Wokwi-GUEST"; // Red Wi-Fi (2.4 GHz en placa física)
const char*  WIFI_PASS     = "";            // Contraseña Wi-Fi
const String BACKEND_BASE  = "https://smart-garden-api-django.vercel.app";
const String TELEMETRY_URL = BACKEND_BASE + "/api/iot/telemetry/"; // Endpoint de ingesta
const char*  IOT_API_KEY   = "TU_API_KEY";   // Clave para cabecera X-API-Key

// --- CONFIGURACIÓN PANTALLA OLED SSD1306 (Bus I2C: SDA=GPIO21, SCL=GPIO22) ---
#define SCREEN_WIDTH  128  // Ancho de pantalla en píxeles
#define SCREEN_HEIGHT 64   // Alto de pantalla en píxeles
#define OLED_RESET    -1   // -1 = comparte pin de reset con el microcontrolador
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// --- 1. DEFINICIÓN DE PINES SEGUROS (ESP32 DevKit V1) ---
#define DHTPIN  4      // GPIO4: pin digital de datos del DHT11
#define DHTTYPE DHT11  // Tipo de sensor DHT utilizado

// Se eligen pines de ADC1 porque ADC2 queda inhabilitado mientras el Wi-Fi está activo
const int pinHumedadSuelo = 34; // ADC1_CH6 (solo entrada): sensor de humedad del suelo
const int pinLuz          = 35; // ADC1_CH7 (solo entrada): sensor de luz / LDR

// Salidas digitales hacia etapa de potencia (transistores NPN 2N2222) y alarma sonora
const int pinBomba        = 25; // Control de activación de la bomba de agua
const int pinPiezo        = 26; // Buzzer piezoeléctrico (alerta térmica y de E-STOP)
const int pinNebulizador  = 27; // Control de activación del nebulizador

// --- 2. CONSTANTES DE CALIBRACIÓN (3 PUNTOS: 0%, 50%, 100%) ---
// Valores crudos de lectura analógica (12 bits: 0 a 4095) para mapeo lineal por tramos
#if MODO_SIMULADOR
  // Valores calibrados para los sliders del entorno virtual Velxio
  const int SUELO_SECO     = 0;
  const int SUELO_MEDIO    = 1725;
  const int SUELO_MOJADO   = 3933;

  // El sensor de luz simulado es inverso (mayor RAW = menor iluminación)
  const int LUZ_OSCURO     = 4095;
  const int LUZ_MEDIO      = 2037;
  const int LUZ_BRILLANTE  = 178;
#else
  // Valores de referencia para sensores físicos reales en laboratorio
  const int SUELO_SECO     = 3200;
  const int SUELO_MEDIO    = 2200;
  const int SUELO_MOJADO   = 1200;

  const int LUZ_OSCURO     = 200;
  const int LUZ_MEDIO      = 2000;
  const int LUZ_BRILLANTE  = 3800;
#endif

// --- 3. UMBRALES DE CONTROL AUTÓNOMO CON HISTÉRESIS ---
// La banda muerta evita encendidos/apagados constantes por ruido en los sensores
const int   BOMBA_ON_HUMEDAD   = 30;   // Enciende bomba si humedad de suelo < 30%
const int   BOMBA_OFF_HUMEDAD  = 45;   // Apaga bomba al alcanzar >= 45%
const float NEB_ON_TEMP        = 35.0; // Enciende nebulizador si temperatura > 35.0 °C
const float NEB_OFF_TEMP       = 32.0; // Apaga nebulizador al bajar a <= 32.0 °C

// --- 4. ESTADO GLOBAL, CONTROL REMOTO Y BUFFER OFFLINE ---
DHT dht(DHTPIN, DHTTYPE);       // Instancia del sensor DHT11
bool estadoBomba       = false; // Estado lógico actual de la bomba
bool estadoNebulizador = false; // Estado lógico actual del nebulizador

// Banderas de prioridad remota:
// - Si modoManual* es true, el ciclo automático no sobrescribe la orden enviada desde la web/app.
// - Si paroEmergencia es true, ambos actuadores se mantienen forzados en OFF.
bool modoManualBomba       = false;
bool modoManualNebulizador = false;
bool paroEmergencia        = false;

// Buffer circular FIFO en RAM para almacenamiento temporal offline (Paso 5)
const int MAX_BUFFER_OFFLINE = 15;       // Capacidad máxima de lecturas retenidas sin red
String bufferOffline[MAX_BUFFER_OFFLINE]; // Arreglo que guarda los JSON pendientes
int bufInicio   = 0;                     // Índice del elemento más antiguo por enviar
int bufCantidad = 0;                     // Cantidad actual de lecturas almacenadas

// Temporizadores no bloqueantes (evitan pausar el sistema con delay() dentro del loop)
unsigned long ultimoCicloLectura  = 0;
unsigned long ultimoEnvioHTTP     = 0;
unsigned long ultimoReintentoWiFi = 0;

const unsigned long INTERVALO_LECTURA_MS = 2000;  // Sensores, control y OLED cada 2 s
const unsigned long INTERVALO_ENVIO_MS   = 5000;  // Envío HTTP POST y chequeo de comandos cada 5 s
const unsigned long INTERVALO_WIFI_MS    = 15000; // Reintento de reconexión Wi-Fi cada 15 s

/**
 * Convierte una lectura analógica RAW (0-4095) a porcentaje (0-100%) mediante
 * interpolación lineal por dos tramos: [p0..p50] -> 0..50% y [p50..p100] -> 50..100%.
 * Funciona tanto con sensores directos (p0 < p100) como inversos (p0 > p100).
 */
int mapearTresPuntos(int valor, int p0, int p50, int p100) {
  float resultado;
  if (p0 < p100) {
    // Respuesta directa
    if (valor <= p50) {
      resultado = (float)(valor - p0) * 50.0 / (p50 - p0);
    } else {
      resultado = 50.0 + (float)(valor - p50) * 50.0 / (p100 - p50);
    }
  } else {
    // Respuesta inversa
    if (valor >= p50) {
      resultado = (float)(p0 - valor) * 50.0 / (p0 - p50);
    } else {
      resultado = 50.0 + (float)(p50 - valor) * 50.0 / (p50 - p100);
    }
  }
  return constrain((int)round(resultado), 0, 100);
}

/**
 * Almacena un payload JSON en el buffer circular en RAM cuando no hay Wi-Fi
 * o falla la petición HTTP. Si el buffer alcanza MAX_BUFFER_OFFLINE, sobrescribe
 * el registro más antiguo para mantener siempre las lecturas más recientes.
 */
void guardarEnBufferOffline(const String& payload) {
  int idx = (bufInicio + bufCantidad) % MAX_BUFFER_OFFLINE;
  if (bufCantidad == MAX_BUFFER_OFFLINE) {
    // Avanza el puntero de inicio (descarta el registro más viejo: política FIFO)
    bufInicio = (bufInicio + 1) % MAX_BUFFER_OFFLINE;
  } else {
    bufCantidad++;
  }
  bufferOffline[idx] = payload;
  Serial.print("[OFFLINE] Guardado en buffer local (");
  Serial.print(bufCantidad);
  Serial.println(" pendientes)");
}

/**
 * Intenta conectar a la red Wi-Fi en modo estación (cliente) por un máximo de 10 s.
 * Si no logra conectar, el ESP32 sigue operando de manera autónoma en modo local.
 */
void conectarWiFiInicial() {
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  Serial.print("Conectando a Wi-Fi");
  unsigned long inicio = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - inicio < 10000) {
    delay(500);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.print("\nWi-Fi conectado. IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\nSin Wi-Fi por ahora. Operando en modo local autónomo.");
  }
}

/**
 * Envía confirmación (ACK) al backend Django indicando que el comando con ID `cmdId`
 * ya fue ejecutado físicamente en el microcontrolador.
 */
void confirmarComandoACK(int cmdId) {
  if (WiFi.status() != WL_CONNECTED || cmdId <= 0) return;

  WiFiClientSecure client;
  client.setInsecure(); // Omite verificación de certificado CA para simplicidad en prototipo
  HTTPClient http;
  http.setTimeout(5000);

  String ackUrl = BACKEND_BASE + "/api/iot/commands/" + String(cmdId) + "/ack/";
  if (!http.begin(client, ackUrl)) return;

  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-API-Key", IOT_API_KEY);
  int code = http.POST("{}"); // Marca el comando como 'executed' en PostgreSQL
  Serial.print("[CMD] ACK enviado para ID ");
  Serial.print(cmdId);
  Serial.print(" -> HTTP ");
  Serial.println(code);
  http.end();
}

/**
 * Aplica el estado lógico de los actuadores a los pines físicos del ESP32.
 * El paro de emergencia tiene máxima prioridad y fuerza ambos pines a LOW.
 */
void aplicarActuadoresFisicos() {
  if (paroEmergencia) {
    estadoBomba = false;
    estadoNebulizador = false;
  }
  digitalWrite(pinBomba, estadoBomba ? HIGH : LOW);
  digitalWrite(pinNebulizador, estadoNebulizador ? HIGH : LOW);
}

/**
 * Parser ligero (sin dependencias externas) que extrae y ejecuta cada objeto del
 * arreglo "pending_commands" retornado por Django en la respuesta del POST de telemetría.
 * Soporta: emergency_stop, modo_auto, bomba_agua y nebulizador.
 */
void procesarComandosPendientes(const String& respuesta) {
  int posArray = respuesta.indexOf("\"pending_commands\"");
  if (posArray < 0) return; // No hay bloque de comandos en la respuesta

  int cursor = posArray;
  while (true) {
    // 1. Extrae el identificador numérico del comando ("id": 123)
    int idKey = respuesta.indexOf("\"id\":", cursor);
    if (idKey < 0) break;

    int idStart = idKey + 5;
    while (idStart < respuesta.length() && respuesta[idStart] == ' ') idStart++;
    int cmdId = respuesta.substring(idStart).toInt();

    // 2. Extrae el nombre del comando ("comando": "bomba_agua")
    int cmdKey = respuesta.indexOf("\"comando\":", idStart);
    if (cmdKey < 0) break;
    int q1 = respuesta.indexOf("\"", cmdKey + 10);
    int q2 = respuesta.indexOf("\"", q1 + 1);
    if (q1 < 0 || q2 < 0) break;
    String comando = respuesta.substring(q1 + 1, q2);

    // 3. Extrae el valor booleano ("valor": true/false)
    int valKey = respuesta.indexOf("\"valor\":", q2);
    if (valKey < 0) break;
    String valChunk = respuesta.substring(valKey + 8, valKey + 15);
    bool valor = (valChunk.indexOf("true") >= 0);

    Serial.print("[CMD] Recibido #");
    Serial.print(cmdId);
    Serial.print(": ");
    Serial.print(comando);
    Serial.print(" = ");
    Serial.println(valor ? "ON" : "OFF");

    // 4. Aplica la lógica según el tipo de instrucción recibida
    if (comando == "emergency_stop") {
      paroEmergencia = valor;
      if (paroEmergencia) {
        modoManualBomba = false;
        modoManualNebulizador = false;
        tone(pinPiezo, 600, 600); // Tono grave de 600 ms indicando paro de emergencia
      }
    } else if (comando == "modo_auto") {
      // Libera el control manual y devuelve la gestión a los umbrales de sensores
      paroEmergencia = false;
      modoManualBomba = false;
      modoManualNebulizador = false;
    } else if (comando == "bomba_agua" && !paroEmergencia) {
      modoManualBomba = true;
      estadoBomba = valor;
    } else if (comando == "nebulizador" && !paroEmergencia) {
      modoManualNebulizador = true;
      estadoNebulizador = valor;
    }

    // 5. Ejecuta en hardware inmediatamente y confirma con ACK al servidor
    aplicarActuadoresFisicos();
    confirmarComandoACK(cmdId);
    cursor = valKey + 8; // Avanza el cursor para buscar si hay otro comando en el arreglo
  }
}

/**
 * Envía un JSON de telemetría vía HTTPS POST hacia Django.
 * - revisarComandos = true: inspecciona la respuesta para ejecutar comandos pendientes.
 * - revisarComandos = false: usado al vaciar el buffer offline para no reprocesar comandos.
 * Retorna true si el servidor respondió 2xx (éxito), false en caso contrario.
 */
bool enviarPayloadHTTP(const String& payload, bool revisarComandos) {
  if (WiFi.status() != WL_CONNECTED) {
    return false;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(8000); // 8 s para tolerar arranques en frío (cold starts) de Vercel

  if (!http.begin(client, TELEMETRY_URL)) {
    Serial.println("[HTTP] Error al inicializar URL");
    return false;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-API-Key", IOT_API_KEY);

  int codigoHTTP = http.POST(payload);
  bool exito = (codigoHTTP >= 200 && codigoHTTP < 300);

  if (codigoHTTP > 0) {
    Serial.print("[HTTP] POST enviado - Código: ");
    Serial.println(codigoHTTP);
    if (exito && revisarComandos) {
      String body = http.getString();
      procesarComandosPendientes(body);
    }
  } else {
    Serial.print("[HTTP] Error de envío: ");
    Serial.println(http.errorToString(codigoHTTP));
  }

  http.end(); // Libera sockets y memoria dinámica
  return exito;
}

/**
 * Vacía progresivamente las lecturas retenidas en el buffer offline cuando vuelve el Wi-Fi.
 * Envía un máximo de 3 registros por ciclo para no bloquear la lectura de sensores ni el OLED.
 */
void sincronizarBufferOffline() {
  if (bufCantidad == 0 || WiFi.status() != WL_CONNECTED) return;

  Serial.print("[OFFLINE] Sincronizando ");
  Serial.print(bufCantidad);
  Serial.println(" lectura(s) almacenadas...");

  int enviados = 0;
  while (bufCantidad > 0 && enviados < 3) {
    if (enviarPayloadHTTP(bufferOffline[bufInicio], false)) {
      bufInicio = (bufInicio + 1) % MAX_BUFFER_OFFLINE;
      bufCantidad--;
      enviados++;
    } else {
      break; // Si la red vuelve a caer, detiene el vaciado y conserva el resto
    }
  }
}

/**
 * Construye el string JSON con la estructura esperada por TelemetryLogSerializer en Django.
 * Incluye el identificador de nodo ("nodo_central_01"), 4 sensores y 2 actuadores.
 */
String construirJSON(bool dhtValido, float temp, float humAmb, int humSuelo, int luz) {
  String json = "{\"nodo\":\"nodo_central_01\",\"sensores\":{\"temperatura\":";
  json += dhtValido ? String(temp, 1) : "null";
  json += ",\"humedadAmbiente\":";
  json += dhtValido ? String((int)humAmb) : "null";
  json += ",\"humedadSuelo\":";
  json += String(humSuelo);
  json += ",\"luzSolar\":";
  json += String(luz);
  json += "},\"actuadores\":{\"bombaAgua\":";
  json += estadoBomba ? "true" : "false";
  json += ",\"nebulizador\":";
  json += estadoNebulizador ? "true" : "false";
  json += "}}";
  return json;
}

/**
 * Configuración inicial ejecutada una sola vez al encender el ESP32.
 */
void setup() {
  Serial.begin(115200); // Inicia comunicación serial para depuración y monitoreo
  dht.begin();          // Inicializa el sensor DHT11

  // Configura el ADC interno a 12 bits (0-4095) y atenuación de 11 dB (hasta ~3.3 V)
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  // Inicializa salidas de actuadores apagadas por seguridad (fail-safe en arranque)
  pinMode(pinBomba, OUTPUT);
  pinMode(pinPiezo, OUTPUT);
  pinMode(pinNebulizador, OUTPUT);
  digitalWrite(pinBomba, LOW);
  digitalWrite(pinPiezo, LOW);
  digitalWrite(pinNebulizador, LOW);

  // Inicia bus I2C (SDA=21, SCL=22) y pantalla OLED en dirección 0x3C
  Wire.begin(21, 22);
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println(F("Fallo al iniciar SSD1306"));
    for (;;); // Detiene ejecución si no hay pantalla OLED conectada
  }

  // Pantalla de arranque
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println("SmartGarden Init");
  display.println("Conectando WiFi...");
  display.display();

  conectarWiFiInicial();
  display.clearDisplay();
}

/**
 * Bucle principal no bloqueante gobernado por millis().
 */
void loop() {
  unsigned long ahora = millis();

  // --- 0. RECONEXIÓN WI-FI AUTOMÁTICA EN SEGUNDO PLANO ---
  if (WiFi.status() != WL_CONNECTED && (ahora - ultimoReintentoWiFi >= INTERVALO_WIFI_MS)) {
    ultimoReintentoWiFi = ahora;
    Serial.println("[WiFi] Reintentando conexión...");
    WiFi.reconnect();
  }

  // Ejecuta el ciclo de lectura, control y pantalla cada 2 segundos
  if (ahora - ultimoCicloLectura < INTERVALO_LECTURA_MS) {
    return;
  }
  ultimoCicloLectura = ahora;

  // --- 1. LECTURA Y CALIBRACIÓN DE SENSORES ---
  float temperaturaC = dht.readTemperature();
  float humedadAmbiente = dht.readHumidity();
  bool dhtValido = !(isnan(temperaturaC) || isnan(humedadAmbiente)); // Detecta fallos del DHT11

  int rawLuz = analogRead(pinLuz);
  int rawSuelo = analogRead(pinHumedadSuelo);

  int porcentajeLuz = mapearTresPuntos(rawLuz, LUZ_OSCURO, LUZ_MEDIO, LUZ_BRILLANTE);
  int porcentajeHumedadSuelo = mapearTresPuntos(rawSuelo, SUELO_SECO, SUELO_MEDIO, SUELO_MOJADO);

  if (DEBUG_CALIBRACION) {
    Serial.print("RAW Suelo: "); Serial.print(rawSuelo);
    Serial.print(" ("); Serial.print(porcentajeHumedadSuelo); Serial.print("%) | ");
    Serial.print("RAW Luz: "); Serial.print(rawLuz);
    Serial.print(" ("); Serial.print(porcentajeLuz); Serial.println("%)");
  }

  // --- 2. LÓGICA DE ACTUACIÓN (RESPETANDO E-STOP Y MODO MANUAL REMOTO) ---
  if (!paroEmergencia) {
    // Bomba en modo automático (solo actúa si no fue tomada manualmente desde la web/app)
    if (!modoManualBomba) {
      if (porcentajeHumedadSuelo < BOMBA_ON_HUMEDAD) {
        estadoBomba = true;
      } else if (porcentajeHumedadSuelo >= BOMBA_OFF_HUMEDAD) {
        estadoBomba = false;
      }
    }

    // Nebulizador en modo automático con fallo seguro si falla el sensor DHT11
    if (!modoManualNebulizador) {
      if (!dhtValido) {
        estadoNebulizador = false;
      } else if (temperaturaC > NEB_ON_TEMP) {
        estadoNebulizador = true;
        tone(pinPiezo, 1000, 400); // Alerta sonora de 1 kHz por alta temperatura
      } else if (temperaturaC <= NEB_OFF_TEMP) {
        estadoNebulizador = false;
      }
    }
  }
  aplicarActuadoresFisicos();

  // --- 3. ACTUALIZACIÓN DE PANTALLA OLED ---
  display.clearDisplay();
  display.setTextSize(1);

  // Fila 1: Temperatura y etiqueta [STOP] si el paro de emergencia está activo
  display.setCursor(0, 0);
  display.print("Temp: ");
  if (dhtValido) {
    display.print(temperaturaC, 1);
    display.print(" C");
  } else {
    display.print("Error DHT");
  }
  if (paroEmergencia) display.print(" [STOP]");

  // Fila 2: Luz solar
  display.setCursor(0, 12);
  display.print("Luz:  ");
  display.print(porcentajeLuz);
  display.print(" %");

  // Fila 3: Humedad del suelo
  display.setCursor(0, 24);
  display.print("H.Suelo: ");
  display.print(porcentajeHumedadSuelo);
  display.print(" %");

  // Fila 4: Humedad ambiente + indicador Q:n si hay lecturas retenidas en cola offline
  display.setCursor(0, 36);
  display.print("H.Amb:  ");
  if (dhtValido) {
    display.print((int)humedadAmbiente);
    display.print(" %");
  } else {
    display.print("--");
  }
  if (bufCantidad > 0) {
    display.print(" Q:");
    display.print(bufCantidad);
  }

  // Fila 5: Barra de estado de Bomba (B), Nebulizador (N) y Wi-Fi (W)
  display.setCursor(0, 52);
  display.print("B:");
  display.print(estadoBomba ? "ON " : "OFF");
  display.print(" N:");
  display.print(estadoNebulizador ? "ON" : "OFF");
  display.print(" W:");
  display.print(WiFi.status() == WL_CONNECTED ? "OK" : "--");

  display.display();

  // --- 4. ENVÍO DE TELEMETRÍA + SINCRONIZACIÓN OFFLINE ---
  if (!DEBUG_CALIBRACION) {
    String payload = construirJSON(dhtValido, temperaturaC, humedadAmbiente, porcentajeHumedadSuelo, porcentajeLuz);
    Serial.println(payload);

    // Envía cada 5 s solo si el DHT leyó bien (evita HTTP 400 por temperatura null)
    if (dhtValido && (ahora - ultimoEnvioHTTP >= INTERVALO_ENVIO_MS)) {
      ultimoEnvioHTTP = ahora;

      // 1) Intenta vaciar lecturas antiguas retenidas en el buffer local
      sincronizarBufferOffline();

      // 2) Envía la lectura actual (y revisa comandos pendientes); si falla, la guarda en buffer
      if (!enviarPayloadHTTP(payload, true)) {
        guardarEnBufferOffline(payload);
      }
    }
  }
}
