/*
 * ============================================================================
 * SMARTGARDEN IoT — FIRMWARE NODO ESP32 (Optimizado: Envío por Cambio + HTTP/1.0)
 * ============================================================================
 * Funcionalidades implementadas:
 *   1. Lectura calibrada cada 1 s de 4 variables: temperatura, humedad ambiente,
 *      humedad de suelo y luz solar.
 *   2. Envío inmediato de telemetría al detectar cambios relevantes en sensores
 *      o actuadores (cooldown mínimo de 1.2 s), manteniendo latido periódico
 *      cada 5 s si no hay variaciones.
 *   3. Control autónomo con histéresis para bomba de agua y nebulizador,
 *      con protección ante fallo del sensor DHT11 (fail-safe).
 *   4. Control bidireccional estable (polling cada 2.5 s) mediante
 *      GET /api/iot/commands/, evitando consultas GET redundantes justo después
 *      de un POST exitoso, con confirmación ACK y eco inmediato hacia Supabase.
 *   5. Peticiones HTTPS sobre HTTP/1.0 con Connection: close y cierre
 *      explícito de socket (client.stop()) para estabilidad TLS en Velxio.
 *   6. Buffer circular FIFO en RAM (15 lecturas) para operar sin conexión
 *      y sincronizar automáticamente al recuperar el Wi-Fi.
 * ============================================================================
 */

// --- LIBRERÍAS REQUERIDAS ---
#include <Wire.h>              // Comunicación I2C para la pantalla OLED
#include <Adafruit_GFX.h>      // Motor gráfico base (texto, fuentes, coordenadas)
#include <Adafruit_SSD1306.h>  // Driver para pantalla OLED SSD1306 (128x64)
#include <DHT.h>               // Lectura del sensor digital DHT11
#include <WiFi.h>              // Gestión de conectividad Wi-Fi en ESP32
#include <HTTPClient.h>        // Cliente HTTP/HTTPS para GET y POST
#include <WiFiClientSecure.h>  // Transporte seguro TLS/SSL hacia Vercel

// --- INTERRUPTORES DE ENTORNO ---
// true  = Usa constantes de calibración del simulador Velxio.
// false = Usa constantes de calibración para los sensores físicos reales.
#define MODO_SIMULADOR    true

// true  = Imprime valores crudos (RAW) del ADC en Serial y pausa envíos HTTP.
// false = Operación normal (telemetría, comandos remotos y sincronización).
#define DEBUG_CALIBRACION false

// --- CONFIGURACIÓN DE RED, NODO Y BACKEND ---
const char*  WIFI_SSID     = "Wokwi-GUEST";     // Red Wi-Fi (usar 2.4 GHz en placa física)
const char*  WIFI_PASS     = "";                // Contraseña Wi-Fi
const String NODO_ID       = "nodo_central_01"; // Debe coincidir con core_gardenmodule.nodo_id
const String BACKEND_BASE  = "https://smart-garden-api-django.vercel.app";
const String TELEMETRY_URL = BACKEND_BASE + "/api/iot/telemetry/";
const String COMMANDS_URL  = BACKEND_BASE + "/api/iot/commands/?nodo=" + NODO_ID;
const char*  IOT_API_KEY   = "TU_IOT_API_KEY"; // Cabecera X-API-Key

// --- CONFIGURACIÓN OLED SSD1306 (Bus I2C: SDA=GPIO21, SCL=GPIO22) ---
#define SCREEN_WIDTH  128  // Ancho en píxeles
#define SCREEN_HEIGHT 64   // Alto en píxeles
#define OLED_RESET    -1   // -1 indica pin de reset compartido con el ESP32
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// --- 1. DEFINICIÓN DE PINES SEGUROS (ESP32 DevKit V1) ---
#define DHTPIN  4      // GPIO4: pin digital de datos del DHT11
#define DHTTYPE DHT11  // Modelo del sensor DHT

// Se utilizan pines de ADC1 porque ADC2 entra en conflicto con el radio Wi-Fi
const int pinHumedadSuelo = 34; // ADC1_CH6 (solo entrada): humedad del suelo
const int pinLuz          = 35; // ADC1_CH7 (solo entrada): fotoresistencia / LDR

