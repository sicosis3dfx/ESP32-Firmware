/*
 * ============================================================================
 * SMARTGARDEN IoT — FIRMWARE NODO ESP32 (v4: Dual-Core FreeRTOS + Baja Latencia)
 * ============================================================================
 * Arquitectura desacoplada en 2 núcleos:
 *   - Núcleo 1 (loop): Sensores (ADC 300 ms, DHT11 sin bloqueo de caché),
 *     control autónomo con histéresis, actuadores y refresco OLED inmediato.
 *   - Núcleo 0 (tareaRedCore0): Wi-Fi, HTTPS/TLS (HTTP/1.0 + Connection: close),
 *     envío por cambio, polling de comandos, ACK, eco inmediato y buffer offline.
 * ============================================================================
 */

#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <DHT.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <math.h>

// --- INTERRUPTORES DE ENTORNO ---
#define MODO_SIMULADOR    true   // true = Velxio | false = sensores físicos
#define DEBUG_CALIBRACION false  // true = imprime RAW del ADC y pausa HTTP

// --- CONFIGURACIÓN DE RED, NODO Y BACKEND ---
const char*  WIFI_SSID     = "Wokwi-GUEST";
const char*  WIFI_PASS     = "";
const String NODO_ID       = "nodo_central_01";
const String BACKEND_BASE  = "https://smart-garden-api-django.vercel.app";
const String TELEMETRY_URL = BACKEND_BASE + "/api/iot/telemetry/";
const String COMMANDS_URL  = BACKEND_BASE + "/api/iot/commands/?nodo=" + NODO_ID;
const char*  IOT_API_KEY = "pziP3UQnhEHCgSuvc7BVdXbF29JwMOe8"; // Clave enviada en X-API-Key

// --- CONFIGURACIÓN OLED SSD1306 (I2C: SDA=GPIO21, SCL=GPIO22) ---
#define SCREEN_WIDTH  128
#define SCREEN_HEIGHT 64
#define OLED_RESET    -1
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// --- 1. PINES SEGUROS (ESP32 DevKit V1) ---
#define DHTPIN  4
#define DHTTYPE DHT11

const int pinHumedadSuelo = 34; // ADC1_CH6
const int pinLuz          = 35; // ADC1_CH7
const int pinBomba        = 25; // Transistor 2N2222 (bomba)
const int pinPiezo        = 26; // Buzzer piezoeléctrico
const int pinNebulizador  = 27; // Transistor 2N2222 (nebulizador)

// --- 2. CALIBRACIÓN EN 3 PUNTOS (0%, 50%, 100%) ---
#if MODO_SIMULADOR
  const int SUELO_SECO    = 0;
  const int SUELO_MEDIO   = 1725;
  const int SUELO_MOJADO  = 3933;

  const int LUZ_OSCURO    = 4095;
  const int LUZ_MEDIO     = 2037;
  const int LUZ_BRILLANTE = 178;
#else
  const int SUELO_SECO    = 3200;
  const int SUELO_MEDIO   = 2200;
  const int SUELO_MOJADO  = 1200;

  const int LUZ_OSCURO    = 200;
  const int LUZ_MEDIO     = 2000;
  const int LUZ_BRILLANTE = 3800;
#endif

// --- 3. UMBRALES AUTÓNOMOS CON HISTÉRESIS ---
const int   BOMBA_ON_HUMEDAD  = 30;
const int   BOMBA_OFF_HUMEDAD = 45;
const float NEB_ON_TEMP       = 35.0f;
const float NEB_OFF_TEMP      = 32.0f;

// --- 4. ESTRUCTURAS COMPARTIDAS ENTRE NÚCLEOS ---
struct LecturaSensor {
  float tempC;
  float humAmb;
  int   humSuelo;
  int   luz;
  bool  bomba;
  bool  nebulizador;
  bool  dhtValido;
};

enum TipoComando : uint8_t {
  CMD_NONE = 0,
  CMD_STOP,
  CMD_MODO_AUTO,
  CMD_BOMBA,
  CMD_NEB
};

