/*
 * ============================================================================
 * SMARTGARDEN IoT — FIRMWARE NODO ESP32 (v4.1: Dual-Core + ISO 27000)
 * ============================================================================
 * Arquitectura desacoplada en 2 núcleos (FreeRTOS):
 *   - Núcleo 1 (loop): Sensores (ADC con media recortada, DHT11 con fail-safe),
 *     control autónomo con histéresis, actuadores, OLED con tolerancia a fallos
 *     y consola Serial segura con buffer fijo + lista blanca (STATUS/STOP/AUTO).
 *   - Núcleo 0 (tareaRedCore0): Wi-Fi (con Modem Sleep en placa física),
 *     HTTPS/TLS (Root CA en producción, HTTP/1.0 + Connection: close),
 *     envío por variación, polling de comandos, ACK, eco inmediato y
 *     buffer offline FIFO estático en RAM (30 lecturas).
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
#include <string.h>
#include <ctype.h>
#include <time.h>

// --- INTERRUPTORES DE ENTORNO ---
#define MODO_SIMULADOR          true             // true = Velxio | false = placa física
#define DEBUG_CALIBRACION       false            // true = RAW ADC + payload en Serial (pausa HTTP)
#define VALIDAR_CERTIFICADO_TLS true// true = valida Root CA PEM (activar también en Velxio tras pegar PEM)
#define PERMITIR_ENVIO_SIN_DHT  false            // Cambiar a true solo si /api/iot/telemetry/ acepta temp/humAmbiente null

// --- CONFIGURACIÓN DE RED, NODO Y BACKEND (ZERO-LEAK) ---
const char*  WIFI_SSID     = "Wokwi-GUEST";
const char*  WIFI_PASS     = "";
const String NODO_ID       = "nodo_central_01";
const String BACKEND_BASE  = "https://smart-garden-api-django.vercel.app";
const String TELEMETRY_URL = BACKEND_BASE + "/api/iot/telemetry/";
const String COMMANDS_URL  = BACKEND_BASE + "/api/iot/commands/?nodo=" + NODO_ID;
const char*  IOT_API_KEY   = "TU_IOT_API_KEY"; // Reemplazar localmente con la clave privada (X-API-Key)

// --- CERTIFICADO RAÍZ PEM (ROOT CA DE VERCEL / ISRG ROOT X1) ---
// Para placa física (o para activar VALIDAR_CERTIFICADO_TLS en Velxio),
// exporta el certificado raíz desde https://smart-garden-api-django.vercel.app
// en formato Base64 (.pem) y pégalo reemplazando las líneas dentro de R"EOF(...)EOF".
const char* ROOT_CA_CERT = R"EOF(
-----BEGIN CERTIFICATE-----
MIIFCzCCAvOgAwIBAgIQf9niwtIEigR0tieibQhopzANBgkqhkiG9w0BAQsFADBH
MQswCQYDVQQGEwJVUzEiMCAGA1UEChMZR29vZ2xlIFRydXN0IFNlcnZpY2VzIExM
QzEUMBIGA1UEAxMLR1RTIFJvb3QgUjEwHhcNMjMxMjEzMDkwMDAwWhcNMjkwMjIw
MTQwMDAwWjA7MQswCQYDVQQGEwJVUzEeMBwGA1UEChMVR29vZ2xlIFRydXN0IFNl
cnZpY2VzMQwwCgYDVQQDEwNXUjEwggEiMA0GCSqGSIb3DQEBAQUAA4IBDwAwggEK
AoIBAQDPbjYWircr7kaYAx1TcA937qNLoHK+jyMtwkfGj1yN+T3mGo7uMyINyRFI
uLBizvRpDXICfd7VJg/DbpvPfg7XIM/GkDujggbaOp3/bFa/3OlhlEXkabxPD8kT
wK1hRHIggdAPK55oamJqj4oiV3lpK+IkM352YyxdvFFpfiMHsf92gfHuuFi1azUV
76HmSCg5lzHZBx+Vp56uz5i8no2KA+Gwl01Qb5NMSh/4233xkJkVf+OW7e4xgepy
PVId3yVkpQtwqp7oqLlHyKdaECVgb0Lh1z/njwzwwoNGMyDmS3cEdqFop10VGO/Y
KHc1rQ6tRuRibuKq+MzvN34PJrMHAgMBAAGjgf4wgfswDgYDVR0PAQH/BAQDAgGG
MB0GA1UdJQQWMBQGCCsGAQUFBwMBBggrBgEFBQcDAjASBgNVHRMBAf8ECDAGAQH/
AgEAMB0GA1UdDgQWBBRmaUnU3iqckQPPiQ4kuA4wA26ILjAfBgNVHSMEGDAWgBTk
rysmcRorSCeFL1JmLO/wiRNxPjA0BggrBgEFBQcBAQQoMCYwJAYIKwYBBQUHMAKG
GGh0dHA6Ly9pLnBraS5nb29nL3IxLmNydDArBgNVHR8EJDAiMCCgHqAchhpodHRw
Oi8vYy5wa2kuZ29vZy9yL3IxLmNybDATBgNVHSAEDDAKMAgGBmeBDAECATANBgkq
hkiG9w0BAQsFAAOCAgEATuazCBEgkWAn+VGQTQIY7rjBidUihJfm1t/mTjo7KQR+
3iDx4o2L06oeF0Q3wpKYpQgI/TeMqUlYMWQmZbWPE0PX8pfsVAE5E5tVOjh34bNA
JwDPVnsZVJwzN3nw5BGQ7sxRspFzIcM/qbbTpNeXf9II4Wsk2+Tv6FSVFZUL3/0u
HradbruDWjRQ4IZ7mYqKiEqk08dpOZ+TmBzwykEGy1/IXberb6Ap1SSnn2+RI7t6
N/fqPCrwwFjp8kg1G6etRATGBaPYCx+GjJMFPX+k97Alvoj3/98SvqdegLPYEPjv
xUclHpiKLD63NMmVarVQddIL6kOvTe5k0pnxRnR+mndGHIQc77TLbcZFeja56Pyn
lSqmer578c7CBrPqo1BVmPyWUK+v6sGuzs7Mq7QQaxVs4710cI/MpPp1ovxMVt17
ENKxLk34LpEKAKVmqwnzbHHRjhXNeCC984XDOwLEp0K4MzHl8ZOWJQAakCdVlFC+
PyA3GP2JX/QLoqWNHGuN9c9vLObDhHVs/L+65De+OdnnjpFGI9xxtsNyRsyaHdFA
f5z7ulOoXDXkHCCej/Ehs5docReNt16W2xbH/EBuirJrOzFE2rtALxksl1TdEjOf
IKXOJfUqQeVI5+hA7V+n1+A/n7Npg0S+5ODytWh5XW54ccN1drJnMK54ttozh0c=
-----END CERTIFICATE-----
)EOF";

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
const int pinBomba        = 25; // Transistor 2N2222 (bomba de agua)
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
  bool  adcListo;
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

// Spinlock para intercambio thread-safe entre Núcleo 1 (hardware) y Núcleo 0 (red)
portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;

LecturaSensor sharedLectura = {0.0f, 0.0f, 0, 0, false, false, false, false};
bool          sharedWifiOk  = false;
int           sharedBufCant = 0;

const int     MAX_COLA_CMD = 8;
ComandoRemoto colaCmd[MAX_COLA_CMD];
int           cmdInicio = 0;
int           cmdCant   = 0;

// --- 5. ESTADO EXCLUSIVO DEL NÚCLEO 1 (HARDWARE, OLED Y SERIAL SEGURO) ---
DHT dht(DHTPIN, DHTTYPE);

LecturaSensor lecturaLocal          = {0.0f, 0.0f, 0, 0, false, false, false, false};
bool          modoManualBomba       = false;
bool          modoManualNebulizador = false;
bool          paroEmergencia        = false;
bool          oledDisponible        = false; // Contingencia: permite operar sin pantalla

// Buffer fijo para entrada Serial segura (evita String dinámico y buffer overflow)
const size_t SERIAL_BUF_SIZE = 24;
char         serialBuf[SERIAL_BUF_SIZE];
size_t       serialIdx       = 0;
bool         serialOverflow  = false;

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

#if MODO_SIMULADOR
  const unsigned long INTERVALO_ADC_MS = 300;   // Respuesta rápida en Velxio
  const unsigned long INTERVALO_DHT_MS = 1000;  // Lectura forzada cada 1 s en simulador
#else
  const unsigned long INTERVALO_ADC_MS = 1000;  // Menor consumo en placa física
  const unsigned long INTERVALO_DHT_MS = 2050;  // Respeta límite físico de 2 s del DHT11
#endif

// --- 6. ESTADO EXCLUSIVO DEL NÚCLEO 0 (RED + BUFFER OFFLINE) ---
const int     MAX_BUFFER_OFFLINE = 30; // ~600 bytes estáticos (cero fragmentación de heap)
LecturaSensor bufferOffline[MAX_BUFFER_OFFLINE];
int           bufInicio   = 0;
int           bufCantidad = 0;

LecturaSensor ultimoEnviado       = {-999.0f, -999.0f, -1, -1, false, false, false, false};
bool          tieneEnvioPrev      = false;
bool          wifiEstabaConectado = false;
bool          ntpSincronizado     = false;

unsigned long ultimoChequeoComandos = 0;
unsigned long ultimoEnvioHTTP       = 0;
unsigned long ultimoReintentoWiFi   = 0;

unsigned long redEnBackoffHasta = 0;
unsigned long backoffActualMs   = 0;
const unsigned long BACKOFF_INICIAL_MS = 4000;
const unsigned long BACKOFF_MAX_MS     = 25000;

#if MODO_SIMULADOR
  const unsigned long INTERVALO_COMANDOS_MS = 3000;  // Polling rápido en Velxio
  const unsigned long INTERVALO_ENVIO_MS    = 5000;  // Latido cada 5 s en simulador
  const unsigned long MIN_ENVIO_CAMBIO_MS   = 700;   // Cooldown corto ante sliders
#else
  const unsigned long INTERVALO_COMANDOS_MS = 5000;  // Ahorro energético en placa física
  const unsigned long INTERVALO_ENVIO_MS    = 15000; // Reduce activaciones de radio Wi-Fi
  const unsigned long MIN_ENVIO_CAMBIO_MS   = 2000;  // Evita ráfagas de transmisión
#endif
const unsigned long INTERVALO_WIFI_MS = 15000;

int enviarPayloadHTTP(const String& payload, bool revisarComandos);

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
// FUNCIONES DE HARDWARE, OLED Y SERIAL SEGURO (SOLO NÚCLEO 1)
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
    if (!modoManualBomba && lecturaLocal.adcListo) {
      if (lecturaLocal.humSuelo < BOMBA_ON_HUMEDAD) {
        lecturaLocal.bomba = true;
      } else if (lecturaLocal.humSuelo >= BOMBA_OFF_HUMEDAD) {
        lecturaLocal.bomba = false;
      }
    }

    if (!modoManualNebulizador) {
      if (!lecturaLocal.dhtValido) {
        lecturaLocal.nebulizador = false; // Fail-safe ante fallo de DHT11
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
        Serial.println(F("[CMD] Bomba ignorada por E-STOP activo"));
      } else {
        modoManualBomba = true;
        lecturaLocal.bomba = cmd.valor;
      }
    } else if (cmd.tipo == CMD_NEB) {
      if (paroEmergencia) {
        Serial.println(F("[CMD] Nebulizador ignorado por E-STOP activo"));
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

/**
 * Imprime un resumen técnico sanitizado por UART (sin secretos ni PII).
 */