// Salidas digitales hacia etapa de potencia (transistores NPN 2N2222) y buzzer
const int pinBomba        = 25; // Activa el transistor 2N2222 de la bomba de agua
const int pinPiezo        = 26; // Buzzer piezoeléctrico (alerta térmica y E-STOP)
const int pinNebulizador  = 27; // Activa el transistor 2N2222 del nebulizador

// --- 2. CONSTANTES DE CALIBRACIÓN (3 PUNTOS: 0%, 50%, 100%) ---
// Valores crudos del ADC de 12 bits (rango 0 a 4095) para mapeo lineal en 2 tramos
#if MODO_SIMULADOR
  // Curva calibrada para los sliders virtuales de Velxio
  const int SUELO_SECO     = 0;
  const int SUELO_MEDIO    = 1725;
  const int SUELO_MOJADO   = 3933;

  // Sensor de luz simulado con respuesta inversa (mayor RAW = menor luz)
  const int LUZ_OSCURO     = 4095;
  const int LUZ_MEDIO      = 2037;
  const int LUZ_BRILLANTE  = 178;
#else
  // Curva base para sensores físicos reales en laboratorio
  const int SUELO_SECO     = 3200;
  const int SUELO_MEDIO    = 2200;
  const int SUELO_MOJADO   = 1200;

  const int LUZ_OSCURO     = 200;
  const int LUZ_MEDIO      = 2000;
  const int LUZ_BRILLANTE  = 3800;
#endif

// --- 3. UMBRALES DE CONTROL AUTÓNOMO CON HISTÉRESIS ---
// La banda muerta evita encendidos/apagados constantes cuando la lectura oscila
const int   BOMBA_ON_HUMEDAD   = 30;   // Enciende bomba si humedad de suelo < 30%
const int   BOMBA_OFF_HUMEDAD  = 45;   // Apaga bomba al alcanzar >= 45%
const float NEB_ON_TEMP        = 35.0; // Enciende nebulizador si temperatura > 35.0 °C
const float NEB_OFF_TEMP       = 32.0; // Apaga nebulizador al bajar a <= 32.0 °C

// --- 4. ESTADO GLOBAL, CONTROL REMOTO Y BUFFER OFFLINE ---
DHT dht(DHTPIN, DHTTYPE);       // Instancia del sensor DHT11

bool estadoBomba       = false; // Estado lógico actual de la bomba (true = ON)
bool estadoNebulizador = false; // Estado lógico actual del nebulizador (true = ON)

// Banderas de prioridad remota:
// - modoManual*: impide que la lógica automática sobrescriba una orden manual web/app.
// - paroEmergencia: fuerza ambos actuadores a OFF con máxima prioridad.
bool modoManualBomba       = false;
bool modoManualNebulizador = false;
bool paroEmergencia        = false;

// Caché de las últimas lecturas válidas (usada en OLED y para emitir eco inmediato)
float ultimaTempC     = 0.0;
float ultimaHumAmb    = 0.0;
int   ultimaHumSuelo  = 0;
int   ultimaLuz       = 0;
bool  ultimoDhtValido = false;

// Caché del último estado enviado exitosamente a Django (para disparo inmediato por cambio)
float enviadaTempC       = -999.0;
float enviadaHumAmb      = -999.0;
int   enviadaHumSuelo    = -1;
int   enviadaLuz         = -1;
bool  enviadaBomba       = false;
bool  enviadaNebulizador = false;
bool  tieneEnvioPrevio   = false;

// Buffer circular FIFO en RAM para almacenar telemetría cuando no hay conexión
const int MAX_BUFFER_OFFLINE = 15;        // Capacidad máxima de lecturas retenidas
String bufferOffline[MAX_BUFFER_OFFLINE]; // Arreglo de payloads JSON pendientes
int bufInicio   = 0;                      // Índice del registro más antiguo
int bufCantidad = 0;                      // Cantidad actual de registros en cola

// Temporizadores no bloqueantes basados en millis()
unsigned long ultimoChequeoComandos = 0;
unsigned long ultimoCicloLectura    = 0;
unsigned long ultimoEnvioHTTP       = 0;
unsigned long ultimoReintentoWiFi   = 0;

