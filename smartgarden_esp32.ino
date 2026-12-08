/*
 * ============================================================================
 * SMARTGARDEN IoT — FIRMWARE NODO ESP32 (v3: Baja Latencia + Resiliencia)
 * ============================================================================
 * Mejoras clave:
 *   1. Muestreo desacoplado: ADC filtrado cada 500 ms (media recortada de
 *      5 muestras) y DHT11 cada 1.5 s respetando su límite físico.
 *   2. Prioridad de envío por cambio: evalúa variaciones antes del polling
 *      GET y reutiliza la respuesta del POST para recibir comandos.
 *   3. Buffer circular FIFO estático (30 lecturas en struct sin String) para
 *      eliminar fragmentación de heap durante cortes prolongados.
 *   4. Backoff exponencial ante fallos de red/DNS (4 s -> 25 s) para que el
 *      control autónomo y el OLED nunca se congelen sin internet.
 *   5. Refresco OLED por cambios (dirty flag) y TLS estable sobre HTTP/1.0
 *      con Connection: close y cierre explícito de socket (client.stop()).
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
const char*  IOT_API_KEY   = "TU_IOT_API_KEY";

// --- CONFIGURACIÓN OLED SSD1306 (I2C: SDA=GPIO21, SCL=GPIO22) ---
#define SCREEN_WIDTH  128
#define SCREEN_HEIGHT 64
#define OLED_RESET    -1
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// --- 1. PINES SEGUROS (ESP32 DevKit V1) ---
#define DHTPIN  4
#define DHTTYPE DHT11

const int pinHumedadSuelo = 34; // ADC1_CH6 (sin conflicto con Wi-Fi)
const int pinLuz          = 35; // ADC1_CH7 (sin conflicto con Wi-Fi)
const int pinBomba        = 25; // Base transistor 2N2222 (bomba)
const int pinPiezo        = 26; // Buzzer piezoeléctrico
const int pinNebulizador  = 27; // Base transistor 2N2222 (nebulizador)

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

// --- 4. ESTRUCTURA DE LECTURA Y BUFFER OFFLINE ESTÁTICO ---
struct LecturaSensor {
  float tempC;
  float humAmb;
  int   humSuelo;
  int   luz;
  bool  bomba;
  bool  nebulizador;
  bool  dhtValido;
};

const int MAX_BUFFER_OFFLINE = 30; // ~600 bytes en RAM estática (0 fragmentación)
LecturaSensor bufferOffline[MAX_BUFFER_OFFLINE];
int bufInicio   = 0;
int bufCantidad = 0;

// --- 5. ESTADO GLOBAL Y CONTROL DE RED ---
DHT dht(DHTPIN, DHTTYPE);

LecturaSensor lecturaActual  = {0.0f, 0.0f, 0, 0, false, false, false};
LecturaSensor ultimoEnviado  = {-999.0f, -999.0f, -1, -1, false, false, false};
bool          tieneEnvioPrev = false;

bool modoManualBomba       = false;
bool modoManualNebulizador = false;
bool paroEmergencia        = false;
bool wifiEstabaConectado   = false;

// Estado previo del OLED para evitar redibujos I2C redundantes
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

// Temporizadores no bloqueantes
unsigned long ultimoCicloADC        = 0;
unsigned long ultimoCicloDHT        = 0;
unsigned long ultimoChequeoComandos = 0;
unsigned long ultimoEnvioHTTP       = 0;
unsigned long ultimoReintentoWiFi   = 0;

// Backoff exponencial para evitar congelamientos cuando cae internet/DNS
unsigned long redEnBackoffHasta = 0;
unsigned long backoffActualMs   = 0;
const unsigned long BACKOFF_INICIAL_MS = 4000;
const unsigned long BACKOFF_MAX_MS     = 25000;

// Intervalos optimizados
const unsigned long INTERVALO_ADC_MS      = 500;   // Suelo y luz cada 0.5 s
const unsigned long INTERVALO_DHT_MS      = 1500;  // DHT11 cada 1.5 s
const unsigned long INTERVALO_COMANDOS_MS = 2500;  // Polling comandos cada 2.5 s
const unsigned long INTERVALO_ENVIO_MS    = 5000;  // Latido periódico cada 5 s
const unsigned long MIN_ENVIO_CAMBIO_MS   = 1200;  // Cooldown mínimo por cambio
const unsigned long INTERVALO_WIFI_MS     = 15000; // Reintento Wi-Fi cada 15 s

// Declaración anticipada
bool enviarPayloadHTTP(const String& payload, bool revisarComandos);

/**
 * Resetea el backoff de red tras una petición exitosa o reconexión Wi-Fi.
 */
void registrarExitoRed() {
  backoffActualMs = 0;
  redEnBackoffHasta = 0;
}