void imprimirEstadoSeguroSerial() {
  bool wifiOk;
  int bufCant;
  portENTER_CRITICAL(&stateMux);
  wifiOk = sharedWifiOk;
  bufCant = sharedBufCant;
  portEXIT_CRITICAL(&stateMux);

  Serial.print(F("[STATUS] Nodo="));
  Serial.print(NODO_ID);
  Serial.print(F(" | Temp="));
  if (lecturaLocal.dhtValido) Serial.print(lecturaLocal.tempC, 1);
  else Serial.print(F("ERR"));
  Serial.print(F("C | HumAmb="));
  if (lecturaLocal.dhtValido) Serial.print((int)roundf(lecturaLocal.humAmb));
  else Serial.print(F("ERR"));
  Serial.print(F("% | Suelo="));
  Serial.print(lecturaLocal.humSuelo);
  Serial.print(F("% | Luz="));
  Serial.print(lecturaLocal.luz);
  Serial.print(F("% | Bomba="));
  Serial.print(lecturaLocal.bomba ? F("ON") : F("OFF"));
  Serial.print(F(" | Neb="));
  Serial.print(lecturaLocal.nebulizador ? F("ON") : F("OFF"));
  Serial.print(F(" | ESTOP="));
  Serial.print(paroEmergencia ? F("ON") : F("OFF"));
  Serial.print(F(" | WiFi="));
  Serial.print(wifiOk ? F("OK") : F("OFF"));
  Serial.print(F(" | OLED="));
  Serial.print(oledDisponible ? F("OK") : F("OFF"));
  Serial.print(F(" | ColaOffline="));
  Serial.println(bufCant);
}