// Intervalos de ejecución optimizados para baja latencia
const unsigned long INTERVALO_COMANDOS_MS = 2500;  // Consulta comandos remotos cada 2.5 s
const unsigned long INTERVALO_LECTURA_MS  = 1000;  // Lectura de sensores y OLED cada 1 s
const unsigned long INTERVALO_ENVIO_MS    = 5000;  // Latido periódico cada 5 s si no hay cambios
const unsigned long MIN_ENVIO_CAMBIO_MS   = 1200;  // Cooldown mínimo entre envíos por cambio
const unsigned long INTERVALO_WIFI_MS     = 15000; // Reintento de reconexión Wi-Fi cada 15 s

// Declaración anticipada (permite llamar a enviarPayloadHTTP desde emitirEcoInmediato)
bool enviarPayloadHTTP(const String& payload, bool revisarComandos);

/**
 * Registra las lecturas y estados actuales como ya enviados al backend
 * para evitar disparos duplicados por cambio en el siguiente ciclo.
 */
void registrarEstadoEnviado() {
  enviadaTempC       = ultimaTempC;
  enviadaHumAmb      = ultimaHumAmb;
  enviadaHumSuelo    = ultimaHumSuelo;
  enviadaLuz         = ultimaLuz;
  enviadaBomba       = estadoBomba;
  enviadaNebulizador = estadoNebulizador;
  tieneEnvioPrevio   = true;
}

/**
 * Convierte una lectura analógica RAW (0-4095) a porcentaje (0-100%) mediante
 * interpolación lineal por tramos: [p0..p50] -> 0..50% y [p50..p100] -> 50..100%.
 * Soporta tanto sensores directos (p0 < p100) como inversos (p0 > p100).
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
 * Inserta un JSON en el buffer circular FIFO en RAM cuando falla el envío HTTP
 * o no hay Wi-Fi. Si alcanza MAX_BUFFER_OFFLINE, sobrescribe el más antiguo.
 */
void guardarEnBufferOffline(const String& payload) {
  int idx = (bufInicio + bufCantidad) % MAX_BUFFER_OFFLINE;
  if (bufCantidad == MAX_BUFFER_OFFLINE) {
    bufInicio = (bufInicio + 1) % MAX_BUFFER_OFFLINE; // Descarta el registro más viejo
  } else {
    bufCantidad++;
  }
  bufferOffline[idx] = payload;
  Serial.print("[OFFLINE] Guardado en buffer local (");
  Serial.print(bufCantidad);
  Serial.println(" pendientes)");
}

/**
 * Conecta al Wi-Fi en modo estación (cliente) con un límite de espera de 10 s.
 * Si no logra conectar, el microcontrolador sigue operando en modo local autónomo.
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
 * Refleja el estado lógico de los actuadores en los pines físicos del ESP32.
 * El paro de emergencia (E-STOP) prevalece sobre cualquier otro estado.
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
 * Redibuja la pantalla OLED con las últimas lecturas, estado de actuadores,
 * conectividad Wi-Fi, indicador de paro de emergencia [STOP] y cola offline (Q:n).
 */