struct ComandoRemoto {
  TipoComando tipo;
  bool        valor;
};

// Spinlock para intercambio seguro entre Núcleo 1 (hardware) y Núcleo 0 (red)
portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;

LecturaSensor sharedLectura = {0.0f, 0.0f, 0, 0, false, false, false};
bool          sharedWifiOk  = false;
int           sharedBufCant = 0;

// Cola circular pequeña para pasar órdenes remotas de Núcleo 0 -> Núcleo 1
const int     MAX_COLA_CMD = 8;
ComandoRemoto colaCmd[MAX_COLA_CMD];
int           cmdInicio = 0;
int           cmdCant   = 0;

// --- 5. ESTADO EXCLUSIVO DEL NÚCLEO 1 (HARDWARE + OLED) ---
DHT dht(DHTPIN, DHTTYPE);

LecturaSensor lecturaLocal          = {0.0f, 0.0f, 0, 0, false, false, false};
bool          modoManualBomba       = false;
bool          modoManualNebulizador = false;
bool          paroEmergencia        = false;

// Caché de pantalla OLED (dirty flag)
int  oledTempDecimas = -9999;
int  oledHumAmb      = -1;
int  oledHumSuelo    = -1;
int  oledLuz         = -1;
int  oledBuf         = -1;
bool oledBomba       = false;
bool oledNeb         = false;
bool oledWifi        = false;
bool oledStop        = false;
bool oledDhtValido   = false;
bool oledInicial     = true;

unsigned long ultimoCicloADC = 0;
unsigned long ultimoCicloDHT = 0;

const unsigned long INTERVALO_ADC_MS = 300; // Suelo y luz cada 0.3 s (OLED instantáneo)
#if MODO_SIMULADOR
  const unsigned long INTERVALO_DHT_MS = 1000; // Lectura forzada cada 1 s en Velxio
#else
  const unsigned long INTERVALO_DHT_MS = 2050; // Respeta límite físico de 2 s del DHT11
#endif

// --- 6. ESTADO EXCLUSIVO DEL NÚCLEO 0 (RED + BUFFER OFFLINE) ---
const int     MAX_BUFFER_OFFLINE = 30;
LecturaSensor bufferOffline[MAX_BUFFER_OFFLINE];
int           bufInicio   = 0;
int           bufCantidad = 0;

LecturaSensor ultimoEnviado  = {-999.0f, -999.0f, -1, -1, false, false, false};
bool          tieneEnvioPrev = false;
bool          wifiEstabaConectado = false;

unsigned long ultimoChequeoComandos = 0;
unsigned long ultimoEnvioHTTP       = 0;
unsigned long ultimoReintentoWiFi   = 0;

unsigned long redEnBackoffHasta = 0;
unsigned long backoffActualMs   = 0;
const unsigned long BACKOFF_INICIAL_MS = 4000;
const unsigned long BACKOFF_MAX_MS     = 25000;

const unsigned long INTERVALO_COMANDOS_MS = 3000; // Polling de comandos cada 3 s
const unsigned long INTERVALO_ENVIO_MS    = 5000; // Latido periódico cada 5 s
const unsigned long MIN_ENVIO_CAMBIO_MS   = 700;  // Cooldown mínimo entre envíos por cambio
const unsigned long INTERVALO_WIFI_MS     = 15000;

bool enviarPayloadHTTP(const String& payload, bool revisarComandos);

// ============================================================================
// UTILIDADES DE SINCRONIZACIÓN INTER-NÚCLEOS
// ============================================================================

void publicarLecturaDesdeCore1(const LecturaSensor& r) {
  portENTER_CRITICAL(&stateMux);
  sharedLectura = r;
  portEXIT_CRITICAL(&stateMux);
}

LecturaSensor leerSnapshotEnCore0() {
  LecturaSensor copia;
  portENTER_CRITICAL(&stateMux);
  copia = sharedLectura;
  portEXIT_CRITICAL(&stateMux);
  return copia;
}

