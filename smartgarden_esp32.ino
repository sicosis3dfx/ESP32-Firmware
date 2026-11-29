/*
 * ============================================================================
 * SmartGarden IoT - Firmware Unificado para ESP32 DevKit V1
 * Ramo: Aplicaciones Móviles para IoT (TI3042)
 *
 * Incluye:
 *  - Lectura real de sensores: DHT11/DHT22, LDR (Luz) y Humedad de Suelo
 *  - Actuadores físicos: Motor DC 1 (Bomba), Motor DC 2 (Nebulizador), Piezo
 *  - Pantalla LCD 16x2 I2C (0x27)
 *  - Sincronización Wi-Fi en tiempo real con Firebase Realtime Database
 *    (compatible con Web-React y Client-Android, incluyendo Parada de Emergencia)
 * ============================================================================
 */

#include <WiFi.h>
#include <HTTPClient.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>

// --- 1. CONFIGURACIÓN DE RED WI-FI (2.4 GHz) ---
// En el laboratorio usa el Hotspot 2.4 GHz de tu celular
const char* WIFI_SSID     = "TU_RED_WIFI";
const char* WIFI_PASSWORD = "TU_PASSWORD_WIFI";

// --- 2. CONFIGURACIÓN DE FIREBASE REALTIME DATABASE ---
const char* FIREBASE_HOST = "https://smartgarden-web-react-iot-default-rtdb.firebaseio.com";
// Aislamiento Multi-Usuario: usa tu mismo usuario de SmartGarden (en minúsculas)
const char* SMARTGARDEN_USUARIO = "sicosis3dfx";

// --- 3. DEFINICIÓN DE PINES (ESP32 DevKit V1) ---
#define DHTPIN  15
// IMPORTANTE:
//  - Kit físico azul del instituto -> DHT11
//  - Simulador Velxio (sensor blanco) -> DHT22
#define DHTTYPE DHT11

const int PIN_LUZ           = 35; // LDR (ADC1 - compatible con Wi-Fi)
// Movido de GPIO 2 a GPIO 34 (ADC1) porque en el ESP32 físico el ADC2 se bloquea al usar Wi-Fi
const int PIN_HUMEDAD_SUELO = 34; // Sensor de humedad de suelo (ADC1)

const int PIN_BOMBA         = 25; // Motor DC 1: Bomba de agua (vía transistor + diodo 1N4007)
const int PIN_PIEZO         = 26; // Buzzer / Alarma sonora
const int PIN_NEBULIZADOR   = 27; // Motor DC 2: Nebulizador / Dosificador (vía transistor + diodo)
const int PIN_LED_ESTADO    = 2;  // LED azul integrado (encendido = Wi-Fi conectado)

// Umbrales autónomos locales (respaldo si no hay control manual)
const int   UMBRAL_SUELO_SECO_PCT = 30;
const float UMBRAL_CALOR_CRITICO  = 35.0;
const float UMBRAL_HELADA_C       = 0.0;

DHT dht(DHTPIN, DHTTYPE);
// Pantalla LCD 16x2 I2C (en ESP32: SDA -> GPIO 21, SCL -> GPIO 22)
LiquidCrystal_I2C lcd(0x27, 16, 2);

unsigned long ultimoCicloMs = 0;
const unsigned long INTERVALO_CICLO_MS = 2000; // Cada 2 segundos

// Últimas lecturas válidas del DHT para no detener el sistema si falla un pulso
float ultimaTemperaturaC    = 24.0;
float ultimaHumedadAmbiente = 55.0;

// Estado de actuadores comandado remotamente desde Web / Android
bool remotoBombaAgua        = false;
bool remotoNebulizador      = false;
bool remotoParadaEmergencia = false;

void conectarWiFi();
void enviarTelemetriaFirebase(float temp, float humSuelo, float humAmb, float luz);
void consultarActuadoresFirebase();

