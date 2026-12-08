#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <DHT.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>

// --- INTERRUPTORES DE ENTORNO ---
#define MODO_SIMULADOR    true
#define DEBUG_CALIBRACION false

// --- CONFIGURACIÓN DE RED Y BACKEND ---
const char*  WIFI_SSID   = "Wokwi-GUEST";
const char*  WIFI_PASS   = "";
const String BACKEND_URL = "https://smart-garden-api-django.vercel.app/api/iot/telemetry/";
const char*  IOT_API_KEY = "pziP3UQnhEHCgSuvc7BVdXbF29JwMOe8";

// --- CONFIGURACIÓN OLED SSD1306 (I2C: SDA=GPIO21, SCL=GPIO22) ---
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET    -1
Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);

// --- 1. DEFINICIÓN DE PINES SEGUROS (ESP32 DevKit V1) ---
#define DHTPIN  4
#define DHTTYPE DHT11

const int pinHumedadSuelo = 34; // ADC1_CH6 (seguro con Wi-Fi)
const int pinLuz          = 35; // ADC1_CH7 (seguro con Wi-Fi)
const int pinBomba        = 25; // Señal hacia 2N2222 de la bomba
const int pinPiezo        = 26; // Buzzer piezoeléctrico
const int pinNebulizador  = 27; // Señal hacia 2N2222 del nebulizador

// --- 2. CONSTANTES DE CALIBRACIÓN (3 PUNTOS: 0%, 50%, 100%) ---
#if MODO_SIMULADOR
  const int SUELO_SECO     = 0;
  const int SUELO_MEDIO    = 1725;
  const int SUELO_MOJADO   = 3933;

  const int LUZ_OSCURO     = 4095;
  const int LUZ_MEDIO      = 2037;
  const int LUZ_BRILLANTE  = 178;
#else
  const int SUELO_SECO     = 3200;
  const int SUELO_MEDIO    = 2200;
  const int SUELO_MOJADO   = 1200;

  const int LUZ_OSCURO     = 200;
  const int LUZ_MEDIO      = 2000;
  const int LUZ_BRILLANTE  = 3800;
#endif

// --- 3. UMBRALES CON HISTÉRESIS ---
const int   BOMBA_ON_HUMEDAD   = 30;
const int   BOMBA_OFF_HUMEDAD  = 45;
const float NEB_ON_TEMP        = 35.0;
const float NEB_OFF_TEMP       = 32.0;

// --- ESTADO GLOBAL Y TEMPORIZADORES ---
DHT dht(DHTPIN, DHTTYPE);
bool estadoBomba = false;
bool estadoNebulizador = false;

unsigned long ultimoCicloLectura  = 0;
unsigned long ultimoEnvioHTTP     = 0;
unsigned long ultimoReintentoWiFi = 0;

const unsigned long INTERVALO_LECTURA_MS = 2000;  // Sensores y OLED cada 2 s
const unsigned long INTERVALO_ENVIO_MS   = 5000;  // HTTP POST cada 5 s
const unsigned long INTERVALO_WIFI_MS    = 15000; // Reintento Wi-Fi cada 15 s

int mapearTresPuntos(int valor, int p0, int p50, int p100) {
  float resultado;
  if (p0 < p100) {
    if (valor <= p50) {
      resultado = (float)(valor - p0) * 50.0 / (p50 - p0);
    } else {
      resultado = 50.0 + (float)(valor - p50) * 50.0 / (p100 - p50);
    }
  } else {
    if (valor >= p50) {
      resultado = (float)(p0 - valor) * 50.0 / (p0 - p50);
    } else {
      resultado = 50.0 + (float)(p50 - valor) * 50.0 / (p50 - p100);
    }
  }
  return constrain((int)round(resultado), 0, 100);
}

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