/**
 * Lector Serial no bloqueante con programación segura (Criterio 3.1.2):
 * - Buffer char de tamaño fijo (protege contra desbordamiento de memoria).
 * - Filtra caracteres no imprimibles y descarta entradas sobredimensionadas.
 * - Lista blanca estricta: STATUS, STOP, AUTO.
 * - Nunca expone IOT_API_KEY ni credenciales Wi-Fi.
 */
void procesarSerialSeguro() {
  while (Serial.available() > 0) {
    char c = (char)Serial.read();

    if (c == '\r' || c == '\n') {
      if (serialOverflow) {
        Serial.println(F("[SERIAL] Entrada rechazada: excede longitud maxima"));
      } else if (serialIdx > 0) {
        serialBuf[serialIdx] = '\0';

        if (strcmp(serialBuf, "STATUS") == 0) {
          imprimirEstadoSeguroSerial();
        } else if (strcmp(serialBuf, "STOP") == 0) {
          paroEmergencia = true;
          modoManualBomba = false;
          modoManualNebulizador = false;
          tone(pinPiezo, 600, 600);
          aplicarActuadoresFisicos();
          publicarLecturaDesdeCore1(lecturaLocal);
          Serial.println(F("[SERIAL] E-STOP activado localmente"));
        } else if (strcmp(serialBuf, "AUTO") == 0) {
          paroEmergencia = false;
          modoManualBomba = false;
          modoManualNebulizador = false;
          evaluarControlAutonomo();
          publicarLecturaDesdeCore1(lecturaLocal);
          Serial.println(F("[SERIAL] Modo autonomo restaurado"));
        } else {
          Serial.println(F("[SERIAL] Comando no autorizado. Permitidos: STATUS, STOP, AUTO"));
        }
      }
      serialIdx = 0;
      serialOverflow = false;
      continue;
    }

    if (serialOverflow) continue;

    // Ignora espacios iniciales/finales y rechaza caracteres de control fuera de ASCII imprimible
    if (c == ' ' || c == '\t') continue;
    if (!isprint((unsigned char)c)) {
      serialOverflow = true;
      continue;
    }

    if (serialIdx < SERIAL_BUF_SIZE - 1) {
      serialBuf[serialIdx++] = (char)toupper((unsigned char)c);
    } else {
      serialOverflow = true;
    }
  }
}