void actualizarOLED() {
  display.clearDisplay();
  display.setTextSize(1);

  // Fila 1: Temperatura ambiente y etiqueta de E-STOP
  display.setCursor(0, 0);
  display.print("Temp: ");
  if (ultimoDhtValido) {
    display.print(ultimaTempC, 1);
    display.print(" C");
  } else {
    display.print("Error DHT");
  }
  if (paroEmergencia) display.print(" [STOP]");

  // Fila 2: Luz solar
  display.setCursor(0, 12);
  display.print("Luz:  ");
  display.print(ultimaLuz);
  display.print(" %");

  // Fila 3: Humedad del suelo
  display.setCursor(0, 24);
  display.print("H.Suelo: ");
  display.print(ultimaHumSuelo);
  display.print(" %");

  // Fila 4: Humedad relativa ambiente y contador de buffer offline
  display.setCursor(0, 36);
  display.print("H.Amb:  ");
  if (ultimoDhtValido) {
    display.print((int)ultimaHumAmb);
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
}

/**
 * Serializa las últimas lecturas válidas y el estado actual de los actuadores
 * en el formato JSON esperado por TelemetryLogSerializer en Django.
 */
String construirJSON() {
  String json = "{\"nodo\":\"" + NODO_ID + "\",\"sensores\":{\"temperatura\":";
  json += ultimoDhtValido ? String(ultimaTempC, 1) : "null";
  json += ",\"humedadAmbiente\":";
  json += ultimoDhtValido ? String((int)ultimaHumAmb) : "null";
  json += ",\"humedadSuelo\":";
  json += String(ultimaHumSuelo);
  json += ",\"luzSolar\":";
  json += String(ultimaLuz);
  json += "},\"actuadores\":{\"bombaAgua\":";
  json += estadoBomba ? "true" : "false";
  json += ",\"nebulizador\":";
  json += estadoNebulizador ? "true" : "false";
  json += "}}";
  return json;
}

/**
 * Envía confirmación (ACK) a Django para marcar el comando `cmdId` como 'executed'.
 * Usa HTTP/1.0, Connection: close y client.stop() para un cierre limpio del socket TLS.
 */
void confirmarComandoACK(int cmdId) {
  if (WiFi.status() != WL_CONNECTED || cmdId <= 0) return;

  WiFiClientSecure client;
  client.setInsecure(); // Omite validación CA raíz en entorno de prototipo

  HTTPClient http;
  http.useHTTP10(true); // Desactiva chunked transfer y keep-alive (estabilidad TLS)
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
  client.stop(); // Libera completamente el socket TLS

  Serial.print("[CMD] ACK ID ");
  Serial.print(cmdId);
  Serial.print(" -> HTTP ");
  Serial.println(code);
}

/**
 * Parser ligero sin librerías externas que recorre la lista de comandos devuelta
 * por Django (tanto desde GET /api/iot/commands/ como desde POST /api/iot/telemetry/).
 * Aplica cada orden en hardware, envía su ACK y retorna true si ejecutó al menos una.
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

  // Salida rápida si la respuesta no contiene ningún comando pendiente
  if (respuesta.indexOf("\"comando\"", cursor) < 0) return false;

  bool ejecutado = false;
  while (true) {
    // 1. Extrae "id": <entero>
    int idKey = respuesta.indexOf("\"id\":", cursor);
    if (idKey < 0) break;

    int idStart = idKey + 5;
    while (idStart < respuesta.length() && respuesta[idStart] == ' ') idStart++;
    int cmdId = respuesta.substring(idStart).toInt();

    // 2. Extrae "comando": "<nombre>"
    int cmdKey = respuesta.indexOf("\"comando\":", idStart);
    if (cmdKey < 0) break;
    int q1 = respuesta.indexOf("\"", cmdKey + 10);
    int q2 = respuesta.indexOf("\"", q1 + 1);
    if (q1 < 0 || q2 < 0) break;
    String comando = respuesta.substring(q1 + 1, q2);

    // 3. Extrae "valor": true/false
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

    // 4. Actualiza las banderas y estados según la instrucción recibida
    if (comando == "emergency_stop") {
      paroEmergencia = valor;
      if (paroEmergencia) {
        modoManualBomba = false;
        modoManualNebulizador = false;
        tone(pinPiezo, 600, 600); // Alerta sonora grave de paro de emergencia
      }
    } else if (comando == "modo_auto") {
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

    // 5. Acciona el hardware y confirma ejecución al backend
    aplicarActuadoresFisicos();
    confirmarComandoACK(cmdId);
    ejecutado = true;
    cursor = valKey + 8;
  }

  return ejecutado;
}

/**
 * Tras ejecutar un comando remoto, refresca el OLED y dispara un POST inmediato
 * de telemetría para que Supabase Realtime confirme el nuevo estado en web y app
 * sin esperar al ciclo periódico de 5 s.
 */
void emitirEcoInmediato() {
  actualizarOLED();
  if (ultimoDhtValido) {
    String ecoPayload = construirJSON();
    if (enviarPayloadHTTP(ecoPayload, false)) {
      ultimoEnvioHTTP = millis(); // Reinicia temporizador para evitar duplicados
      registrarEstadoEnviado();
    }
  }
}

/**
 * Envía telemetría JSON por HTTPS POST a Django usando HTTP/1.0 y cierre explícito.
 * Cierra siempre la conexión (`http.end()` + `client.stop()`) ANTES de procesar
 * comandos o enviar ACK, eliminando colisiones de sockets TLS.
 */
bool enviarPayloadHTTP(const String& payload, bool revisarComandos) {
  if (WiFi.status() != WL_CONNECTED) return false;

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.useHTTP10(true); // Desactiva chunked transfer y keep-alive
  http.setReuse(false);
  http.setTimeout(8000); // Tolera arranques en frío (cold starts) de Vercel

  if (!http.begin(client, TELEMETRY_URL)) {
    Serial.println("[HTTP] Error al inicializar URL");
    client.stop();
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
    if (exito && revisarComandos) {
      body = http.getString();
    }
  } else {
    Serial.print("[HTTP] Error de envío: ");
    Serial.println(http.errorToString(codigoHTTP));
  }

  // Cierre obligatorio antes de abrir nuevas peticiones (ACK o eco)
  http.end();
  client.stop();

  if (exito && revisarComandos && body.length() > 0) {
    if (procesarComandos(body, true)) {
      emitirEcoInmediato();
    }
  }

  return exito;
}

/**
 * Consulta comandos pendientes cada 2.5 s vía GET /api/iot/commands/.
 * Usa HTTP/1.0 + Connection: close y libera el socket antes de ejecutar ACK y eco.
 */
void consultarComandosRapido() {
  if (WiFi.status() != WL_CONNECTED) return;

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.useHTTP10(true);
  http.setReuse(false);
  http.setTimeout(4000);

  if (!http.begin(client, COMMANDS_URL)) {
    client.stop();
    return;
  }

  http.addHeader("X-API-Key", IOT_API_KEY);
  http.addHeader("Connection", "close");

  int code = http.GET();
  String body = "";

  if (code >= 200 && code < 300) {
    body = http.getString();
  } else {
    Serial.print("[CMD] Error GET comandos -> ");
    Serial.println(code > 0 ? String(code) : http.errorToString(code));
  }

  // Cierre obligatorio antes de procesar comandos, ACK y eco
  http.end();
  client.stop();

  if (body.length() > 0 && procesarComandos(body, false)) {
    emitirEcoInmediato();
  }
}

/**
 * Vacía progresivamente hasta 3 lecturas retenidas en el buffer offline por ciclo
 * apenas se recupera la conectividad, evitando bloquear el loop principal.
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
      break; // Si la red vuelve a fallar, conserva el resto en buffer
    }
  }
}

/**
 * Inicialización ejecutada una sola vez al arrancar el ESP32:
 * configura Serial, DHT11, ADC, pines en estado seguro (LOW), OLED y Wi-Fi.
 */
void setup() {
  Serial.begin(115200);
  dht.begin();

  // Configura el ADC a 12 bits (0-4095) y atenuación de 11 dB (hasta ~3.3 V)
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);

  // Fuerza actuadores apagados en el arranque (fail-safe)
  pinMode(pinBomba, OUTPUT);
  pinMode(pinPiezo, OUTPUT);
  pinMode(pinNebulizador, OUTPUT);
  digitalWrite(pinBomba, LOW);
  digitalWrite(pinPiezo, LOW);
  digitalWrite(pinNebulizador, LOW);

  // Inicializa bus I2C (SDA=21, SCL=22) y pantalla OLED en dirección 0x3C
  Wire.begin(21, 22);
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println(F("Fallo al iniciar SSD1306"));
    for (;;); // Detiene ejecución si no se detecta el display
  }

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
 * Bucle principal no bloqueante gobernado por millis():
 *   0) Reconexión Wi-Fi cada 15 s si se perdió la red.
 *   1) Chequeo rápido de comandos cada 2.5 s (evitado justo tras un POST exitoso).
 *   2) Lectura de sensores, control autónomo y refresco OLED cada 1 s.
 *   3) Envío inmediato ante cambios relevantes (>= 1.2 s) o latido cada 5 s.
 */