void setup() {
  Serial.begin(115200);
  dht.begin();

  pinMode(PIN_BOMBA, OUTPUT);
  pinMode(PIN_PIEZO, OUTPUT);
  pinMode(PIN_NEBULIZADOR, OUTPUT);
  pinMode(PIN_LED_ESTADO, OUTPUT);

  digitalWrite(PIN_BOMBA, LOW);
  digitalWrite(PIN_NEBULIZADOR, LOW);
  digitalWrite(PIN_LED_ESTADO, LOW);

  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0);
  lcd.print("SmartGarden IoT");
  lcd.setCursor(0, 1);
  lcd.print("Conectando WiFi");

  Serial.println("\n[SmartGarden ESP32] Iniciando sistema...");
  conectarWiFi();

  delay(1000);
  lcd.clear();
}

void loop() {
  // Reconectar Wi-Fi automáticamente si se cae
  if (WiFi.status() != WL_CONNECTED) {
    digitalWrite(PIN_LED_ESTADO, LOW);
    conectarWiFi();
  }

  if (millis() - ultimoCicloMs >= INTERVALO_CICLO_MS) {
    ultimoCicloMs = millis();

    // --- 1. TEMPERATURA Y HUMEDAD AMBIENTE (DHT11/DHT22) ---
    float tempLeida = dht.readTemperature();
    float humAmbLeida = dht.readHumidity();

    if (!isnan(tempLeida) && !isnan(humAmbLeida)) {
      ultimaTemperaturaC    = tempLeida;
      ultimaHumedadAmbiente = humAmbLeida;
    } else {
      Serial.println("[Sensor] Advertencia: fallo lectura DHT, usando ultimo valor valido.");
    }

    // --- 2. LUZ (LDR) ---
    int lecturaLuz = analogRead(PIN_LUZ);
    int porcentajeLuz = constrain(map(lecturaLuz, 0, 4095, 100, 0), 0, 100);

    // --- 3. HUMEDAD DE SUELO ---
    int lecturaHumedad = analogRead(PIN_HUMEDAD_SUELO);
    // Si tu sonda marca al revés (seco=4095, mojado=0), cambia (0, 4095, 0, 100) por (0, 4095, 100, 0)
    int porcentajeHumedadSuelo = constrain(map(lecturaHumedad, 0, 4095, 0, 100), 0, 100);

    // --- 4. CONSULTAR COMANDOS REMOTOS (Web / Android vía Firebase) ---
    consultarActuadoresFirebase();

    // --- 5. LÓGICA DE ACTUACIÓN (Remoto + Autónomo + Parada de Emergencia) ---
    bool estadoBomba = false;
    bool estadoNebulizador = false;

    if (remotoParadaEmergencia) {
      // Corte total de seguridad ordenado desde la App o la Web
      digitalWrite(PIN_BOMBA, LOW);
      digitalWrite(PIN_NEBULIZADOR, LOW);
      noTone(PIN_PIEZO);
    } else {
      // Bomba (Motor DC 1): se activa si la app/web la enciende O si el suelo está seco (< 30%)
      estadoBomba = remotoBombaAgua || (porcentajeHumedadSuelo < UMBRAL_SUELO_SECO_PCT);
      digitalWrite(PIN_BOMBA, estadoBomba ? HIGH : LOW);

      // Nebulizador (Motor DC 2): se activa si la app/web lo enciende O si hay calor crítico (> 35°C)
      estadoNebulizador = remotoNebulizador || (ultimaTemperaturaC > UMBRAL_CALOR_CRITICO);
      digitalWrite(PIN_NEBULIZADOR, estadoNebulizador ? HIGH : LOW);

      // Alarma sonora (Piezo) por calor crítico o riesgo de helada
      if (ultimaTemperaturaC > UMBRAL_CALOR_CRITICO || ultimaTemperaturaC <= UMBRAL_HELADA_C) {
        tone(PIN_PIEZO, 1000, 400);
      }
    }

    // --- 6. ACTUALIZACIÓN DE INTERFAZ LOCAL (LCD 16x2) ---
    if (remotoParadaEmergencia) {
      lcd.setCursor(0, 0);
      lcd.print("PARADA EMERGENC.");
      lcd.setCursor(0, 1);
      lcd.print("Actuadores OFF  ");
    } else {
      lcd.setCursor(0, 0);
      lcd.print("T:");
      lcd.print(ultimaTemperaturaC, 1);
      lcd.print("C L:");
      lcd.print(porcentajeLuz);
      lcd.print("%   ");

      lcd.setCursor(0, 1);
      lcd.print("Hs:");
      lcd.print(porcentajeHumedadSuelo);
      lcd.print("% Ha:");
      lcd.print((int)ultimaHumedadAmbiente);
      lcd.print("%   ");
    }

    // --- 7. ENVÍO EN TIEMPO REAL A FIREBASE (Web & Android) ---
    enviarTelemetriaFirebase(
      ultimaTemperaturaC,
      (float)porcentajeHumedadSuelo,
      ultimaHumedadAmbiente,
      (float)porcentajeLuz
    );

    // --- 8. MONITOR SERIAL (Diagnóstico JSON) ---
    Serial.print("{\"nodo\":\"ESP32-SmartGarden-01\",\"sensores\":{\"temperatura\":");
    Serial.print(ultimaTemperaturaC, 1);
    Serial.print(",\"humedadSuelo\":");
    Serial.print(porcentajeHumedadSuelo);
    Serial.print(",\"humedadAmbiente\":");
    Serial.print(ultimaHumedadAmbiente, 1);
    Serial.print(",\"luzSolar\":");
    Serial.print(porcentajeLuz);
    Serial.print("},\"actuadores\":{\"bombaAgua\":");
    Serial.print(estadoBomba ? "true" : "false");
    Serial.print(",\"nebulizador\":");
    Serial.print(estadoNebulizador ? "true" : "false");
    Serial.print(",\"paradaEmergencia\":");
    Serial.print(remotoParadaEmergencia ? "true" : "false");
    Serial.println("}}");
  }
}