void actualizarOLED(bool forzar = false) {
  if (!oledDisponible) return; // Contingencia: salida limpia si la OLED falló al iniciar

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
  display.print(F("Temp: "));
  if (lecturaLocal.dhtValido) {
    display.print(lecturaLocal.tempC, 1);
    display.print(F(" C"));
  } else {
    display.print(F("Error DHT"));
  }
  if (paroEmergencia) display.print(F(" [STOP]"));

  display.setCursor(0, 12);
  display.print(F("Luz:  "));
  display.print(lecturaLocal.luz);
  display.print(F(" %"));

  display.setCursor(0, 24);
  display.print(F("H.Suelo: "));
  display.print(lecturaLocal.humSuelo);
  display.print(F(" %"));

  display.setCursor(0, 36);
  display.print(F("H.Amb:  "));
  if (lecturaLocal.dhtValido) {
    display.print(humAmbInt);
    display.print(F(" %"));
  } else {
    display.print(F("--"));
  }
  if (bufCant > 0) {
    display.print(F(" Q:"));
    display.print(bufCant);
  }

  display.setCursor(0, 52);
  display.print(F("B:"));
  display.print(lecturaLocal.bomba ? F("ON ") : F("OFF"));
  display.print(F(" N:"));
  display.print(lecturaLocal.nebulizador ? F("ON") : F("OFF"));
  display.print(F(" W:"));
  display.print(wifiOk ? F("OK") : F("--"));

  display.display();
}