/**
 * Activa o duplica el tiempo de espera ante fallos HTTP/DNS para proteger
 * el ciclo local de sensores, actuadores y OLED.
 */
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

/**
 * Lee 5 muestras del ADC, descarta el valor mínimo y máximo y promedia
 * las 3 centrales para eliminar ruido eléctrico sin bloquear el bucle.
 */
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

/**
 * Mapeo lineal en 2 tramos [p0..p50] -> 0..50% y [p50..p100] -> 50..100%.
 * Soporta sensores directos (p0 < p100) e inversos (p0 > p100).
 */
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

void registrarEstadoEnviado() {
  ultimoEnviado = lecturaActual;
  tieneEnvioPrev = true;
}

/**
 * Serializa cualquier `LecturaSensor` al JSON esperado por Django,
 * pre-reservando memoria para minimizar fragmentación de heap.
 */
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

/**
 * Guarda una lectura en el buffer circular FIFO estático (sin heap).
 */
void guardarEnBufferOffline(const LecturaSensor& r) {
  int idx = (bufInicio + bufCantidad) % MAX_BUFFER_OFFLINE;
  if (bufCantidad == MAX_BUFFER_OFFLINE) {
    bufInicio = (bufInicio + 1) % MAX_BUFFER_OFFLINE;
  } else {
    bufCantidad++;
  }
  bufferOffline[idx] = r;
  Serial.print("[OFFLINE] Encolado en RAM (");
  Serial.print(bufCantidad);
  Serial.print("/");
  Serial.print(MAX_BUFFER_OFFLINE);
  Serial.println(")");
}

void conectarWiFiInicial() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  Serial.print("[WIFI] Conectando");
  unsigned long inicio = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - inicio < 10000) {
    delay(400);
    Serial.print(".");
  }

  wifiEstabaConectado = (WiFi.status() == WL_CONNECTED);
  if (wifiEstabaConectado) {
    Serial.print("\n[WIFI] Conectado. IP: ");
    Serial.println(WiFi.localIP());
  } else {
    Serial.println("\n[WIFI] Sin conexión inicial. Operando en modo autónomo.");
  }
}

void aplicarActuadoresFisicos() {
  if (paroEmergencia) {
    lecturaActual.bomba = false;
    lecturaActual.nebulizador = false;
  }
  digitalWrite(pinBomba, lecturaActual.bomba ? HIGH : LOW);
  digitalWrite(pinNebulizador, lecturaActual.nebulizador ? HIGH : LOW);
}

/**
 * Redibuja el OLED únicamente cuando cambia algún valor visible (dirty flag).
 */
void actualizarOLED(bool forzar = false) {
  int tempDecimas = lecturaActual.dhtValido ? (int)roundf(lecturaActual.tempC * 10.0f) : -9999;
  int humAmbInt   = lecturaActual.dhtValido ? (int)roundf(lecturaActual.humAmb) : -1;
  bool wifiOk     = (WiFi.status() == WL_CONNECTED);

  bool cambioPantalla = forzar || oledInicial ||
                        (tempDecimas != oledTempDecimas) ||
                        (humAmbInt != oledHumAmb) ||
                        (lecturaActual.humSuelo != oledHumSuelo) ||
                        (lecturaActual.luz != oledLuz) ||
                        (lecturaActual.bomba != oledBomba) ||
                        (lecturaActual.nebulizador != oledNeb) ||
                        (wifiOk != oledWifi) ||
                        (paroEmergencia != oledStop) ||
                        (bufCantidad != oledBuf) ||
                        (lecturaActual.dhtValido != oledDhtValido);

  if (!cambioPantalla) return;

  oledInicial     = false;
  oledTempDecimas = tempDecimas;
  oledHumAmb      = humAmbInt;
  oledHumSuelo    = lecturaActual.humSuelo;
  oledLuz         = lecturaActual.luz;
  oledBomba       = lecturaActual.bomba;
  oledNeb         = lecturaActual.nebulizador;
  oledWifi        = wifiOk;
  oledStop        = paroEmergencia;
  oledBuf         = bufCantidad;
  oledDhtValido   = lecturaActual.dhtValido;

  display.clearDisplay();
  display.setTextSize(1);

  display.setCursor(0, 0);
  display.print("Temp: ");
  if (lecturaActual.dhtValido) {
    display.print(lecturaActual.tempC, 1);
    display.print(" C");
  } else {
    display.print("Error DHT");
  }
  if (paroEmergencia) display.print(" [STOP]");

  display.setCursor(0, 12);
  display.print("Luz:  ");
  display.print(lecturaActual.luz);
  display.print(" %");

  display.setCursor(0, 24);
  display.print("H.Suelo: ");
  display.print(lecturaActual.humSuelo);
  display.print(" %");

  display.setCursor(0, 36);
  display.print("H.Amb:  ");
  if (lecturaActual.dhtValido) {
    display.print(humAmbInt);
    display.print(" %");
  } else {
    display.print("--");
  }
  if (bufCantidad > 0) {
    display.print(" Q:");
    display.print(bufCantidad);
  }

  display.setCursor(0, 52);
  display.print("B:");
  display.print(lecturaActual.bomba ? "ON " : "OFF");
  display.print(" N:");
  display.print(lecturaActual.nebulizador ? "ON" : "OFF");
  display.print(" W:");
  display.print(wifiOk ? "OK" : "--");

  display.display();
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

/**
 * Parsea la lista de comandos de Django sin librerías externas, aplica cada
 * instrucción en hardware, envía su ACK y devuelve true si hubo al menos uno.
 */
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
      paroEmergencia = valor;
      if (paroEmergencia) {
        modoManualBomba = false;
        modoManualNebulizador = false;
        tone(pinPiezo, 600, 600);
      }
    } else if (comando == "modo_auto") {
      paroEmergencia = false;
      modoManualBomba = false;
      modoManualNebulizador = false;
    } else if (comando == "bomba_agua") {
      if (paroEmergencia) {
        Serial.println("[CMD] Ignorado por E-STOP activo");
      } else {
        modoManualBomba = true;
        lecturaActual.bomba = valor;
      }
    } else if (comando == "nebulizador") {
      if (paroEmergencia) {
        Serial.println("[CMD] Ignorado por E-STOP activo");
      } else {
        modoManualNebulizador = true;
        lecturaActual.nebulizador = valor;
      }
    }

    aplicarActuadoresFisicos();
    confirmarComandoACK(cmdId);
    ejecutado = true;
    cursor = valEnd;
  }

  return ejecutado;
}