void encolarComandoDesdeCore0(TipoComando tipo, bool valor) {
  portENTER_CRITICAL(&stateMux);
  int idx = (cmdInicio + cmdCant) % MAX_COLA_CMD;
  if (cmdCant == MAX_COLA_CMD) {
    cmdInicio = (cmdInicio + 1) % MAX_COLA_CMD;
  } else {
    cmdCant++;
  }
  colaCmd[idx] = {tipo, valor};
  portEXIT_CRITICAL(&stateMux);
}

bool extraerComandoEnCore1(ComandoRemoto& out) {
  bool hay = false;
  portENTER_CRITICAL(&stateMux);
  if (cmdCant > 0) {
    out = colaCmd[cmdInicio];
    cmdInicio = (cmdInicio + 1) % MAX_COLA_CMD;
    cmdCant--;
    hay = true;
  }
  portEXIT_CRITICAL(&stateMux);
  return hay;
}

void actualizarEstadoRedCompartido(bool wifiOk, int pendientes) {
  portENTER_CRITICAL(&stateMux);
  sharedWifiOk = wifiOk;
  sharedBufCant = pendientes;
  portEXIT_CRITICAL(&stateMux);
}

// ============================================================================
// FUNCIONES DE HARDWARE Y OLED (SOLO NÚCLEO 1)
// ============================================================================

int leerADCPromediado(int pin) {
  int suma = 0;
  int minimo = 4096;
  int maximo = -1;

  for (int i = 0; i < 5; i++) {
    int muestra = analogRead(pin);
    suma += muestra;
    if (muestra < minimo) minimo = muestra;
    if (muestra > maximo) maximo = muestra;
    delayMicroseconds(200);
  }
  return (suma - minimo - maximo) / 3;
}

int mapearTresPuntos(int valor, int p0, int p50, int p100) {
  float resultado;
  if (p0 < p100) {
    if (valor <= p50) {
      resultado = (float)(valor - p0) * 50.0f / (p50 - p0);
    } else {
      resultado = 50.0f + (float)(valor - p50) * 50.0f / (p100 - p50);
    }
  } else {
    if (valor >= p50) {
      resultado = (float)(p0 - valor) * 50.0f / (p0 - p50);
    } else {
      resultado = 50.0f + (float)(p50 - valor) * 50.0f / (p50 - p100);
    }
  }
  return constrain((int)roundf(resultado), 0, 100);
}

void aplicarActuadoresFisicos() {
  if (paroEmergencia) {
    lecturaLocal.bomba = false;
    lecturaLocal.nebulizador = false;
  }
  digitalWrite(pinBomba, lecturaLocal.bomba ? HIGH : LOW);
  digitalWrite(pinNebulizador, lecturaLocal.nebulizador ? HIGH : LOW);
}

void evaluarControlAutonomo() {
  if (!paroEmergencia) {
    if (!modoManualBomba) {
      if (lecturaLocal.humSuelo < BOMBA_ON_HUMEDAD) {
        lecturaLocal.bomba = true;
      } else if (lecturaLocal.humSuelo >= BOMBA_OFF_HUMEDAD) {
        lecturaLocal.bomba = false;
      }
    }

    if (!modoManualNebulizador) {
      if (!lecturaLocal.dhtValido) {
        lecturaLocal.nebulizador = false;
      } else if (lecturaLocal.tempC > NEB_ON_TEMP) {
        if (!lecturaLocal.nebulizador) {
          tone(pinPiezo, 1000, 400);
        }
        lecturaLocal.nebulizador = true;
      } else if (lecturaLocal.tempC <= NEB_OFF_TEMP) {
        lecturaLocal.nebulizador = false;
      }
    }
  }
  aplicarActuadoresFisicos();
}

