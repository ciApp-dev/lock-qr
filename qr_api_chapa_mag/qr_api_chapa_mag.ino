#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Wiegand.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <WiFiClientSecure.h>

// =====================================================
// CONFIGURACION GENERAL
// =====================================================

const char* apiUrl = "https://app.door.ciapps.com.mx/api/";

volatile bool validacionEnCurso = false;

// Nombre y contraseña del portal.
// IMPORTANTE: cambiar la contraseña antes de producción.
const char* AP_SSID = "ControlAcceso-Setup";
const char* AP_PASSWORD = "password";

const char* MDNS_HOSTNAME = "lock";
bool mdnsActivo = false;

// Tiempo máximo inicial para conectar al router.
const unsigned long WIFI_TIMEOUT = 15000;

// Tiempos de reconexión y sincronización.
const unsigned long WIFI_RETRY_INTERVAL = 30000;
const unsigned long SYNC_INTERVAL = 3600000;
const unsigned long SYNC_RETRY_INTERVAL = 300000;

// No se aplica cooldown por codigo: un QR autorizado puede leerse consecutivamente.

// =====================================================
// PINES LECTOR QR
// =====================================================

#define PIN_D0 14
#define PIN_D1 27
#define PIN_LED_LECTOR 25
#define PIN_BEEP_LECTOR 26

// =====================================================
// BUFFER TECLADO WIEGAND
// =====================================================
String bufferTeclado = "";
unsigned long ultimaTeclaMillis = 0;
const unsigned long TIMEOUT_TECLADO = 5000; // 5 segundos para terminar de escribir el PIN

unsigned long ultimoCodigoValidado = 0;
bool debeMarcarCodigoUsado = false;

// =====================================================
// PINES RELE
// =====================================================

#define PIN_RELE 21

// NO MODIFICAR: polaridad confirmada en el montaje.
#define RELE_ACTIVADO HIGH
#define RELE_DESACTIVADO LOW

// =====================================================
// SENSORES DE SALIDA
// =====================================================

#define NUM_SENSORES 4

const int pinesSensores[NUM_SENSORES] = {
  33,
  32,
  23,
  19
};

// =====================================================
// OBJETOS
// =====================================================

Wiegand w(PIN_D0, PIN_D1);

Preferences preferencias;
WebServer server(80);
DNSServer dnsServer;

SemaphoreHandle_t fsMutex = NULL;

// =====================================================
// ESTADOS DE LITTLEFS
// =====================================================

bool fsDisponible = false;

// =====================================================
// WIFI
// =====================================================

String wifiSSID = "";
String wifiPassword = "";

bool portalActivo = false;
bool tieneCredenciales = false;
bool wifiConectado = false;

unsigned long inicioIntentoWiFi = 0;
unsigned long ultimoIntentoReconectar = 0;
unsigned long inicioConexionEstable = 0;

const unsigned long TIEMPO_ESTABILIDAD_WIFI = 10000;

bool reinicioPendiente = false;
unsigned long momentoReinicio = 0;

// =====================================================
// SINCRONIZACION
// =====================================================

volatile bool syncTaskRunning = false;
volatile bool sincronizacionExitosa = false;

bool primeraSincronizacion = true;

unsigned long ultimoIntentoSync = 0;

// =====================================================
// TIEMPOS DE SENSORES
// =====================================================

const unsigned long tiempoApertura = 6000;
const unsigned long debounceSensor = 50;

// Eventos de botones capturados por interrupcion para no depender del tiempo
// que tarde el loop atendiendo WiFi, servidor web o validaciones QR.
volatile uint8_t sensoresPendientes = 0;
portMUX_TYPE muxSensores = portMUX_INITIALIZER_UNLOCKED;
unsigned long ultimoEventoSensor[NUM_SENSORES] = {0, 0, 0, 0};

// =====================================================
// CONTROL NO BLOQUEANTE DE PUERTA
// =====================================================

bool puertaAbierta = false;
unsigned long momentoCierrePuerta = 0;

// =====================================================
// FEEDBACK DEL LECTOR
// =====================================================

enum FeedbackMode {
  FEEDBACK_NONE,
  FEEDBACK_GRANTED,
  FEEDBACK_DENIED
};

FeedbackMode feedbackActual = FEEDBACK_NONE;

unsigned long siguienteFeedback = 0;

int pasoFeedbackDenegado = 0;

bool aperturaQRPendiente = false;
unsigned long momentoAperturaQR = 0;

// =====================================================
// PROTOTIPOS
// =====================================================

void iniciarWiFi();
void activarPortal();
void cerrarPortal();
void gestionarWiFi();
void gestionarMDNS();
void iniciarServidorWeb();
void gestionarPortal();