void emitirEcoInmediato() {
  actualizarOLED(true);
  if (lecturaActual.dhtValido) {
    String ecoPayload = construirJSONDesde(lecturaActual);
    if (enviarPayloadHTTP(ecoPayload, false)) {
      ultimoEnvioHTTP = millis();
      registrarEstadoEnviado();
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

/**
 * Envía hasta 2 lecturas pendientes por ciclo al recuperar red,
 * sin bloquear el procesamiento de comandos en tiempo real.
 */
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
      break; // El fallo ya activó backoff; conserva el resto intacto
    }
  }
  if (enviados > 0) actualizarOLED();
}

void evaluarControlAutonomo() {
  if (!paroEmergencia) {
    if (!modoManualBomba) {
      if (lecturaActual.humSuelo < BOMBA_ON_HUMEDAD) {
        lecturaActual.bomba = true;
      } else if (lecturaActual.humSuelo >= BOMBA_OFF_HUMEDAD) {
        lecturaActual.bomba = false;
      }
    }

    if (!modoManualNebulizador) {
      if (!lecturaActual.dhtValido) {
        lecturaActual.nebulizador = false; // Fail-safe ante fallo del DHT11
      } else if (lecturaActual.tempC > NEB_ON_TEMP) {
        if (!lecturaActual.nebulizador) {
          tone(pinPiezo, 1000, 400); // Suena al dispararse la alerta, no en bucle infinito
        }
        lecturaActual.nebulizador = true;
      } else if (lecturaActual.tempC <= NEB_OFF_TEMP) {
        lecturaActual.nebulizador = false;
      }
    }
  }
  aplicarActuadoresFisicos();
}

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
  display.println("SmartGarden v3");
  display.println("Conectando WiFi...");
  display.display();

  conectarWiFiInicial();
  display.clearDisplay();
  actualizarOLED(true);
}