void procesarColaComandosCore1() {
  ComandoRemoto cmd;
  bool huboCambio = false;

  while (extraerComandoEnCore1(cmd)) {
    huboCambio = true;
    if (cmd.tipo == CMD_STOP) {
      paroEmergencia = cmd.valor;
      if (paroEmergencia) {
        modoManualBomba = false;
        modoManualNebulizador = false;
        tone(pinPiezo, 600, 600);
      }
    } else if (cmd.tipo == CMD_MODO_AUTO) {
      paroEmergencia = false;
      modoManualBomba = false;
      modoManualNebulizador = false;
    } else if (cmd.tipo == CMD_BOMBA) {
      if (paroEmergencia) {
        Serial.println("[CMD] Bomba ignorada por E-STOP activo");
      } else {
        modoManualBomba = true;
        lecturaLocal.bomba = cmd.valor;
      }
    } else if (cmd.tipo == CMD_NEB) {
      if (paroEmergencia) {
        Serial.println("[CMD] Nebulizador ignorado por E-STOP activo");
      } else {
        modoManualNebulizador = true;
        lecturaLocal.nebulizador = cmd.valor;
      }
    }
  }

  if (huboCambio) {
    evaluarControlAutonomo();
    publicarLecturaDesdeCore1(lecturaLocal);
  }
}

void actualizarOLED(bool forzar = false) {
  bool wifiOk;
  int bufCant;
  portENTER_CRITICAL(&stateMux);
  wifiOk = sharedWifiOk;
  bufCant = sharedBufCant;
  portEXIT_CRITICAL(&stateMux);

  int tempDecimas = lecturaLocal.dhtValido ? (int)roundf(lecturaLocal.tempC * 10.0f) : -9999;
  int humAmbInt   = lecturaLocal.dhtValido ? (int)roundf(lecturaLocal.humAmb) : -1;

  bool cambioPantalla = forzar || oledInicial ||
                        (tempDecimas != oledTempDecimas) ||
                        (humAmbInt != oledHumAmb) ||
                        (lecturaLocal.humSuelo != oledHumSuelo) ||
                        (lecturaLocal.luz != oledLuz) ||
                        (lecturaLocal.bomba != oledBomba) ||
                        (lecturaLocal.nebulizador != oledNeb) ||
                        (wifiOk != oledWifi) ||
                        (paroEmergencia != oledStop) ||
                        (bufCant != oledBuf) ||
                        (lecturaLocal.dhtValido != oledDhtValido);

  if (!cambioPantalla) return;

  oledInicial     = false;
  oledTempDecimas = tempDecimas;
  oledHumAmb      = humAmbInt;
  oledHumSuelo    = lecturaLocal.humSuelo;
  oledLuz         = lecturaLocal.luz;
  oledBomba       = lecturaLocal.bomba;
  oledNeb         = lecturaLocal.nebulizador;
  oledWifi        = wifiOk;
  oledStop        = paroEmergencia;
  oledBuf         = bufCant;
  oledDhtValido   = lecturaLocal.dhtValido;

  display.clearDisplay();
  display.setTextSize(1);

  display.setCursor(0, 0);
  display.print("Temp: ");
  if (lecturaLocal.dhtValido) {
    display.print(lecturaLocal.tempC, 1);
    display.print(" C");
  } else {
    display.print("Error DHT");
  }
  if (paroEmergencia) display.print(" [STOP]");

  display.setCursor(0, 12);
  display.print("Luz:  ");
  display.print(lecturaLocal.luz);
  display.print(" %");

  display.setCursor(0, 24);
  display.print("H.Suelo: ");
  display.print(lecturaLocal.humSuelo);
  display.print(" %");

  display.setCursor(0, 36);
  display.print("H.Amb:  ");
  if (lecturaLocal.dhtValido) {
    display.print(humAmbInt);
    display.print(" %");
  } else {
    display.print("--");
  }
  if (bufCant > 0) {
    display.print(" Q:");
    display.print(bufCant);
  }

  display.setCursor(0, 52);
  display.print("B:");
  display.print(lecturaLocal.bomba ? "ON " : "OFF");
  display.print(" N:");
  display.print(lecturaLocal.nebulizador ? "ON" : "OFF");
  display.print(" W:");
  display.print(wifiOk ? "OK" : "--");

  display.display();
}