void abrirPuerta();
void actualizarPuerta();

void feedbackConcedido();
void feedbackAperturaSensor();
void feedbackDenegado();
void actualizarFeedback();

void revisarSensoresSalida();
void IRAM_ATTR sensor0ISR();
void IRAM_ATTR sensor1ISR();
void IRAM_ATTR sensor2ISR();
void IRAM_ATTR sensor3ISR();
bool codigoExisteEnBaseLocal(unsigned long codigo);
void validarAccesoLocal(unsigned long codigo);
void validarAcceso(unsigned long codigo);

void iniciarSincronizacion();
void tareaSincronizacion(void* parametro);
void gestionarSincronizacion();

void onData0();
void onData1();
void procesarTeclaWiegand(uint8_t tecla);
void actualizarTimeoutTeclado();
void notificarAperturaCodigo();

// =====================================================
// SETUP
// =====================================================

void setup() {
  Serial.begin(115200);

  // RELE
  pinMode(PIN_RELE, OUTPUT);
  digitalWrite(PIN_RELE, RELE_DESACTIVADO);

  // LED Y BUZZER
  pinMode(PIN_LED_LECTOR, OUTPUT);
  pinMode(PIN_BEEP_LECTOR, OUTPUT);
  digitalWrite(PIN_LED_LECTOR, HIGH);
  digitalWrite(PIN_BEEP_LECTOR, HIGH);

  // SENSORES (4 ENTRADAS)
  // Se conserva la activacion en LOW: contacto NO entre GPIO y GND.
  for (int i = 0; i < NUM_SENSORES; i++) {
    pinMode(pinesSensores[i], INPUT_PULLUP);
  }

  // Las interrupciones registran la pulsacion aunque alguna tarea tarde
  // en devolver el control al loop principal.
  attachInterrupt(digitalPinToInterrupt(pinesSensores[0]), sensor0ISR, FALLING);
  attachInterrupt(digitalPinToInterrupt(pinesSensores[1]), sensor1ISR, FALLING);
  attachInterrupt(digitalPinToInterrupt(pinesSensores[2]), sensor2ISR, FALLING);
  attachInterrupt(digitalPinToInterrupt(pinesSensores[3]), sensor3ISR, FALLING);

  // LITTLEFS
  Serial.println("[INICIO] Creando mutex LittleFS...");
  fsMutex = xSemaphoreCreateMutex();
  if (fsMutex == NULL) {
    Serial.println("[ERROR] No se pudo crear fsMutex.");
  }

  Serial.println("[INICIO] Montando LittleFS...");
  if (LittleFS.begin(true)) {
    fsDisponible = true;
    Serial.println("LittleFS iniciado correctamente.");
  } else {
    fsDisponible = false;
    Serial.println("ERROR: No se pudo montar LittleFS.");
  }

  
// INICIALIZAR LECTOR WIEGAND
Serial.println("[INICIO] Inicializando lector Wiegand...");

w.setup(onData0, onData1, true, 50, 10000, 2, 1000);

Serial.println("[OK] Lector Wiegand inicializado.");

  // SERVIDOR WEB Y WIFI
  // SERVIDOR WEB Y WIFI

Serial.println("[DEBUG] Antes de iniciarWiFi()");
iniciarWiFi();
Serial.println("[DEBUG] Despues de iniciarWiFi()");

Serial.println("[DEBUG] Antes de iniciarServidorWeb()");
iniciarServidorWeb();
Serial.println("[DEBUG] Despues de iniciarServidorWeb()");



  Serial.println("================================");
  Serial.println(" SISTEMA DE ACCESO INICIADO");
  Serial.println(" 4 SENSORES DE SALIDA");
  Serial.println(" PRUEBA: 4 SENSORES + FEEDBACK");
  Serial.println("================================");
}

// =====================================================
// LOOP PRINCIPAL
// =====================================================

void loop() {
  // Sensores de salida
  revisarSensoresSalida();

  // LECTOR WIEGAND
  uint64_t data;
  int bits = w.getData(&data);

  if (bits > 0) {

    if (bits == 4 || bits == 8) {

      uint8_t tecla = (uint8_t)(data & 0x0F);
      procesarTeclaWiegand(tecla);

    } else {

      bufferTeclado = "";

      unsigned long numeroQR = (unsigned long)(data >> 1);

      if (bits == 26) {
        numeroQR = (numeroQR & 0x0000FFFF);
      }

      Serial.println("\n--- LECTURA QR DETECTADA ---");
      Serial.print("BITS: ");
      Serial.println(bits);
      Serial.print("VALOR FILTRADO: ");
      Serial.println(numeroQR);

      validarAcceso(numeroQR);
    }
  }

  // FUNCIONES GENERALES
  actualizarTimeoutTeclado();
  actualizarPuerta();
  actualizarFeedback();

  gestionarWiFi();
  gestionarMDNS();
  gestionarPortal();
  gestionarSincronizacion();

  if (reinicioPendiente && millis() >= momentoReinicio) {
    ESP.restart();
  }

  delay(1);
}

