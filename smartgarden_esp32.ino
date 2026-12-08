/*
 * ============================================================================
 * SMARTGARDEN IoT — FIRMWARE NODO ESP32 (nodo_central_01)
 * ============================================================================
 * Descripción general:
 *   Lee 4 variables ambientales (temperatura, humedad ambiente, humedad de
 *   suelo y luz solar), controla de forma autónoma 2 actuadores (bomba de agua
 *   y nebulizador) con histéresis y alarma sonora, despliega el estado en una
 *   pantalla OLED local y envía telemetría en formato JSON por HTTPS hacia el
 *   backend Django desplegado en Vercel.
 * ============================================================================
 */

// --- LIBRERÍAS REQUERIDAS ---
#include <Wire.h>              // Comunicación I2C (necesaria para la pantalla OLED)
#include <Adafruit_GFX.h>      // Motor gráfico base (texto, coordenadas, formas)
#include <Adafruit_SSD1306.h>  // Driver específico para pantallas OLED SSD1306
#include <DHT.h>               // Lectura de sensores digitales de temp/humedad (DHT11/DHT22)
#include <WiFi.h>              // Gestión de conectividad Wi-Fi en el ESP32
#include <HTTPClient.h>        // Cliente HTTP/HTTPS para realizar peticiones POST
#include <WiFiClientSecure.h>  // Capa TLS/SSL para conexiones HTTPS hacia Vercel

// --- INTERRUPTORES DE ENTORNO (Compilación condicional y depuración) ---
// true  = Usa valores de calibración del simulador (Velxio/Wokwi).
// false = Usa valores calibrados para sensores físicos reales en laboratorio.
#define MODO_SIMULADOR    true

// true  = Imprime valores crudos (RAW) del ADC en el Monitor Serial y pausa el envío HTTP.
// false = Operación normal (imprime JSON y envía telemetría al backend).
#define DEBUG_CALIBRACION false

// --- CONFIGURACIÓN DE RED Y BACKEND ---
const char*  WIFI_SSID   = "Wokwi-GUEST"; // Nombre de la red Wi-Fi (2.4 GHz en placa física)
const char*  WIFI_PASS   = "";            // Contraseña de la red Wi-Fi
const String BACKEND_URL = "https://smart-garden-api-django.vercel.app/api/iot/telemetry/";
const char*  IOT_API_KEY = "pziP3UQnhEHCgSuvc7BVdXbF29JwMOe8"; // Clave enviada en X-API-Key

// --- CONFIGURACIÓN PANTALLA OLED SSD1306 (Bus I2C: SDA=GPIO21, SCL=GPIO22) ---
#define SCREEN_WIDTH  128  // Ancho en píxeles
#define SCREEN_HEIGHT 64   // Alto en píxeles
#define OLED_RESET    -1   // -1 indica que comparte el pin de reset con el ESP32
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// --- 1. DEFINICIÓN DE PINES SEGUROS (ESP32 DevKit V1) ---
#define DHTPIN  4      // GPIO4: Pin digital de datos para el sensor DHT11
#define DHTTYPE DHT11  // Modelo del sensor de temperatura y humedad ambiente

// Se usan pines del bloque ADC1 porque el ADC2 entra en conflicto cuando el Wi-Fi está activo.
const int pinHumedadSuelo = 34; // Entrada analógica (solo lectura) - Sensor humedad de suelo
const int pinLuz          = 35; // Entrada analógica (solo lectura) - Fotoresistencia / LDR

// Salidas digitales hacia etapa de potencia (transistores NPN 2N2222) y alarma sonora
const int pinBomba        = 25; // Activa el transistor 2N2222 que conmuta la bomba de agua
const int pinPiezo        = 26; // Buzzer piezoeléctrico para alerta de alta temperatura
const int pinNebulizador  = 27; // Activa el transistor 2N2222 que conmuta el nebulizador

// --- 2. CONSTANTES DE CALIBRACIÓN (3 PUNTOS: 0%, 50%, 100%) ---
// Valores crudos del ADC de 12 bits (rango 0 a 4095) para mapear linealmente por tramos.
#if MODO_SIMULADOR
  // Curva calibrada para los sliders del simulador Velxio
  const int SUELO_SECO     = 0;
  const int SUELO_MEDIO    = 1725;
  const int SUELO_MOJADO   = 3933;

  // El LDR simulado tiene lógica inversa: mayor valor RAW = menor luz
  const int LUZ_OSCURO     = 4095;
  const int LUZ_MEDIO      = 2037;
  const int LUZ_BRILLANTE  = 178;