// ============================================================================
// FUNCIONES DE RED Y BUFFER OFFLINE (SOLO NÚCLEO 0)
// ============================================================================

void registrarExitoRed() {
  backoffActualMs = 0;
  redEnBackoffHasta = 0;
}

void registrarFalloRed() {
  if (backoffActualMs == 0) {
    backoffActualMs = BACKOFF_INICIAL_MS;
  } else {
    backoffActualMs = min(backoffActualMs * 2UL, BACKOFF_MAX_MS);
  }
  redEnBackoffHasta = millis() + backoffActualMs;
  Serial.print("[NET] Pausa de respaldo HTTP por ");
  Serial.print(backoffActualMs / 1000);
  Serial.println(" s");
}

bool estaEnBackoff(unsigned long ahora) {
  return (backoffActualMs > 0) && ((long)(redEnBackoffHasta - ahora) > 0);
}

String construirJSONDesde(const LecturaSensor& r) {
  String json;
  json.reserve(220);
  json += "{\"nodo\":\"";
  json += NODO_ID;
  json += "\",\"sensores\":{\"temperatura\":";
  json += r.dhtValido ? String(r.tempC, 1) : "null";
  json += ",\"humedadAmbiente\":";
  json += r.dhtValido ? String((int)roundf(r.humAmb)) : "null";
  json += ",\"humedadSuelo\":";
  json += String(r.humSuelo);
  json += ",\"luzSolar\":";
  json += String(r.luz);
  json += "},\"actuadores\":{\"bombaAgua\":";
  json += r.bomba ? "true" : "false";
  json += ",\"nebulizador\":";
  json += r.nebulizador ? "true" : "false";
  json += "}}";
  return json;
}

void guardarEnBufferOffline(const LecturaSensor& r) {
  int idx = (bufInicio + bufCantidad) % MAX_BUFFER_OFFLINE;
  if (bufCantidad == MAX_BUFFER_OFFLINE) {
    bufInicio = (bufInicio + 1) % MAX_BUFFER_OFFLINE;
  } else {
    bufCantidad++;
  }
  bufferOffline[idx] = r;
  actualizarEstadoRedCompartido(WiFi.status() == WL_CONNECTED, bufCantidad);
  Serial.print("[OFFLINE] Encolado en RAM (");
  Serial.print(bufCantidad);
  Serial.print("/");
  Serial.print(MAX_BUFFER_OFFLINE);
  Serial.println(")");
}