void conectarWiFi() {
  Serial.print("[Wi-Fi] Conectando a: ");
  Serial.println(WIFI_SSID);

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  int intentos = 0;
  while (WiFi.status() != WL_CONNECTED && intentos < 20) {
    delay(500);
    Serial.print(".");
    intentos++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\n[Wi-Fi] Conectado exitosamente.");
    Serial.print("[Wi-Fi] IP asignada: ");
    Serial.println(WiFi.localIP());
    digitalWrite(PIN_LED_ESTADO, HIGH);
  } else {
    Serial.println("\n[Wi-Fi] Sin conexion (modo autonomo local activo). Reintentando luego...");
  }
}

void enviarTelemetriaFirebase(float temp, float humSuelo, float humAmb, float luz) {
  if (WiFi.status() != WL_CONNECTED) return;

  HTTPClient http;
  String url = String(FIREBASE_HOST) + "/telemetria/" + String(SMARTGARDEN_USUARIO) + "/actual.json";

  http.begin(url);
  http.setTimeout(2500);
  http.addHeader("Content-Type", "application/json");

  // PATCH actualiza los sensores sin sobrescribir /actual/actuadores si la Web/App escribieron ahí
  String payload = "{";
  payload += "\"temperatura\":" + String(temp, 1) + ",";
  payload += "\"humedad\":" + String(humSuelo, 1) + ",";
  payload += "\"humedadAmbiente\":" + String(humAmb, 1) + ",";
  payload += "\"luz\":" + String(luz, 1) + ",";
  payload += "\"nodo\":\"ESP32-SmartGarden-01\",";
  payload += "\"user\":\"" + String(SMARTGARDEN_USUARIO) + "\"";
  payload += "}";

  int httpCode = http.PATCH(payload);

  if (httpCode <= 0) {
    Serial.print("[Firebase Error PUT/PATCH] Codigo HTTP: ");
    Serial.println(httpCode);
  }

  http.end();
}

void consultarActuadoresFirebase() {
  if (WiFi.status() != WL_CONNECTED) return;

  HTTPClient http;
  String url = String(FIREBASE_HOST) + "/telemetria/" + String(SMARTGARDEN_USUARIO) + "/actuadores.json";

  http.begin(url);
  http.setTimeout(2500);
  int httpCode = http.GET();

  if (httpCode == HTTP_CODE_OK) {
    String respuesta = http.getString();
    respuesta.replace(" ", "");

    if (respuesta != "null" && respuesta.length() > 2) {
      remotoParadaEmergencia = (respuesta.indexOf("\"paradaEmergencia\":true") >= 0);
      remotoBombaAgua        = (respuesta.indexOf("\"bombaAgua\":true") >= 0);
      remotoNebulizador      = (respuesta.indexOf("\"nebulizador\":true") >= 0);
    }
  }

  http.end();
}