void loop() {
  unsigned long ahora = millis();

  // --- 0. RECONEXIÓN WI-FI EN SEGUNDO PLANO ---
  if (WiFi.status() != WL_CONNECTED && (ahora - ultimoReintentoWiFi >= INTERVALO_WIFI_MS)) {
    ultimoReintentoWiFi = ahora;
    Serial.println("[WiFi] Reintentando conexión...");
    WiFi.reconnect();
  }

  // --- 1. CHEQUEO RÁPIDO DE COMANDOS REMOTOS (CADA 2.5 s) ---
  if (!DEBUG_CALIBRACION && (ahora - ultimoChequeoComandos >= INTERVALO_COMANDOS_MS)) {
    ultimoChequeoComandos = ahora;
    consultarComandosRapido();
  }

  // --- 2. LECTURA DE SENSORES, CONTROL AUTÓNOMO Y OLED (CADA 1 s) ---
  if (ahora - ultimoCicloLectura < INTERVALO_LECTURA_MS) {
    return;
  }
  ultimoCicloLectura = ahora;

  float temperaturaC = dht.readTemperature();
  float humedadAmbiente = dht.readHumidity();
  ultimoDhtValido = !(isnan(temperaturaC) || isnan(humedadAmbiente));
  if (ultimoDhtValido) {
    ultimaTempC = temperaturaC;
    ultimaHumAmb = humedadAmbiente;
  }

  int rawLuz = analogRead(pinLuz);
  int rawSuelo = analogRead(pinHumedadSuelo);

  ultimaLuz = mapearTresPuntos(rawLuz, LUZ_OSCURO, LUZ_MEDIO, LUZ_BRILLANTE);
  ultimaHumSuelo = mapearTresPuntos(rawSuelo, SUELO_SECO, SUELO_MEDIO, SUELO_MOJADO);

  if (DEBUG_CALIBRACION) {
    Serial.print("RAW Suelo: "); Serial.print(rawSuelo);
    Serial.print(" ("); Serial.print(ultimaHumSuelo); Serial.print("%) | ");
    Serial.print("RAW Luz: "); Serial.print(rawLuz);
    Serial.print(" ("); Serial.print(ultimaLuz); Serial.println("%)");
  }

  // Control autónomo con histéresis (solo actúa si no hay E-STOP ni control manual remoto)
  if (!paroEmergencia) {
    if (!modoManualBomba) {
      if (ultimaHumSuelo < BOMBA_ON_HUMEDAD) {
        estadoBomba = true;
      } else if (ultimaHumSuelo >= BOMBA_OFF_HUMEDAD) {
        estadoBomba = false;
      }
    }

    if (!modoManualNebulizador) {
      if (!ultimoDhtValido) {
        estadoNebulizador = false; // Fail-safe si el DHT11 falla
      } else if (ultimaTempC > NEB_ON_TEMP) {
        estadoNebulizador = true;
        tone(pinPiezo, 1000, 400); // Alerta sonora por alta temperatura
      } else if (ultimaTempC <= NEB_OFF_TEMP) {
        estadoNebulizador = false;
      }
    }
  }
  aplicarActuadoresFisicos();
  actualizarOLED();

  // --- 3. TELEMETRÍA POR CAMBIO INMEDIATO O LATIDO PERIÓDICO ---
  bool cambioRelevante = !tieneEnvioPrevio ||
                         (fabs(ultimaTempC - enviadaTempC) >= 0.5) ||
                         (fabs(ultimaHumAmb - enviadaHumAmb) >= 2.0) ||
                         (abs(ultimaHumSuelo - enviadaHumSuelo) >= 2) ||
                         (abs(ultimaLuz - enviadaLuz) >= 2) ||
                         (estadoBomba != enviadaBomba) ||
                         (estadoNebulizador != enviadaNebulizador);

  bool tocaEnviarPorCambio = cambioRelevante && (ahora - ultimoEnvioHTTP >= MIN_ENVIO_CAMBIO_MS);
  bool tocaEnviarPeriodico = (ahora - ultimoEnvioHTTP >= INTERVALO_ENVIO_MS);

  if (!DEBUG_CALIBRACION && ultimoDhtValido && (tocaEnviarPorCambio || tocaEnviarPeriodico)) {
    ultimoEnvioHTTP = ahora;

    String payload = construirJSON();
    Serial.println(payload);

    // Primero intenta vaciar lecturas antiguas retenidas en RAM
    sincronizarBufferOffline();

    // Envía la lectura actual; si falla o no hay Wi-Fi, la respalda en el buffer local
    if (enviarPayloadHTTP(payload, true)) {
      registrarEstadoEnviado();
      // Como el POST ya devuelve pending_commands, reinicia el reloj del GET redundante
      ultimoChequeoComandos = millis();
    } else {
      guardarEnBufferOffline(payload);
    }
  }
}