#else
  // Curva calibrada para sensores físicos reales (humedad capacitiva inversa y LDR directa)
  const int SUELO_SECO     = 3200;
  const int SUELO_MEDIO    = 2200;
  const int SUELO_MOJADO   = 1200;

  const int LUZ_OSCURO     = 200;
  const int LUZ_MEDIO      = 2000;
  const int LUZ_BRILLANTE  = 3800;
#endif

// --- 3. UMBRALES DE CONTROL CON HISTÉRESIS ---
// La banda muerta (entre ON y OFF) evita encendidos y apagados rápidos cuando el sensor oscila.
const int   BOMBA_ON_HUMEDAD   = 30;   // Enciende bomba si humedad de suelo < 30%
const int   BOMBA_OFF_HUMEDAD  = 45;   // Apaga bomba recién al alcanzar >= 45%
const float NEB_ON_TEMP        = 35.0; // Enciende nebulizador si temperatura > 35.0 °C
const float NEB_OFF_TEMP       = 32.0; // Apaga nebulizador recién al bajar a <= 32.0 °C

// --- ESTADO GLOBAL Y TEMPORIZADORES NO BLOQUEANTES ---
DHT dht(DHTPIN, DHTTYPE);      // Instancia del sensor DHT11
bool estadoBomba = false;      // Estado lógico actual de la bomba (true = ON)
bool estadoNebulizador = false;// Estado lógico actual del nebulizador (true = ON)

// Marcas de tiempo (en milisegundos desde el arranque) para evitar el uso de delay() en loop()
unsigned long ultimoCicloLectura  = 0;
unsigned long ultimoEnvioHTTP     = 0;
unsigned long ultimoReintentoWiFi = 0;

// Frecuencias de ejecución de cada tarea
const unsigned long INTERVALO_LECTURA_MS = 2000;  // Lectura de sensores, control y OLED cada 2 s
const unsigned long INTERVALO_ENVIO_MS   = 5000;  // Envío HTTP POST al backend cada 5 s
const unsigned long INTERVALO_WIFI_MS    = 15000; // Intento de reconexión Wi-Fi cada 15 s

/**
 * Convierte una lectura analógica cruda (0-4095) a porcentaje (0-100%) usando
 * interpolación lineal en dos tramos: [p0 -> p50] (0%-50%) y [p50 -> p100] (50%-100%).
 * Soporta tanto sensores de respuesta directa (p0 < p100) como inversa (p0 > p100).
 */
int mapearTresPuntos(int valor, int p0, int p50, int p100) {
  float resultado;
  if (p0 < p100) {
    // Respuesta directa: a mayor lectura RAW, mayor porcentaje
    if (valor <= p50) {
      resultado = (float)(valor - p0) * 50.0 / (p50 - p0);
    } else {
      resultado = 50.0 + (float)(valor - p50) * 50.0 / (p100 - p50);
    }
  } else {
    // Respuesta inversa: a mayor lectura RAW, menor porcentaje (ej. LDR o sensor capacitivo)
    if (valor >= p50) {
      resultado = (float)(p0 - valor) * 50.0 / (p0 - p50);
    } else {
      resultado = 50.0 + (float)(p50 - valor) * 50.0 / (p50 - p100);
    }
  }
  // Redondea al entero más cercano y acota estrictamente el resultado entre 0 y 100
  return constrain((int)round(resultado), 0, 100);
}

/**
 * Establece la conexión Wi-Fi inicial en modo estación (cliente) con un tiempo
 * máximo de espera de 10 segundos. Si falla, el sistema continúa operando de
 * manera autónoma (control local de actuadores y pantalla OLED sin internet).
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
 * Envía el payload JSON al endpoint de Django en Vercel mediante HTTPS POST.
 * Autentica la petición con la cabecera personalizada X-API-Key.
 */