// =====================================================
// INICIAR WIFI
// =====================================================

void iniciarWiFi() {
  preferencias.begin("wifi-config", false);
  wifiSSID = preferencias.getString("ssid", "");
  wifiPassword = preferencias.getString("pass", "");
  tieneCredenciales = wifiSSID.length() > 0;

  WiFi.setSleep(false);
  WiFi.setAutoReconnect(true);

  if (!tieneCredenciales) {
    Serial.println("No existen credenciales WiFi.");
    activarPortal();
    return;
  }

  Serial.print("Intentando conectar a: ");
  Serial.println(wifiSSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(wifiSSID.c_str(), wifiPassword.c_str());
  inicioIntentoWiFi = millis();
}

// =====================================================
// GESTIONAR CONEXION WIFI
// =====================================================

void gestionarWiFi() {

  // Mientras el portal este activo, no intentar conectar
  // al router. Esto permite realizar el escaneo de redes.
  if (portalActivo) {
    return;
  }

  bool conectado = WiFi.status() == WL_CONNECTED;

  if (conectado) {

    if (!wifiConectado) {
      wifiConectado = true;

      Serial.println("WiFi conectado.");
      Serial.print("IP: ");
      Serial.println(WiFi.localIP());

      primeraSincronizacion = true;
    }

    return;
  }

  if (wifiConectado) {
    wifiConectado = false;
    inicioConexionEstable = 0;

    Serial.println("Se perdio la conexion WiFi.");

    activarPortal();
    return;
  }

  if (!portalActivo &&
      millis() - inicioIntentoWiFi >= WIFI_TIMEOUT) {

    Serial.println("Tiempo de conexion agotado.");

    activarPortal();
    return;
  }
}

// =====================================================
// ACTIVAR / CERRAR PORTAL WIFI
// =====================================================

void activarPortal() {
  if (portalActivo) return;

  Serial.println("Activando portal de configuracion...");

  inicioConexionEstable = 0;

  // Detener cualquier intento de conexion anterior
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false, false);

  WiFi.mode(WIFI_AP_STA);

  if (!WiFi.softAP(AP_SSID, AP_PASSWORD)) {
    Serial.println("ERROR: No se pudo iniciar el AP.");
    return;
  }

  portalActivo = true;

  Serial.print("Red: ");
  Serial.println(AP_SSID);

  Serial.print("IP del portal: ");
  Serial.println(WiFi.softAPIP());

  dnsServer.start(53, "*", WiFi.softAPIP());

  iniciarServidorWeb();
}

void cerrarPortal() {
  if (!portalActivo) return;

  dnsServer.stop();

  WiFi.softAPdisconnect(true);

  WiFi.mode(WIFI_STA);

  WiFi.setAutoReconnect(true);

  portalActivo = false;
  inicioConexionEstable = 0;

  Serial.println("Portal de configuracion cerrado.");
}

// =====================================================
// MDNS (lock.local)
// =====================================================

void gestionarMDNS() {
  bool tieneRed = (WiFi.status() == WL_CONNECTED) || portalActivo;

  if (tieneRed && !mdnsActivo) {
    if (MDNS.begin(MDNS_HOSTNAME)) {
      MDNS.addService("http", "tcp", 80);
      mdnsActivo = true;
      Serial.print("mDNS activo en: http://");
      Serial.print(MDNS_HOSTNAME);
      Serial.println(".local/code");
    } else {
      Serial.println("WARN: No se pudo iniciar mDNS.");
    }
  } else if (!tieneRed && mdnsActivo) {
    MDNS.end();
    mdnsActivo = false;
  }
}

// =====================================================
// PAGINA DE RESPALDO /code Y SERVIDOR WEB
// =====================================================