void loop() {
  unsigned long ahora = millis();

  // --- 0. GESTIÓN DE CONECTIVIDAD WI-FI ---
  bool wifiConectado = (WiFi.status() == WL_CONNECTED);
  if (wifiConectado && !wifiEstabaConectado) {
    wifiEstabaConectado = true;
    registrarExitoRed(); // Reconexión inmediata sin esperar backoff anterior
    Serial.print("[WIFI] Reconectado. IP: ");
    Serial.println(WiFi.localIP());
    actualizarOLED();
  } else if (!wifiConectado) {
    if (wifiEstabaConectado) {
      wifiEstabaConectado = false;
      Serial.println("[WIFI] Conexión perdida. Modo autónomo activo.");
      actualizarOLED();
    }
    if (ahora - ultimoReintentoWiFi >= INTERVALO_WIFI_MS) {
      ultimoReintentoWiFi = ahora;
      Serial.println("[WIFI] Reintentando conexión...");
      WiFi.reconnect();
    }
  }

  // --- 1. LECTURA RÁPIDA DE SENSORES ANALÓGICOS (CADA 500 ms) ---
  bool sensoresActualizados = false;
  if (ahora - ultimoCicloADC >= INTERVALO_ADC_MS) {
    ultimoCicloADC = ahora;

    int rawLuz   = leerADCPromediado(pinLuz);
    int rawSuelo = leerADCPromediado(pinHumedadSuelo);

    lecturaActual.luz      = mapearTresPuntos(rawLuz, LUZ_OSCURO, LUZ_MEDIO, LUZ_BRILLANTE);
    lecturaActual.humSuelo = mapearTresPuntos(rawSuelo, SUELO_SECO, SUELO_MEDIO, SUELO_MOJADO);
    sensoresActualizados   = true;

    if (DEBUG_CALIBRACION) {
      Serial.print("RAW Suelo: "); Serial.print(rawSuelo);
      Serial.print(" ("); Serial.print(lecturaActual.humSuelo); Serial.print("%) | ");
      Serial.print("RAW Luz: "); Serial.print(rawLuz);
      Serial.print(" ("); Serial.print(lecturaActual.luz); Serial.println("%)");
    }
  }

  // --- 2. LECTURA DEL DHT11 RESPETANDO SU FRECUENCIA FÍSICA (CADA 1.5 s) ---
  if (ahora - ultimoCicloDHT >= INTERVALO_DHT_MS) {
    ultimoCicloDHT = ahora;

    float tempC  = dht.readTemperature();
    float humAmb = dht.readHumidity();
    lecturaActual.dhtValido = !(isnan(tempC) || isnan(humAmb));
    if (lecturaActual.dhtValido) {
      lecturaActual.tempC  = tempC;
      lecturaActual.humAmb = humAmb;
    }
    sensoresActualizados = true;
  }

  if (sensoresActualizados) {
    evaluarControlAutonomo();
    actualizarOLED();
  }

  if (DEBUG_CALIBRACION) return;

  // --- 3. PRIORIDAD AL ENVÍO DE TELEMETRÍA POR CAMBIO O LATIDO PERIÓDICO ---
  bool cambioSensor = !tieneEnvioPrev ||
                      (fabsf(lecturaActual.tempC - ultimoEnviado.tempC) >= 0.5f) ||
                      (fabsf(lecturaActual.humAmb - ultimoEnviado.humAmb) >= 2.0f) ||
                      (abs(lecturaActual.humSuelo - ultimoEnviado.humSuelo) >= 2) ||
                      (abs(lecturaActual.luz - ultimoEnviado.luz) >= 2);

  bool cambioActuador = !tieneEnvioPrev ||
                        (lecturaActual.bomba != ultimoEnviado.bomba) ||
                        (lecturaActual.nebulizador != ultimoEnviado.nebulizador);

  bool tocaEnviarPorCambio = (cambioSensor || cambioActuador) &&
                             (ahora - ultimoEnvioHTTP >= MIN_ENVIO_CAMBIO_MS);
  bool tocaEnviarPeriodico = (ahora - ultimoEnvioHTTP >= INTERVALO_ENVIO_MS);

  bool envioRealizadoEnCiclo = false;

  if (lecturaActual.dhtValido && (tocaEnviarPorCambio || tocaEnviarPeriodico)) {
    if (wifiConectado && !estaEnBackoff(ahora)) {
      ultimoEnvioHTTP = ahora;

      // Primero drena hasta 2 registros antiguos si existen
      sincronizarBufferOffline();

      // Si el drenaje no activó backoff, envía la lectura actual
      if (!estaEnBackoff(millis())) {
        String payload = construirJSONDesde(lecturaActual);
        Serial.println(payload);

        if (enviarPayloadHTTP(payload, true)) {
          registrarEstadoEnviado();
          ultimoChequeoComandos = millis(); // El POST ya revisó pending_commands
          envioRealizadoEnCiclo = true;
        } else {
          guardarEnBufferOffline(lecturaActual);
          actualizarOLED();
        }
      } else {
        guardarEnBufferOffline(lecturaActual);
        actualizarOLED();
      }
    } else if (tocaEnviarPeriodico || cambioActuador) {
      // Sin red o en backoff: respalda cada 5 s o ante cambio de actuador sin saturar la cola
      ultimoEnvioHTTP = ahora;
      guardarEnBufferOffline(lecturaActual);
      actualizarOLED();
    }
  }

  // --- 4. POLLING DE COMANDOS REMOTOS (SOLO SI NO HUBO POST EN ESTE CICLO) ---
  if (!envioRealizadoEnCiclo && wifiConectado && !estaEnBackoff(ahora) &&
      (ahora - ultimoChequeoComandos >= INTERVALO_COMANDOS_MS)) {
    ultimoChequeoComandos = ahora;
    consultarComandosRapido();
  }
}