void enviarTelemetriaHTTP(const String& payload) {
  // Evita bloquear el flujo si no hay conexión a red
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[HTTP] Omitido: sin conexión Wi-Fi");
    return;
  }

  WiFiClientSecure client;
  client.setInsecure(); // Omite validación de certificado CA raíz (práctico para prototipo HTTPS)

  HTTPClient http;
  http.setTimeout(8000); // Timeout de 8 s para tolerar arranques en frío (cold starts) de Vercel

  if (!http.begin(client, BACKEND_URL)) {
    Serial.println("[HTTP] Error al inicializar URL");
    return;
  }

  // Cabeceras requeridas por el backend Django (JSON + API Key de ingesta IoT)
  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-API-Key", IOT_API_KEY);

  int codigoHTTP = http.POST(payload);

  if (codigoHTTP > 0) {
    // Respuesta recibida del servidor (201 = guardado correctamente en Supabase)
    Serial.print("[HTTP] POST enviado - Código: ");
    Serial.println(codigoHTTP);
  } else {
    // Error de transporte/red a nivel cliente (timeout, conexión rechazada, etc.)
    Serial.print("[HTTP] Error de envío: ");
    Serial.println(http.errorToString(codigoHTTP));
  }

  http.end(); // Libera los recursos de red y memoria
}

/**
 * Serializa manualmente las lecturas de sensores y estados de actuadores en el
 * formato JSON esperado por TelemetryLogSerializer en el backend Django.
 * Si el DHT11 falla (dhtValido == false), inserta null en temperatura y humedadAmbiente.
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
 * Inicialización única al encender o reiniciar el ESP32:
 * configura serial, ADC, pines de salida en estado seguro, pantalla OLED y Wi-Fi.
 */
void setup() {
  Serial.begin(115200); // Velocidad de comunicación del Monitor Serial
  dht.begin();          // Inicializa el sensor DHT11

  // Configuración del conversor analógico-digital (ADC) del ESP32
  analogReadResolution(12);       // Resolución de 12 bits (valores de 0 a 4095)
  analogSetAttenuation(ADC_11db); // Amplía el rango de lectura hasta ~3.3 V

  // Configura pines de actuadores como salida y los fuerza apagados al arranque (fail-safe)
  pinMode(pinBomba, OUTPUT);
  pinMode(pinPiezo, OUTPUT);
  pinMode(pinNebulizador, OUTPUT);
  digitalWrite(pinBomba, LOW);
  digitalWrite(pinPiezo, LOW);
  digitalWrite(pinNebulizador, LOW);

  // Inicializa bus I2C (SDA=21, SCL=22) y pantalla OLED en dirección estándar 0x3C
  Wire.begin(21, 22);
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println(F("Fallo al iniciar SSD1306"));
    for (;;); // Detiene la ejecución si no se detecta la pantalla OLED
  }

  // Mensaje de bienvenida en OLED mientras intenta conectar al Wi-Fi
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
 * Bucle principal no bloqueante basado en millis():
 * gestiona reconexión Wi-Fi, muestreo de sensores, control autónomo de actuadores,
 * refresco de OLED y envío periódico de telemetría.
 */