String renderizarPaginaCodigo(const String& mensaje = "", bool exito = false) {
  String alerta = "";
  if (mensaje.length() > 0) {
    String colorFondo = exito ? "#e6f4ea" : "#fce8e6";
    String colorTexto = exito ? "#137333" : "#c5221f";
    alerta = "<div style='padding:12px;margin-top:14px;border-radius:6px;background:" +
             colorFondo + ";color:" + colorTexto + ";font-weight:bold;text-align:center;'>" +
             mensaje + "</div>";
  }

  String html = R"rawliteral(
<!DOCTYPE html>
<html lang="es">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Apertura de Respaldo</title>
<style>
body { font-family: Arial, sans-serif; background: #f2f4f7; margin: 0; padding: 20px; }
.box { max-width: 400px; margin: 40px auto; background: #fff; padding: 24px; border-radius: 12px; box-shadow: 0 3px 12px #0002; }
h2 { margin-top: 0; text-align: center; }
label { display: block; margin-top: 14px; font-weight: bold; }
input { width: 100%; padding: 13px; margin-top: 8px; box-sizing: border-box; border: 1px solid #ccc; border-radius: 6px; font-size: 16px; }
button { width: 100%; padding: 14px; margin-top: 16px; background: #1769d2; color: #fff; border: 0; border-radius: 6px; font-size: 16px; cursor: pointer; }
.hint { font-size: 13px; color: #666; margin-top: 12px; text-align: center; }
</style>
</head>
<body>
<div class="box">
  <h2>Apertura de Respaldo</h2>
  <p>Ingresa un código autorizado de la base local para abrir la puerta.</p>
  <form method="POST" action="/code">
    <label for="codigo">Código de acceso</label>
    <input type="text" id="codigo" name="codigo" inputmode="numeric" pattern="[0-9]+" maxlength="15" required autofocus placeholder="Ej. 102938">
    <button type="submit">Validar y abrir</button>
  </form>
)rawliteral";

  html += alerta;
  html += R"rawliteral(
  <div class="hint">Acceso local (lock.local/code)</div>
</div>
</body>
</html>
)rawliteral";
  return html;
}

void iniciarServidorWeb() {
  static bool servidorIniciado = false;
  if (servidorIniciado) return;

  Serial.println("[WEB 1] Regitrando ruta /code GET");

  server.on("/code", HTTP_GET, []() {
    server.send(200, "text/html", renderizarPaginaCodigo());
  });

  Serial.println("[WEB 2] Registrando ruta /code POST");

  server.on("/code", HTTP_POST, []() {
    String rawCodigo = server.arg("codigo");
    rawCodigo.trim();

    bool soloDigitos = rawCodigo.length() > 0;
    for (unsigned int i = 0; i < rawCodigo.length(); i++) {
      if (!isDigit(rawCodigo.charAt(i))) {
        soloDigitos = false;
        break;
      }
    }

    if (!soloDigitos) {
      feedbackDenegado();
      server.send(400, "text/html", renderizarPaginaCodigo("Código inválido. Usa solo números.", false));
      return;
    }

    unsigned long codigoNum = strtoul(rawCodigo.c_str(), NULL, 10);
    if (codigoExisteEnBaseLocal(codigoNum)) {
      feedbackConcedido();
      server.send(200, "text/html", renderizarPaginaCodigo("Código válido. Abriendo puerta...", true));
    } else {
      feedbackDenegado();
      server.send(401, "text/html", renderizarPaginaCodigo("Código no encontrado o inactivo en base local.", false));
    }
  });

  Serial.println("[WEB 3] Registrando ruta principal");

  server.on("/", HTTP_GET, []() {
    if (!portalActivo) {
      server.send(404, "text/plain", "No encontrado. Usa /code");
      return;
    }

    String pagina = R"rawliteral(
<!DOCTYPE html>
<html lang="es">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Control de Acceso - WiFi</title>
<style>
body { font-family: Arial, sans-serif; background: #f2f4f7; margin: 0; padding: 20px; }
.contenedor { max-width: 420px; margin: 30px auto; background: white; padding: 25px; border-radius: 12px; box-shadow: 0 3px 12px #0002; }
h2 { text-align: center; }
label { display: block; margin-top: 18px; font-weight: bold; }
select, input { width: 100%; padding: 13px; margin-top: 8px; box-sizing: border-box; border: 1px solid #ccc; border-radius: 6px; font-size: 15px; }
button { width: 100%; padding: 14px; margin-top: 15px; background: #1769d2; color: white; border: 0; border-radius: 6px; font-size: 16px; cursor: pointer; }
.boton-secundario { background: #555; }
#estado { font-size: 14px; color: #555; margin-top: 12px; text-align: center; }
</style>
</head>
<body>
<div class="contenedor">
<h2>Control de Acceso</h2>
<p>Selecciona la red WiFi donde funcionara el equipo.</p>
<form method="POST" action="/save">
<label>Redes disponibles</label>
<select id="redes" required><option value="">Buscando redes...</option></select>
<input type="hidden" name="ssid" id="ssid">
<button type="button" class="boton-secundario" onclick="buscarRedes()">Actualizar redes</button>
<label>Contraseña WiFi</label>
<input type="password" name="pass" maxlength="63" placeholder="Introduce la contraseña">
<button type="submit">Guardar y conectar</button>
</form>
<div id="estado">Preparando escaneo WiFi...</div>
</div>
<script>
const selector = document.getElementById("redes");
const estado = document.getElementById("estado");
const campoSSID = document.getElementById("ssid");
let buscando = false;
async function buscarRedes() {
  if (buscando) return;
  buscando = true;
  selector.innerHTML = '<option value="">Buscando redes...</option>';
  estado.textContent = "Escaneando redes WiFi...";
  try {
    let terminado = false, intentos = 0;
    while (!terminado && intentos < 90) {
      intentos++;
      const respuesta = await fetch("/scan");
      if (!respuesta.ok) throw new Error("Error HTTP: " + respuesta.status);
      const datos = await respuesta.json();
      if (datos.status === "scanning") { await new Promise(r => setTimeout(r, 1000)); continue; }
      if (datos.status === "error") throw new Error("No se pudo iniciar el escaneo");
      selector.innerHTML = "";
      if (datos.length === 0) {
        selector.innerHTML = '<option value="">No se encontraron redes</option>';
        estado.textContent = "No se detectaron redes. Intenta nuevamente.";
      } else {
        datos.forEach(red => {
          const opcion = document.createElement("option");
          opcion.value = red.ssid;
          opcion.textContent = red.ssid + " (" + red.rssi + " dBm)" + (red.secure ? " 🔒" : " - Abierta");
          selector.appendChild(opcion);
        });
        estado.textContent = datos.length + " mejores redes encontradas.";
        campoSSID.value = selector.value;
      }
      terminado = true;
    }
  } catch (e) {
    estado.textContent = "Error al buscar redes. Intenta nuevamente.";
  } finally {
    buscando = false;
  }
}
selector.addEventListener("change", () => { campoSSID.value = selector.value; });
buscarRedes();
</script>
</body>
</html>
)rawliteral";
    server.send(200, "text/html", pagina);
  });

  server.on("/save", HTTP_POST, []() {
    if (!portalActivo) { server.send(404, "text/plain", "Portal inactivo"); return; }
    String nuevoSSID = server.arg("ssid");
    String nuevaPassword = server.arg("pass");
    nuevoSSID.trim();
    if (nuevoSSID.length() == 0 || nuevoSSID.length() > 32 || nuevaPassword.length() > 63) {
      server.send(400, "text/plain", "Datos WiFi no validos.");
      return;
    }
    preferencias.putString("ssid", nuevoSSID);
    preferencias.putString("pass", nuevaPassword);
    server.send(200, "text/html", "<h2>Configuracion guardada</h2><p>El equipo se reiniciara en unos segundos.</p>");
    reinicioPendiente = true;
    momentoReinicio = millis() + 1500;
  });

  server.on("/scan", HTTP_GET, []() {
    if (!portalActivo) { server.send(404, "text/plain", "Portal inactivo"); return; }
    int n = WiFi.scanComplete();
    if (n == -1) { server.send(200, "application/json", "{\"status\":\"scanning\"}"); return; }
    if (n == -2) {
      WiFi.scanDelete();
      server.send(WiFi.scanNetworks(true, false) ? 200 : 503, "application/json", "{\"status\":\"scanning\"}");
      return;
    }
    if (n < 0) { WiFi.scanDelete(); server.send(503, "application/json", "{\"status\":\"error\"}"); return; }

    const int MAX_REDES = 10;
    int mejoresIndices[MAX_REDES], mejoresRSSI[MAX_REDES], cantidad = 0;
    for (int i = 0; i < n; i++) {
      if (WiFi.SSID(i).length() == 0) continue;
      int rssi = WiFi.RSSI(i), pos = 0;
      while (pos < cantidad && rssi <= mejoresRSSI[pos]) pos++;
      if (pos >= MAX_REDES) continue;
      for (int j = min(cantidad, MAX_REDES - 1); j > pos; j--) {
        mejoresIndices[j] = mejoresIndices[j - 1];
        mejoresRSSI[j] = mejoresRSSI[j - 1];
      }
      mejoresIndices[pos] = i;
      mejoresRSSI[pos] = rssi;
      if (cantidad < MAX_REDES) cantidad++;
    }

    DynamicJsonDocument doc(2048);
    JsonArray redes = doc.to<JsonArray>();
    for (int i = 0; i < cantidad; i++) {
      JsonObject red = redes.createNestedObject();
      red["ssid"] = WiFi.SSID(mejoresIndices[i]);
      red["rssi"] = WiFi.RSSI(mejoresIndices[i]);
      red["secure"] = WiFi.encryptionType(mejoresIndices[i]) != WIFI_AUTH_OPEN;
    }
    String respuesta;
    serializeJson(doc, respuesta);
    server.send(200, "application/json", respuesta);
    WiFi.scanDelete();
  });


  Serial.println("[WEB 4] Registrando NotFound");
  server.onNotFound([]() {
    if (portalActivo) {
      server.sendHeader("Location", String("http://") + WiFi.softAPIP().toString(), true);
      server.send(302, "text/plain", "");
    } else {
      server.send(404, "text/plain", "Ruta no encontrada");
    }
  });

  Serial.println("[WEB 5] Ejecutando server.begin()");

  server.begin();

  Serial.println("[WEB 6] Servidor iniciado");

  servidorIniciado = true;
}

void gestionarPortal() {
  if (portalActivo) dnsServer.processNextRequest();
  server.handleClient();
}

// =====================================================
// PUERTA, FEEDBACK Y 4 SENSORES DE SALIDA
// =====================================================

void abrirPuerta() {
  Serial.println(">> [ABRIENDO PUERTA] Activando rele...");
  digitalWrite(PIN_RELE, RELE_ACTIVADO);
  puertaAbierta = true;
  momentoCierrePuerta = millis() + tiempoApertura;
  notificarAperturaCodigo();
}

void actualizarPuerta() {
  if (!puertaAbierta) return;
  if ((long)(millis() - momentoCierrePuerta) >= 0) {
    digitalWrite(PIN_RELE, RELE_DESACTIVADO);
    puertaAbierta = false;
    Serial.println(">> [CERRANDO PUERTA] Rele desactivado.");
  }
}

void feedbackConcedido() {
  digitalWrite(PIN_LED_LECTOR, LOW);
  digitalWrite(PIN_BEEP_LECTOR, LOW);
  feedbackActual = FEEDBACK_GRANTED;
  siguienteFeedback = millis() + 1000;
  aperturaQRPendiente = true;
  momentoAperturaQR = millis() + 1000;
}

// Reproduce el mismo sonido y señal luminosa de un QR valido,
// pero sin programar una segunda apertura: el sensor abre inmediatamente.
void feedbackAperturaSensor() {
  digitalWrite(PIN_LED_LECTOR, LOW);
  digitalWrite(PIN_BEEP_LECTOR, LOW);
  feedbackActual = FEEDBACK_GRANTED;
  siguienteFeedback = millis() + 1000;
}

void feedbackDenegado() {
  feedbackActual = FEEDBACK_DENIED;
  pasoFeedbackDenegado = 0;
  digitalWrite(PIN_LED_LECTOR, LOW);
  digitalWrite(PIN_BEEP_LECTOR, LOW);
  siguienteFeedback = millis() + 150;
}

void actualizarFeedback() {
  unsigned long ahora = millis();
  if (feedbackActual == FEEDBACK_GRANTED && ahora >= siguienteFeedback) {
    digitalWrite(PIN_LED_LECTOR, HIGH);
    digitalWrite(PIN_BEEP_LECTOR, HIGH);
    feedbackActual = FEEDBACK_NONE;
  }
  if (feedbackActual == FEEDBACK_DENIED && ahora >= siguienteFeedback) {
    pasoFeedbackDenegado++;
    if (pasoFeedbackDenegado >= 6) {
      digitalWrite(PIN_LED_LECTOR, HIGH);
      digitalWrite(PIN_BEEP_LECTOR, HIGH);
      feedbackActual = FEEDBACK_NONE;
    } else {
      bool activar = (pasoFeedbackDenegado % 2 == 0);
      digitalWrite(PIN_LED_LECTOR, activar ? LOW : HIGH);
      digitalWrite(PIN_BEEP_LECTOR, activar ? LOW : HIGH);
      siguienteFeedback = ahora + 150;
    }
  }
  if (aperturaQRPendiente && ahora >= momentoAperturaQR) {
    aperturaQRPendiente = false;
    abrirPuerta();
  }
}

// Las ISR unicamente registran que hubo un flanco de activacion.
// Toda la logica de apertura y Serial se ejecuta fuera de la interrupcion.
void IRAM_ATTR sensor0ISR() {
  portENTER_CRITICAL_ISR(&muxSensores);
  sensoresPendientes |= (1U << 0);
  portEXIT_CRITICAL_ISR(&muxSensores);
}

void IRAM_ATTR sensor1ISR() {
  portENTER_CRITICAL_ISR(&muxSensores);
  sensoresPendientes |= (1U << 1);
  portEXIT_CRITICAL_ISR(&muxSensores);
}

void IRAM_ATTR sensor2ISR() {
  portENTER_CRITICAL_ISR(&muxSensores);
  sensoresPendientes |= (1U << 2);
  portEXIT_CRITICAL_ISR(&muxSensores);
}

void IRAM_ATTR sensor3ISR() {
  portENTER_CRITICAL_ISR(&muxSensores);
  sensoresPendientes |= (1U << 3);
  portEXIT_CRITICAL_ISR(&muxSensores);
}

void revisarSensoresSalida() {
  uint8_t pendientes;

  portENTER_CRITICAL(&muxSensores);
  pendientes = sensoresPendientes;
  sensoresPendientes = 0;
  portEXIT_CRITICAL(&muxSensores);

  unsigned long ahora = millis();

  for (int i = 0; i < NUM_SENSORES; i++) {

    if (pendientes & (1U << i)) {

      // Verificar que la entrada realmente este activada
      if (digitalRead(pinesSensores[i]) != LOW) {
        continue;
      }

      // Antirrebote
      if (ahora - ultimoEventoSensor[i] >= debounceSensor) {

        ultimoEventoSensor[i] = ahora;

        Serial.printf(
          ">> BOTON DE SALIDA %d ACTIVADO (GPIO %d)\n",
          i + 1,
          pinesSensores[i]
        );

        feedbackAperturaSensor();
        abrirPuerta();
      }
    }
  }
}

// =====================================================
// VALIDACION LOCAL Y ONLINE
// =====================================================

bool codigoExisteEnBaseLocal(unsigned long codigo) {
  if (!fsDisponible || fsMutex == NULL) return false;
  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) != pdTRUE) return false;
  File f = LittleFS.open("/db.txt", "r");
  if (!f) { xSemaphoreGive(fsMutex); return false; }

  bool encontrado = false;
  String target = String(codigo);
  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line == target) { encontrado = true; break; }
  }
  f.close();
  xSemaphoreGive(fsMutex);
  return encontrado;
}

void validarAccesoLocal(unsigned long codigo) {
  if (codigoExisteEnBaseLocal(codigo)) {
    Serial.println(">> ACCESO CONCEDIDO (LOCAL) <<");
    feedbackConcedido();
  } else {
    Serial.println("!! ACCESO DENEGADO (LOCAL) !!");
    feedbackDenegado();
  }
}

void tareaValidacionOnline(void* parametro) {
  unsigned long codigo = (unsigned long)(uintptr_t)parametro;
  bool apiRespondio = false;
  bool concedidoOnline = false;

  String urlConsulta = String(apiUrl) + "codigos/" + String(codigo);
  HTTPClient http;
  http.setTimeout(2500);

  if (http.begin(urlConsulta)) {
    int httpCode = http.GET();
    if (httpCode == HTTP_CODE_OK) {
      String payload = http.getString();
      DynamicJsonDocument doc(256);
      if (!deserializeJson(doc, payload)) {
        apiRespondio = true;
        const char* estado = doc["estado"];
        if (estado != nullptr && strcmp(estado, "ACT") == 0) concedidoOnline = true;
      }
    } else if (httpCode == HTTP_CODE_NOT_FOUND) {
      apiRespondio = true;
      concedidoOnline = false;
    }
    http.end();
  }

  if (apiRespondio) {
    if (concedidoOnline) {
      ultimoCodigoValidado = codigo;
      debeMarcarCodigoUsado = true;
      Serial.println(">> ACCESO CONCEDIDO (API ONLINE) <<");
      feedbackConcedido();
    } else {
      Serial.println("!! ACCESO DENEGADO (API ONLINE) !!");
      feedbackDenegado();
    }
  } else {
    validarAccesoLocal(codigo);
  }

  validacionEnCurso = false;
  vTaskDelete(NULL);
}

void validarAcceso(unsigned long codigo) {
  // No descartar el mismo codigo por haber sido leido hace unos segundos.
  // Si ya hay una consulta online en curso, validar esta lectura contra
  // la base local en lugar de ignorarla silenciosamente.
  if (validacionEnCurso) {
    Serial.println("Validacion online ocupada; comprobando este codigo en base local.");
    validarAccesoLocal(codigo);
    return;
  }

  if (WiFi.status() != WL_CONNECTED || syncTaskRunning) {
    validarAccesoLocal(codigo);
    return;
  }

  validacionEnCurso = true;
  if (xTaskCreate(tareaValidacionOnline, "ValidarAPI", 6144, (void*)(uintptr_t)codigo, 2, NULL) != pdPASS) {
    validacionEnCurso = false;
    validarAccesoLocal(codigo);
  }
}

// =====================================================
// SINCRONIZACION Y WIEGAND
// =====================================================

void iniciarSincronizacion() {
  if (WiFi.status() != WL_CONNECTED || syncTaskRunning || validacionEnCurso) return;
  if (!fsDisponible || fsMutex == NULL) return;
  syncTaskRunning = true;
  sincronizacionExitosa = false;
  ultimoIntentoSync = millis();
  if (xTaskCreate(tareaSincronizacion, "SyncAPI", 8192, NULL, 1, NULL) != pdPASS) {
    syncTaskRunning = false;
  }
}

void tareaSincronizacion(void* parametro) {
  WiFiClientSecure clienteSeguro;
  clienteSeguro.setInsecure();
  HTTPClient http;
  http.setTimeout(15000);
  String urlSincronizacion = String(apiUrl) + "codigos";

  if (http.begin(clienteSeguro, urlSincronizacion)) {
    int httpCode = http.GET();
    if (httpCode == HTTP_CODE_OK) {
      String payload = http.getString();
      DynamicJsonDocument doc(8192);
      if (!deserializeJson(doc, payload)) {
        JsonArray arr = doc.as<JsonArray>();
        String nuevaBD = "";
        int cont = 0;
        for (JsonObject obj : arr) {
          if (obj["tipo"] == 1 && obj["estado"] == "ACT") {
            nuevaBD += obj["codigo"].as<String>() + "\n";
            cont++;
          }
        }
        if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {
          File temporal = LittleFS.open("/db.tmp", "w");
          bool ok = false;
          if (temporal) {
            size_t escritos = temporal.print(nuevaBD);
            temporal.close();
            ok = (escritos == nuevaBD.length());
          }
          if (ok) {
            if (LittleFS.exists("/db.bak")) LittleFS.remove("/db.bak");
            bool resOK = !LittleFS.exists("/db.txt") || LittleFS.rename("/db.txt", "/db.bak");
            if (resOK && LittleFS.rename("/db.tmp", "/db.txt")) {
              if (LittleFS.exists("/db.bak")) LittleFS.remove("/db.bak");
              sincronizacionExitosa = true;
              Serial.printf("Sincronizacion exitosa. %d usuarios guardados.\n", cont);
            } else if (LittleFS.exists("/db.bak")) {
              LittleFS.rename("/db.bak", "/db.txt");
            }
          }
          if (LittleFS.exists("/db.tmp")) LittleFS.remove("/db.tmp");
          xSemaphoreGive(fsMutex);
        }
      }
    }
    http.end();
  }
  syncTaskRunning = false;
  vTaskDelete(NULL);
}

void gestionarSincronizacion() {
  if (WiFi.status() != WL_CONNECTED || syncTaskRunning) return;
  unsigned long intervalo = (primeraSincronizacion || !sincronizacionExitosa) ? SYNC_RETRY_INTERVAL : SYNC_INTERVAL;
  if (primeraSincronizacion || (millis() - ultimoIntentoSync >= intervalo)) {
    primeraSincronizacion = false;
    iniciarSincronizacion();
  }
}

void onData0() { w.onData0(); }
void onData1() { w.onData1(); }

void procesarTeclaWiegand(uint8_t tecla) {
  ultimaTeclaMillis = millis();
  if (tecla == 10) { bufferTeclado = ""; return; }
  if (tecla == 11) {
    if (bufferTeclado.length() > 0) {
      unsigned long pinNumerico = strtoul(bufferTeclado.c_str(), NULL, 10);
      bufferTeclado = "";
      validarAcceso(pinNumerico);
    }
    return;
  }
  if (tecla <= 9 && bufferTeclado.length() < 12) bufferTeclado += String(tecla);
}

void actualizarTimeoutTeclado() {
  if (bufferTeclado.length() > 0 && (millis() - ultimaTeclaMillis >= TIMEOUT_TECLADO)) bufferTeclado = "";
}

void tareaMarcarCodigoUsado(void* parametro) {
  unsigned long codigo = (unsigned long)(uintptr_t)parametro;
  if (WiFi.status() == WL_CONNECTED && codigo > 0) {
    HTTPClient http;
    http.setTimeout(2500);
    if (http.begin(String(apiUrl) + "codigos/lector/" + String(codigo))) {
      int httpCode = http.GET();
      Serial.printf("Respuesta update codigo (%lu): HTTP %d\n", codigo, httpCode);
      http.end();
    }
  }
  vTaskDelete(NULL);
}

void notificarAperturaCodigo() {
  if (!debeMarcarCodigoUsado || ultimoCodigoValidado == 0) return;
  unsigned long codigoAEnviar = ultimoCodigoValidado;
  debeMarcarCodigoUsado = false;
  ultimoCodigoValidado = 0;
  if (WiFi.status() != WL_CONNECTED) return;
  xTaskCreate(tareaMarcarCodigoUsado, "UpdateCodigo", 4096, (void*)(uintptr_t)codigoAEnviar, 1, NULL);
}