void confirmarComandoACK(int cmdId) {
  if (WiFi.status() != WL_CONNECTED || cmdId <= 0) return;

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.useHTTP10(true);
  http.setReuse(false);
  http.setTimeout(5000);

  String ackUrl = BACKEND_BASE + "/api/iot/commands/" + String(cmdId) + "/ack/";
  if (!http.begin(client, ackUrl)) {
    client.stop();
    return;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-API-Key", IOT_API_KEY);
  http.addHeader("Connection", "close");

  int code = http.POST("{}");
  http.end();
  client.stop();

  Serial.print("[CMD] ACK #");
  Serial.print(cmdId);
  Serial.print(" -> HTTP ");
  Serial.println(code);
}

bool procesarComandos(const String& respuesta, bool exigirClavePending) {
  int cursor = 0;
  if (exigirClavePending) {
    cursor = respuesta.indexOf("\"pending_commands\"");
    if (cursor < 0) return false;
  } else {
    int pos = respuesta.indexOf("\"pending_commands\"");
    if (pos >= 0) cursor = pos;
  }

  if (respuesta.indexOf("\"comando\"", cursor) < 0) return false;

  int len = respuesta.length();
  bool ejecutado = false;

  while (cursor < len) {
    int idKey = respuesta.indexOf("\"id\":", cursor);
    if (idKey < 0) break;

    int idStart = idKey + 5;
    while (idStart < len && respuesta[idStart] == ' ') idStart++;
    int cmdId = respuesta.substring(idStart).toInt();

    int cmdKey = respuesta.indexOf("\"comando\":", idStart);
    if (cmdKey < 0) break;
    int q1 = respuesta.indexOf("\"", cmdKey + 10);
    if (q1 < 0) break;
    int q2 = respuesta.indexOf("\"", q1 + 1);
    if (q2 < 0) break;
    String comando = respuesta.substring(q1 + 1, q2);

    int valKey = respuesta.indexOf("\"valor\":", q2);
    if (valKey < 0) break;
    int valEnd = min(valKey + 16, len);
    String valChunk = respuesta.substring(valKey + 8, valEnd);
    bool valor = (valChunk.indexOf("true") >= 0);

    Serial.print("[CMD] Recibido #");
    Serial.print(cmdId);
    Serial.print(": ");
    Serial.print(comando);
    Serial.print(" = ");
    Serial.println(valor ? "ON" : "OFF");

    if (comando == "emergency_stop") {
      encolarComandoDesdeCore0(CMD_STOP, valor);
    } else if (comando == "modo_auto") {
      encolarComandoDesdeCore0(CMD_MODO_AUTO, true);
    } else if (comando == "bomba_agua") {
      encolarComandoDesdeCore0(CMD_BOMBA, valor);
    } else if (comando == "nebulizador") {
      encolarComandoDesdeCore0(CMD_NEB, valor);
    }

    confirmarComandoACK(cmdId);
    ejecutado = true;
    cursor = valEnd;
  }

  return ejecutado;
}

void emitirEcoInmediato() {
  // Espera 80 ms para garantizar que el Núcleo 1 ya aplicó el GPIO y actualizó sharedLectura
  vTaskDelay(pdMS_TO_TICKS(80));
  LecturaSensor snap = leerSnapshotEnCore0();
  if (snap.dhtValido) {
    String ecoPayload = construirJSONDesde(snap);
    if (enviarPayloadHTTP(ecoPayload, false)) {
      ultimoEnvioHTTP = millis();
      ultimoEnviado = snap;
      tieneEnvioPrev = true;
    }
  }
}

bool enviarPayloadHTTP(const String& payload, bool revisarComandos) {
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.useHTTP10(true);
  http.setReuse(false);
  http.setTimeout(7000);

  if (!http.begin(client, TELEMETRY_URL)) {
    Serial.println("[HTTP] Error al inicializar URL");
    client.stop();
    registrarFalloRed();
    return false;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-API-Key", IOT_API_KEY);
  http.addHeader("Connection", "close");

  int codigoHTTP = http.POST(payload);
  bool exito = (codigoHTTP >= 200 && codigoHTTP < 300);
  String body = "";

  if (codigoHTTP > 0) {
    Serial.print("[HTTP] POST telemetría -> Código: ");
    Serial.println(codigoHTTP);
    if (exito) {
      registrarExitoRed();
      if (revisarComandos) body = http.getString();
    } else if (codigoHTTP >= 500) {
      registrarFalloRed();
    }
  } else {
    Serial.print("[HTTP] Error de envío: ");
    Serial.println(http.errorToString(codigoHTTP));
    registrarFalloRed();
  }

  http.end();
  client.stop();

  if (exito && revisarComandos && body.length() > 0) {
    if (procesarComandos(body, true)) {
      emitirEcoInmediato();
    }
  }

  return exito;
}

void consultarComandosRapido() {
  if (WiFi.status() != WL_CONNECTED) return;

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.useHTTP10(true);
  http.setReuse(false);
  http.setTimeout(3500);

  if (!http.begin(client, COMMANDS_URL)) {
    client.stop();
    registrarFalloRed();
    return;
  }

  http.addHeader("X-API-Key", IOT_API_KEY);
  http.addHeader("Connection", "close");

  int code = http.GET();
  String body = "";

  if (code >= 200 && code < 300) {
    registrarExitoRed();
    body = http.getString();
  } else {
    Serial.print("[CMD] Error GET comandos -> ");
    Serial.println(code > 0 ? String(code) : http.errorToString(code));
    if (code <= 0 || code >= 500) registrarFalloRed();
  }

  http.end();
  client.stop();

  if (body.length() > 0 && procesarComandos(body, false)) {
    emitirEcoInmediato();
  }
}

void sincronizarBufferOffline() {
  if (bufCantidad == 0 || WiFi.status() != WL_CONNECTED || estaEnBackoff(millis())) return;

  Serial.print("[OFFLINE] Sincronizando ");
  Serial.print(bufCantidad);
  Serial.println(" lectura(s)...");

  int enviados = 0;
  while (bufCantidad > 0 && enviados < 2) {
    String payloadAntiguo = construirJSONDesde(bufferOffline[bufInicio]);
    if (enviarPayloadHTTP(payloadAntiguo, false)) {
      bufInicio = (bufInicio + 1) % MAX_BUFFER_OFFLINE;
      bufCantidad--;
      enviados++;
    } else {
      break;
    }
  }
  actualizarEstadoRedCompartido(WiFi.status() == WL_CONNECTED, bufCantidad);
}

/**
 * Tarea dedicada en Núcleo 0: toda la red HTTPS corre aquí en paralelo,
 * sin congelar nunca la lectura de sensores ni el refresco de la pantalla OLED.
 */
void tareaRedCore0(void* param) {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.println("[WIFI] Iniciando conexión en segundo plano (Núcleo 0)...");

  for (;;) {
    unsigned long ahora = millis();
    bool wifiConectado = (WiFi.status() == WL_CONNECTED);

    if (wifiConectado && !wifiEstabaConectado) {
      wifiEstabaConectado = true;
      registrarExitoRed();
      actualizarEstadoRedCompartido(true, bufCantidad);
      Serial.print("[WIFI] Conectado. IP: ");
      Serial.println(WiFi.localIP());
    } else if (!wifiConectado) {
      if (wifiEstabaConectado) {
        wifiEstabaConectado = false;
        actualizarEstadoRedCompartido(false, bufCantidad);
        Serial.println("[WIFI] Conexión perdida. Modo autónomo activo.");
      }
      if (ahora - ultimoReintentoWiFi >= INTERVALO_WIFI_MS) {
        ultimoReintentoWiFi = ahora;
        Serial.println("[WIFI] Reintentando conexión...");
        WiFi.reconnect();
      }
    }

    if (!DEBUG_CALIBRACION) {
      LecturaSensor snap = leerSnapshotEnCore0();

      bool cambioSensor = !tieneEnvioPrev ||
                          (fabsf(snap.tempC - ultimoEnviado.tempC) >= 0.5f) ||
                          (fabsf(snap.humAmb - ultimoEnviado.humAmb) >= 1.0f) ||
                          (abs(snap.humSuelo - ultimoEnviado.humSuelo) >= 1) ||
                          (abs(snap.luz - ultimoEnviado.luz) >= 1);

      bool cambioActuador = !tieneEnvioPrev ||
                            (snap.bomba != ultimoEnviado.bomba) ||
                            (snap.nebulizador != ultimoEnviado.nebulizador);

      bool tocaEnviarPorCambio = (cambioSensor || cambioActuador) &&
                                 (ahora - ultimoEnvioHTTP >= MIN_ENVIO_CAMBIO_MS);
      bool tocaEnviarPeriodico = (ahora - ultimoEnvioHTTP >= INTERVALO_ENVIO_MS);

      bool envioRealizado = false;

      if (snap.dhtValido && (tocaEnviarPorCambio || tocaEnviarPeriodico)) {
        if (wifiConectado && !estaEnBackoff(ahora)) {
          ultimoEnvioHTTP = ahora;
          sincronizarBufferOffline();

          if (!estaEnBackoff(millis())) {
            String payload = construirJSONDesde(snap);
            Serial.println(payload);

            if (enviarPayloadHTTP(payload, true)) {
              ultimoEnviado = snap;
              tieneEnvioPrev = true;
              ultimoChequeoComandos = millis();
              envioRealizado = true;
            } else {
              guardarEnBufferOffline(snap);
            }
          } else {
            guardarEnBufferOffline(snap);
          }
        } else if (tocaEnviarPeriodico || cambioActuador) {
          ultimoEnvioHTTP = ahora;
          guardarEnBufferOffline(snap);
        }
      }

      if (!envioRealizado && wifiConectado && !estaEnBackoff(millis()) &&
          (millis() - ultimoChequeoComandos >= INTERVALO_COMANDOS_MS)) {
        ultimoChequeoComandos = millis();
        consultarComandosRapido();
      }
    }

    vTaskDelay(pdMS_TO_TICKS(50)); // Cede CPU al watchdog de Core 0
  }
}

// ============================================================================
// ARRANQUE Y BUCLE EN TIEMPO REAL (NÚCLEO 1)
// ============================================================================

void setup() {
  Serial.begin(115200);
  dht.begin();

  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  pinMode(pinBomba, OUTPUT);
  pinMode(pinPiezo, OUTPUT);
  pinMode(pinNebulizador, OUTPUT);
  digitalWrite(pinBomba, LOW);
  digitalWrite(pinPiezo, LOW);
  digitalWrite(pinNebulizador, LOW);

  Wire.begin(21, 22);
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println(F("[OLED] Fallo al iniciar SSD1306"));
    for (;;);
  }

  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println("SmartGarden v4");
  display.println("Dual-Core listo");
  display.display();

  // Lanza la red HTTPS en el Núcleo 0 con pila de 10 KB para TLS
  xTaskCreatePinnedToCore(
    tareaRedCore0,
    "NetTaskCore0",
    10240,
    NULL,
    1,
    NULL,
    0
  );
}

void loop() {
  unsigned long ahora = millis();

  // 1. Aplica de inmediato cualquier comando remoto encolado desde Núcleo 0
  procesarColaComandosCore1();

  // 2. Lectura rápida de sensores analógicos cada 300 ms
  bool sensoresActualizados = false;
  if (ahora - ultimoCicloADC >= INTERVALO_ADC_MS) {
    ultimoCicloADC = ahora;

    int rawLuz   = leerADCPromediado(pinLuz);
    int rawSuelo = leerADCPromediado(pinHumedadSuelo);

    lecturaLocal.luz      = mapearTresPuntos(rawLuz, LUZ_OSCURO, LUZ_MEDIO, LUZ_BRILLANTE);
    lecturaLocal.humSuelo = mapearTresPuntos(rawSuelo, SUELO_SECO, SUELO_MEDIO, SUELO_MOJADO);
    sensoresActualizados  = true;

    if (DEBUG_CALIBRACION) {
      Serial.print("RAW Suelo: "); Serial.print(rawSuelo);
      Serial.print(" ("); Serial.print(lecturaLocal.humSuelo); Serial.print("%) | ");
      Serial.print("RAW Luz: "); Serial.print(rawLuz);
      Serial.print(" ("); Serial.print(lecturaLocal.luz); Serial.println("%)");
    }
  }

  // 3. Lectura del DHT11 sin aliasing de caché (forzada en simulador)
  if (ahora - ultimoCicloDHT >= INTERVALO_DHT_MS) {
    ultimoCicloDHT = ahora;

    float tempC  = dht.readTemperature(false, MODO_SIMULADOR);
    float humAmb = dht.readHumidity(false);
    lecturaLocal.dhtValido = !(isnan(tempC) || isnan(humAmb));
    if (lecturaLocal.dhtValido) {
      lecturaLocal.tempC  = tempC;
      lecturaLocal.humAmb = humAmb;
    }
    sensoresActualizados = true;
  }

  if (sensoresActualizados) {
    evaluarControlAutonomo();
    publicarLecturaDesdeCore1(lecturaLocal);
  }

  // Refresca OLED si cambió cualquier sensor, actuador, Wi-Fi o cola offline
  actualizarOLED();

  delay(20);
}