void loop() {
  unsigned long ahora = millis();

  // --- 0. GESTIÓN DE RECONEXIÓN WI-FI EN SEGUNDO PLANO ---
  // Si se perdió la conexión, intenta reconectar cada 15 s sin frenar los sensores
  if (WiFi.status() != WL_CONNECTED && (ahora - ultimoReintentoWiFi >= INTERVALO_WIFI_MS)) {
    ultimoReintentoWiFi = ahora;
    Serial.println("[WiFi] Reintentando conexión...");
    WiFi.reconnect();
  }

  // Control de frecuencia: ejecuta el ciclo principal únicamente cada 2 segundos
  if (ahora - ultimoCicloLectura < INTERVALO_LECTURA_MS) {
    return;
  }
  ultimoCicloLectura = ahora;

  // --- 1. LECTURA Y CALIBRACIÓN DE SENSORES ---
  float temperaturaC = dht.readTemperature();
  float humedadAmbiente = dht.readHumidity();
  // Valida que el DHT11 no haya devuelto NaN (error de lectura o desconexión)
  bool dhtValido = !(isnan(temperaturaC) || isnan(humedadAmbiente));

  int rawLuz = analogRead(pinLuz);
  int rawSuelo = analogRead(pinHumedadSuelo);

  // Convierte las lecturas crudas del ADC a porcentajes (0-100%)
  int porcentajeLuz = mapearTresPuntos(rawLuz, LUZ_OSCURO, LUZ_MEDIO, LUZ_BRILLANTE);
  int porcentajeHumedadSuelo = mapearTresPuntos(rawSuelo, SUELO_SECO, SUELO_MEDIO, SUELO_MOJADO);

  // Salida diagnóstica para ajustar constantes de calibración en laboratorio
  if (DEBUG_CALIBRACION) {
    Serial.print("RAW Suelo: "); Serial.print(rawSuelo);
    Serial.print(" ("); Serial.print(porcentajeHumedadSuelo); Serial.print("%) | ");
    Serial.print("RAW Luz: "); Serial.print(rawLuz);
    Serial.print(" ("); Serial.print(porcentajeLuz); Serial.println("%)");
  }

  // --- 2. LÓGICA DE ACTUACIÓN CON HISTÉRESIS Y FALLO SEGURO ---
  // Control de bomba de agua: enciende < 30%, mantiene estado entre 30%-44%, apaga >= 45%
  if (porcentajeHumedadSuelo < BOMBA_ON_HUMEDAD) {
    estadoBomba = true;
  } else if (porcentajeHumedadSuelo >= BOMBA_OFF_HUMEDAD) {
    estadoBomba = false;
  }
  digitalWrite(pinBomba, estadoBomba ? HIGH : LOW);

  // Control de nebulizador y alarma sonora:
  // Si el DHT11 falla, apaga el nebulizador por seguridad (fail-safe).
  if (!dhtValido) {
    estadoNebulizador = false;
  } else if (temperaturaC > NEB_ON_TEMP) {
    estadoNebulizador = true;
    tone(pinPiezo, 1000, 400); // Pitido de alerta de 1 kHz durante 400 ms
  } else if (temperaturaC <= NEB_OFF_TEMP) {
    estadoNebulizador = false;
  }
  digitalWrite(pinNebulizador, estadoNebulizador ? HIGH : LOW);

  // --- 3. ACTUALIZACIÓN DE PANTALLA OLED ---
  display.clearDisplay();
  display.setTextSize(1);

  // Fila 1: Temperatura ambiente
  display.setCursor(0, 0);
  display.print("Temp: ");
  if (dhtValido) {
    display.print(temperaturaC, 1);
    display.print(" C");
  } else {
    display.print("Error DHT");
  }

  // Fila 2: Radiación / Luz solar
  display.setCursor(0, 12);
  display.print("Luz:  ");
  display.print(porcentajeLuz);
  display.print(" %");

  // Fila 3: Humedad del suelo
  display.setCursor(0, 24);
  display.print("H.Suelo: ");
  display.print(porcentajeHumedadSuelo);
  display.print(" %");

  // Fila 4: Humedad relativa del ambiente
  display.setCursor(0, 36);
  display.print("H.Amb:  ");
  if (dhtValido) {
    display.print((int)humedadAmbiente);
    display.print(" %");
  } else {
    display.print("--");
  }

  // Fila 5 (barra inferior): Estado resumido de Bomba (B), Nebulizador (N) y Wi-Fi (W)
  display.setCursor(0, 52);
  display.print("B:");
  display.print(estadoBomba ? "ON " : "OFF");
  display.print(" N:");
  display.print(estadoNebulizador ? "ON" : "OFF");
  display.print(" W:");
  display.print(WiFi.status() == WL_CONNECTED ? "OK" : "--");

  display.display(); // Vuelca el buffer gráfico hacia la pantalla física

  // --- 4. CONSTRUCCIÓN Y ENVÍO DE TELEMETRÍA A LA NUBE ---
  if (!DEBUG_CALIBRACION) {
    String payload = construirJSON(dhtValido, temperaturaC, humedadAmbiente, porcentajeHumedadSuelo, porcentajeLuz);
    Serial.println(payload); // Registra el JSON saliente en el Monitor Serial

    // Envía por HTTPS cada 5 s solo si el DHT leyó bien (evita HTTP 400 por temperatura null)
    if (dhtValido && (ahora - ultimoEnvioHTTP >= INTERVALO_ENVIO_MS)) {
      ultimoEnvioHTTP = ahora;
      enviarTelemetriaHTTP(payload);
    }
  }
}