// ============================================================================
// FUNCIONES DE RED, TLS Y BUFFER OFFLINE (SOLO NÚCLEO 0)
// ============================================================================

/**
 * Configura el transporte TLS centralizado (ISO 27000):
 * - En placa física (VALIDAR_CERTIFICADO_TLS = true): valida la cadena contra ROOT_CA_CERT.
 * - En simulador Velxio sin CA cargada: permite operar sin romper el gateway virtual.
 */
void configurarClienteTLS(WiFiClientSecure& client) {
#if VALIDAR_CERTIFICADO_TLS
  client.setCACert(ROOT_CA_CERT);
#else
  client.setInsecure();
#endif
}

/**
 * Sincroniza el reloj UTC vía NTP para validar vigencia de certificados TLS
 * cuando VALIDAR_CERTIFICADO_TLS está activo.
 */
void asegurarHoraNTP() {
#if VALIDAR_CERTIFICADO_TLS
  if (ntpSincronizado) return;
  configTime(0, 0, "pool.ntp.org", "time.nist.gov");
  time_t ahoraEpoch = 0;
  for (int i = 0; i < 10; i++) {
    time(&ahoraEpoch);
    if (ahoraEpoch > 1700000000L) {
      ntpSincronizado = true;
      Serial.println(F("[TLS] Reloj UTC sincronizado via NTP"));
      return;
    }
    vTaskDelay(pdMS_TO_TICKS(250));
  }
  Serial.println(F("[TLS] Aviso: NTP pendiente, se reintentara en siguiente conexion"));
#endif
}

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
  Serial.print(F("[NET] Pausa de respaldo HTTP por "));
  Serial.print(backoffActualMs / 1000);
  Serial.println(F(" s"));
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
  Serial.print(F("[OFFLINE] Encolado en RAM ("));
  Serial.print(bufCantidad);
  Serial.print('/');
  Serial.print(MAX_BUFFER_OFFLINE);
  Serial.println(')');
}

void confirmarComandoACK(int cmdId) {
  if (WiFi.status() != WL_CONNECTED || cmdId <= 0) return;

  WiFiClientSecure client;
  configurarClienteTLS(client);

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

  Serial.print(F("[CMD] ACK #"));
  Serial.print(cmdId);
  Serial.print(F(" -> HTTP "));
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

    Serial.print(F("[CMD] Recibido #"));
    Serial.print(cmdId);
    Serial.print(F(": "));
    Serial.print(comando);
    Serial.print(F(" = "));
    Serial.println(valor ? F("ON") : F("OFF"));

    // Lista blanca estricta de comandos remotos permitidos
    if (comando == "emergency_stop") {
      encolarComandoDesdeCore0(CMD_STOP, valor);
    } else if (comando == "modo_auto") {
      encolarComandoDesdeCore0(CMD_MODO_AUTO, true);
    } else if (comando == "bomba_agua") {
      encolarComandoDesdeCore0(CMD_BOMBA, valor);
    } else if (comando == "nebulizador") {
      encolarComandoDesdeCore0(CMD_NEB, valor);
    } else {
      Serial.println(F("[CMD] Comando remoto desconocido ignorado"));
      cursor = valEnd;
      continue;
    }

    confirmarComandoACK(cmdId);
    ejecutado = true;
    cursor = valEnd;
  }

  return ejecutado;
}

void emitirEcoInmediato() {
  vTaskDelay(pdMS_TO_TICKS(80));
  LecturaSensor snap = leerSnapshotEnCore0();
  bool listoParaEnviar = snap.adcListo && (snap.dhtValido || PERMITIR_ENVIO_SIN_DHT);
  if (listoParaEnviar) {
    String ecoPayload = construirJSONDesde(snap);
    int code = enviarPayloadHTTP(ecoPayload, false);
    if (code >= 200 && code < 300) {
      ultimoEnvioHTTP = millis();
      ultimoEnviado = snap;
      tieneEnvioPrev = true;
    }
  }
}