void enviarTelemetriaHTTP(const String& payload) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[HTTP] Omitido: sin conexión Wi-Fi");
    return;
  }

  WiFiClientSecure client;
  client.setInsecure();

  HTTPClient http;
  http.setTimeout(8000); // 8 s para absorber cold starts de Vercel

  if (!http.begin(client, BACKEND_URL)) {
    Serial.println("[HTTP] Error al inicializar URL");
    return;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-API-Key", IOT_API_KEY);

  int codigoHTTP = http.POST(payload);

  if (codigoHTTP > 0) {
    Serial.print("[HTTP] POST enviado - Código: ");
    Serial.println(codigoHTTP);
  } else {
    Serial.print("[HTTP] Error de envío: ");
    Serial.println(http.errorToString(codigoHTTP));
  }

  http.end();
}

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
    Serial.println(F("Fallo al iniciar SSD1306"));
    for (;;);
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

void loop() {
  unsigned long ahora = millis();

  if (WiFi.status() != WL_CONNECTED && (ahora - ultimoReintentoWiFi >= INTERVALO_WIFI_MS)) {
    ultimoReintentoWiFi = ahora;
    Serial.println("[WiFi] Reintentando conexión...");
    WiFi.reconnect();
  }

  if (ahora - ultimoCicloLectura < INTERVALO_LECTURA_MS) {
    return;
  }
  ultimoCicloLectura = ahora;

  // --- 1. LECTURA Y CALIBRACIÓN DE SENSORES ---
  float temperaturaC = dht.readTemperature();
  float humedadAmbiente = dht.readHumidity();
  bool dhtValido = !(isnan(temperaturaC) || isnan(humedadAmbiente));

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

  // --- 2. LÓGICA DE ACTUACIÓN CON HISTÉRESIS Y FALLO SEGURO ---
  if (porcentajeHumedadSuelo < BOMBA_ON_HUMEDAD) {
    estadoBomba = true;
  } else if (porcentajeHumedadSuelo >= BOMBA_OFF_HUMEDAD) {
    estadoBomba = false;
  }
  digitalWrite(pinBomba, estadoBomba ? HIGH : LOW);

  if (!dhtValido) {
    estadoNebulizador = false;
  } else if (temperaturaC > NEB_ON_TEMP) {
    estadoNebulizador = true;
    tone(pinPiezo, 1000, 400);
  } else if (temperaturaC <= NEB_OFF_TEMP) {
    estadoNebulizador = false;
  }
  digitalWrite(pinNebulizador, estadoNebulizador ? HIGH : LOW);

  // --- 3. ACTUALIZACIÓN DE OLED ---
  display.clearDisplay();
  display.setTextSize(1);

  display.setCursor(0, 0);
  display.print("Temp: ");
  if (dhtValido) {
    display.print(temperaturaC, 1);
    display.print(" C");
  } else {
    display.print("Error DHT");
  }

  display.setCursor(0, 12);
  display.print("Luz:  ");
  display.print(porcentajeLuz);
  display.print(" %");

  display.setCursor(0, 24);
  display.print("H.Suelo: ");
  display.print(porcentajeHumedadSuelo);
  display.print(" %");

  display.setCursor(0, 36);
  display.print("H.Amb:  ");
  if (dhtValido) {
    display.print((int)humedadAmbiente);
    display.print(" %");
  } else {
    display.print("--");
  }

  display.setCursor(0, 52);
  display.print("B:");
  display.print(estadoBomba ? "ON " : "OFF");
  display.print(" N:");
  display.print(estadoNebulizador ? "ON" : "OFF");
  display.print(" W:");
  display.print(WiFi.status() == WL_CONNECTED ? "OK" : "--");

  display.display();

  // --- 4. CONSTRUCCIÓN Y ENVÍO DE TELEMETRÍA ---
  if (!DEBUG_CALIBRACION) {
    String payload = construirJSON(dhtValido, temperaturaC, humedadAmbiente, porcentajeHumedadSuelo, porcentajeLuz);
    Serial.println(payload);

    // Solo enviamos al backend si el DHT leyó bien para evitar 400 por temperatura null
    if (dhtValido && (ahora - ultimoEnvioHTTP >= INTERVALO_ENVIO_MS)) {
      ultimoEnvioHTTP = ahora;
      enviarTelemetriaHTTP(payload);
    }
  }
}