/**
 * Envía payload JSON por HTTPS POST. Retorna el código HTTP (>0) o error (<0).
 */
int enviarPayloadHTTP(const String& payload, bool revisarComandos) {
  if (WiFi.status() != WL_CONNECTED) return -1;

  WiFiClientSecure client;
  configurarClienteTLS(client);

  HTTPClient http;
  http.useHTTP10(true);
  http.setReuse(false);
  http.setTimeout(7000);

  if (!http.begin(client, TELEMETRY_URL)) {
    Serial.println(F("[HTTP] Error al inicializar URL"));
    client.stop();
    registrarFalloRed();
    return -1;
  }

  http.addHeader("Content-Type", "application/json");
  http.addHeader("X-API-Key", IOT_API_KEY);
  http.addHeader("Connection", "close");

  int codigoHTTP = http.POST(payload);
  bool exito = (codigoHTTP >= 200 && codigoHTTP < 300);
  String body = "";

  if (codigoHTTP > 0) {
    Serial.print(F("[HTTP] POST telemetria -> Codigo: "));
    Serial.println(codigoHTTP);
    if (exito) {
      registrarExitoRed();
      if (revisarComandos) body = http.getString();
    } else if (codigoHTTP >= 500) {
      registrarFalloRed();
    }
  } else {
    Serial.print(F("[HTTP] Error de envio: "));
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

  return codigoHTTP;
}

void consultarComandosRapido() {
  if (WiFi.status() != WL_CONNECTED) return;

  WiFiClientSecure client;
  configurarClienteTLS(client);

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
    Serial.print(F("[CMD] Error GET comandos -> "));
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

  Serial.print(F("[OFFLINE] Sincronizando "));
  Serial.print(bufCantidad);
  Serial.println(F(" lectura(s)..."));

  int enviados = 0;
  while (bufCantidad > 0 && enviados < 2) {
    String payloadAntiguo = construirJSONDesde(bufferOffline[bufInicio]);
    int code = enviarPayloadHTTP(payloadAntiguo, false);
    if (code >= 200 && code < 300) {
      bufInicio = (bufInicio + 1) % MAX_BUFFER_OFFLINE;
      bufCantidad--;
      enviados++;
    } else if (code >= 400 && code < 500) {
      // Descarta un registro rechazado por validación para no atascar la cola FIFO
      Serial.println(F("[OFFLINE] Registro rechazado por API (4xx), descartado"));
      bufInicio = (bufInicio + 1) % MAX_BUFFER_OFFLINE;
      bufCantidad--;
    } else {
      break;
    }
  }
  actualizarEstadoRedCompartido(WiFi.status() == WL_CONNECTED, bufCantidad);
}

/**
 * Tarea dedicada en Núcleo 0: gestiona conectividad, ahorro energético Wi-Fi,
 * telemetría HTTPS, comandos remotos y sincronización offline.
 */
void tareaRedCore0(void* param) {
  WiFi.mode(WIFI_STA);
#if !MODO_SIMULADOR
  WiFi.setSleep(true); // Modem Sleep habilitado en placa física para ahorro energético
#endif
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.println(F("[WIFI] Iniciando conexion en segundo plano (Nucleo 0)..."));

  for (;;) {
    unsigned long ahora = millis();
    bool wifiConectado = (WiFi.status() == WL_CONNECTED);

    if (wifiConectado && !wifiEstabaConectado) {
      wifiEstabaConectado = true;
      registrarExitoRed();
      actualizarEstadoRedCompartido(true, bufCantidad);
      Serial.print(F("[WIFI] Conectado. IP: "));
      Serial.println(WiFi.localIP());
      asegurarHoraNTP();
    } else if (!wifiConectado) {
      if (wifiEstabaConectado) {
        wifiEstabaConectado = false;
        actualizarEstadoRedCompartido(false, bufCantidad);
        Serial.println(F("[WIFI] Conexion perdida. Modo autonomo activo."));
      }
      if (ahora - ultimoReintentoWiFi >= INTERVALO_WIFI_MS) {
        ultimoReintentoWiFi = ahora;
        Serial.println(F("[WIFI] Reintentando conexion..."));
        WiFi.reconnect();
      }
    }

    if (!DEBUG_CALIBRACION) {
      LecturaSensor snap = leerSnapshotEnCore0();
      bool datosListos = snap.adcListo && (snap.dhtValido || PERMITIR_ENVIO_SIN_DHT);

      bool cambioSensor = !tieneEnvioPrev ||
                          (snap.dhtValido && fabsf(snap.tempC - ultimoEnviado.tempC) >= 0.5f) ||
                          (snap.dhtValido && fabsf(snap.humAmb - ultimoEnviado.humAmb) >= 1.0f) ||
                          (abs(snap.humSuelo - ultimoEnviado.humSuelo) >= 1) ||
                          (abs(snap.luz - ultimoEnviado.luz) >= 1);

      bool cambioActuador = !tieneEnvioPrev ||
                            (snap.bomba != ultimoEnviado.bomba) ||
                            (snap.nebulizador != ultimoEnviado.nebulizador);

      bool tocaEnviarPorCambio = (cambioSensor || cambioActuador) &&
                                 (ahora - ultimoEnvioHTTP >= MIN_ENVIO_CAMBIO_MS);
      bool tocaEnviarPeriodico = (ahora - ultimoEnvioHTTP >= INTERVALO_ENVIO_MS);

      bool envioRealizado = false;

      if (datosListos && (tocaEnviarPorCambio || tocaEnviarPeriodico)) {
        if (wifiConectado && !estaEnBackoff(ahora)) {
          ultimoEnvioHTTP = ahora;
          sincronizarBufferOffline();

          if (!estaEnBackoff(millis())) {
            String payload = construirJSONDesde(snap);
#if DEBUG_CALIBRACION
            Serial.println(payload);
#endif
            int code = enviarPayloadHTTP(payload, true);
            if (code >= 200 && code < 300) {
              ultimoEnviado = snap;
              tieneEnvioPrev = true;
              ultimoChequeoComandos = millis();
              envioRealizado = true;
            } else if (code <= 0 || code >= 500) {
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

    vTaskDelay(pdMS_TO_TICKS(50));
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
  if (display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    oledDisponible = true;
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(0, 0);
    display.println(F("SmartGarden v4.1"));
    display.println(F("Dual-Core ISO27000"));
    display.display();
  } else {
    // Plan de contingencia: continúa operando sin pantalla si falla el bus I2C/OLED
    oledDisponible = false;
    Serial.println(F("[OLED] Fallo al iniciar SSD1306. Operando en modo headless."));
  }

  Serial.println(F("[SERIAL] Consola segura lista. Comandos: STATUS, STOP, AUTO"));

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

  // 1. Procesa consola Serial segura y comandos remotos encolados desde Núcleo 0
  procesarSerialSeguro();
  procesarColaComandosCore1();

  // 2. Lectura de sensores analógicos con media recortada de 5 muestras
  bool sensoresActualizados = false;
  if (ahora - ultimoCicloADC >= INTERVALO_ADC_MS) {
    ultimoCicloADC = ahora;

    int rawLuz   = leerADCPromediado(pinLuz);
    int rawSuelo = leerADCPromediado(pinHumedadSuelo);

    lecturaLocal.luz      = mapearTresPuntos(rawLuz, LUZ_OSCURO, LUZ_MEDIO, LUZ_BRILLANTE);
    lecturaLocal.humSuelo = mapearTresPuntos(rawSuelo, SUELO_SECO, SUELO_MEDIO, SUELO_MOJADO);
    lecturaLocal.adcListo = true;
    sensoresActualizados  = true;

#if DEBUG_CALIBRACION
    Serial.print(F("RAW Suelo: ")); Serial.print(rawSuelo);
    Serial.print(F(" (")); Serial.print(lecturaLocal.humSuelo); Serial.print(F("%) | "));
    Serial.print(F("RAW Luz: ")); Serial.print(rawLuz);
    Serial.print(F(" (")); Serial.print(lecturaLocal.luz); Serial.println(F("%)"));
#endif
  }

  // 3. Lectura del DHT11 sin aliasing de caché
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

  actualizarOLED();
  delay(20);
}
