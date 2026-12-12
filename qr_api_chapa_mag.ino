
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Wiegand.h>
#include <LittleFS.h>
#include <Preferences.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>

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

void gestionarMDNS();
void iniciarServidorWeb();
bool codigoExisteEnBaseLocal(unsigned long codigo);

// Tiempo máximo inicial para conectar al router.
const unsigned long WIFI_TIMEOUT = 15000;

// Tiempos de reconexión y sincronización.
const unsigned long WIFI_RETRY_INTERVAL = 30000;
const unsigned long SYNC_INTERVAL = 3600000;
const unsigned long SYNC_RETRY_INTERVAL = 300000;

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

#define NUM_SENSORES 3

const int pinesSensores[NUM_SENSORES] = {
  33,
  32,
  23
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

const unsigned long tiempoApertura = 4000;
const unsigned long debounceSensor = 50;

int estadosEstables[NUM_SENSORES];
int ultimasLecturas[NUM_SENSORES];

unsigned long tiemposCambio[NUM_SENSORES];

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
void iniciarServidorPortal();
void gestionarPortal();

void abrirPuerta();
void actualizarPuerta();

void feedbackConcedido();
void feedbackDenegado();
void actualizarFeedback();

void revisarSensoresSalida();
void validarAcceso(unsigned long codigo);

void iniciarSincronizacion();
void tareaSincronizacion(void* parametro);

void gestionarSincronizacion();

void onData0();
void onData1();

// =====================================================
// SETUP
// =====================================================

void setup() {

/*
  Preferences preferencias;
  preferencias.begin("wifi-config", false);
  preferencias.clear();
  preferencias.end();
*/
  Serial.begin(115200);

  // ---------------------------------------------------
  // RELE
  // ---------------------------------------------------

  pinMode(PIN_RELE, OUTPUT);
  digitalWrite(PIN_RELE, RELE_DESACTIVADO);

  // ---------------------------------------------------
  // LED Y BUZZER
  // ---------------------------------------------------

  pinMode(PIN_LED_LECTOR, OUTPUT);
  pinMode(PIN_BEEP_LECTOR, OUTPUT);

  digitalWrite(PIN_LED_LECTOR, HIGH);
  digitalWrite(PIN_BEEP_LECTOR, HIGH);

  // ---------------------------------------------------
  // SENSORES
  // ---------------------------------------------------

  for (int i = 0; i < NUM_SENSORES; i++) {

    pinMode(pinesSensores[i], INPUT_PULLUP);

    int lecturaInicial = digitalRead(pinesSensores[i]);

    estadosEstables[i] = lecturaInicial;
    ultimasLecturas[i] = lecturaInicial;

    tiemposCambio[i] = millis();
  }

  // ---------------------------------------------------
  // LITTLEFS
  // ---------------------------------------------------

  fsMutex = xSemaphoreCreateMutex();

  if (LittleFS.begin(false)) {

    fsDisponible = true;

    Serial.println("LittleFS iniciado correctamente.");

  } else {

    fsDisponible = false;

    Serial.println("ERROR: No se pudo montar LittleFS.");
    Serial.println("No se formateara automaticamente para proteger la BD.");
  }

  // ---------------------------------------------------
  // LECTOR WIEGAND
  // ---------------------------------------------------

  w.setup(onData0, onData1, true, 50, 10000, 2, 1000);

  // ---------------------------------------------------
  // WIFI
  // ---------------------------------------------------

  iniciarServidorWeb();

  iniciarWiFi();

  Serial.println("================================");
  Serial.println(" SISTEMA DE ACCESO INICIADO");
  Serial.println(" 3 SENSORES DE SALIDA");
  Serial.println(" PORTAL WIFI DISPONIBLE");
  Serial.println("================================");
}

// =====================================================
// LOOP PRINCIPAL
// =====================================================

void loop() {

  // 1. Sensores de salida.
  revisarSensoresSalida();

  // 2. Lector QR y Teclado Wiegand.
  uint64_t data;
  int bits = w.getData(&data);

  if (bits > 0) {
    // CASO A: Pulsación de tecla (Wiegand 4-bit o 8-bit)
    if (bits == 4 || bits == 8) {
      uint8_t tecla = (uint8_t)(data & 0x0F);
      procesarTeclaWiegand(tecla);
    } 
    // CASO B: Lectura de tarjeta / código QR completo (26, 34 bits, etc.)
    else {
      bufferTeclado = ""; // Limpia cualquier PIN a medias si pasan un QR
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

  // Limpiar buffer de teclado si el usuario dejó de escribir
  actualizarTimeoutTeclado();

  // 3. Actualizar temporizador de puerta.
  actualizarPuerta();

  // 4. Actualizar feedback del lector.
  actualizarFeedback();

  // 5. Gestionar conexion WiFi.
  gestionarWiFi();

  // 6. Gestionar portal de configuracion.
  gestionarPortal();

  // 7. Gestionar sincronizacion.
  gestionarSincronizacion();

  // 8. Reinicio posterior al guardado de credenciales.
  if (reinicioPendiente &&
      millis() >= momentoReinicio) {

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

  WiFi.begin(
    wifiSSID.c_str(),
    wifiPassword.c_str()
  );

  inicioIntentoWiFi = millis();
}

// =====================================================
// GESTIONAR CONEXION WIFI
// =====================================================

void gestionarWiFi() {

  bool conectado = WiFi.status() == WL_CONNECTED;

  // Si ya esta conectado.
  if (conectado) {

    if (!wifiConectado) {

      wifiConectado = true;

      Serial.println("WiFi conectado.");

      Serial.print("IP: ");
      Serial.println(WiFi.localIP());

      primeraSincronizacion = true;
    }

    // Si el portal estaba activo y la conexion
    // se recupero, esperamos estabilidad.
    if (portalActivo) {

      if (inicioConexionEstable == 0) {
        inicioConexionEstable = millis();
      }

      if (millis() - inicioConexionEstable >=
          TIEMPO_ESTABILIDAD_WIFI) {

        Serial.println("Conexion recuperada.");
        cerrarPortal();
      }
    }

    return;
  }

  // Si perdimos una conexion anterior.
  if (wifiConectado) {

    wifiConectado = false;

    inicioConexionEstable = 0;

    Serial.println("Se perdio la conexion WiFi.");

    if (!portalActivo) {
      activarPortal();
    }

    return;
  }

  // Si todavia no se conecta al router.
  if (!portalActivo &&
      millis() - inicioIntentoWiFi >= WIFI_TIMEOUT) {

    Serial.println("Tiempo de conexion agotado.");

    activarPortal();

    return;
  }

  // Si el portal esta activo y tenemos credenciales,
  // intentar recuperar la conexion anterior.
  if (portalActivo && tieneCredenciales) {

    if (millis() - ultimoIntentoReconectar >=
        WIFI_RETRY_INTERVAL) {

      ultimoIntentoReconectar = millis();

      Serial.println("Reintentando conexion WiFi...");

      WiFi.reconnect();
    }
  }
}

// =====================================================
// ACTIVAR PORTAL WIFI
// =====================================================

void activarPortal() {

  if (portalActivo) return;

  Serial.println("Activando portal de configuracion...");

  inicioConexionEstable = 0;

  // AP + STA permite mantener el portal y escanear redes.
  WiFi.mode(WIFI_AP_STA);

  bool apIniciado = WiFi.softAP(
    AP_SSID,
    AP_PASSWORD
  );

  if (!apIniciado) {

    Serial.println("ERROR: No se pudo iniciar el AP.");

    return;
  }

  portalActivo = true;

  Serial.print("Red: ");
  Serial.println(AP_SSID);

  Serial.print("IP del portal: ");
  Serial.println(WiFi.softAPIP());

  // Antes tenías iniciarServidorPortal(); aquí:
  // ahora iniciamos el DNS cautivo y aseguramos el servidor web unificado.
  dnsServer.start(
    53,
    "*",
    WiFi.softAPIP()
  );
  iniciarServidorWeb();

  // Si ya habia credenciales, intentar recuperar
  // la red mientras el portal permanece disponible.
  if (tieneCredenciales) {

    WiFi.begin(
      wifiSSID.c_str(),
      wifiPassword.c_str()
    );
  }
}

// =====================================================
// CERRAR PORTAL WIFI
// =====================================================

void cerrarPortal() {

  if (!portalActivo) return;

  dnsServer.stop();
  

  WiFi.softAPdisconnect(true);

  WiFi.mode(WIFI_STA);

  portalActivo = false;

  inicioConexionEstable = 0;

  Serial.println("Portal de configuracion cerrado.");
}

// =====================================================
// SERVIDOR DEL PORTAL
// =====================================================

void iniciarServidorPortal() {

  dnsServer.start(
    53,
    "*",
    WiFi.softAPIP()
  );

  
server.on("/", HTTP_GET, []() {

  String pagina = R"rawliteral(
<!DOCTYPE html>
<html lang="es">

<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">

<title>Control de Acceso - WiFi</title>

<style>

body {
  font-family: Arial, sans-serif;
  background: #f2f4f7;
  margin: 0;
  padding: 20px;
}

.contenedor {
  max-width: 420px;
  margin: 30px auto;
  background: white;
  padding: 25px;
  border-radius: 12px;
  box-shadow: 0 3px 12px #0002;
}

h2 {
  text-align: center;
}

label {
  display: block;
  margin-top: 18px;
  font-weight: bold;
}

select, input {
  width: 100%;
  padding: 13px;
  margin-top: 8px;
  box-sizing: border-box;
  border: 1px solid #ccc;
  border-radius: 6px;
  font-size: 15px;
}

button {
  width: 100%;
  padding: 14px;
  margin-top: 15px;
  background: #1769d2;
  color: white;
  border: 0;
  border-radius: 6px;
  font-size: 16px;
  cursor: pointer;
}

.boton-secundario {
  background: #555;
}

#estado {
  font-size: 14px;
  color: #555;
  margin-top: 12px;
  text-align: center;
}

</style>
</head>

<body>

<div class="contenedor">

<h2>Control de Acceso</h2>

<p>
Selecciona la red WiFi donde funcionara el equipo.
</p>

<form method="POST" action="/save">

<label>Redes disponibles</label>

<select id="redes" required>
<option value="">Buscando redes...</option>
</select>

<input
  type="hidden"
  name="ssid"
  id="ssid"
>

<button
  type="button"
  class="boton-secundario"
  onclick="buscarRedes()"
>
Actualizar redes
</button>

<label>Contraseña WiFi</label>

<input
  type="password"
  name="pass"
  maxlength="63"
  placeholder="Introduce la contraseña"
>

<button type="submit">
Guardar y conectar
</button>

</form>

<div id="estado">
Preparando escaneo WiFi...
</div>

</div>

<script>

const selector = document.getElementById("redes");
const estado = document.getElementById("estado");
const campoSSID = document.getElementById("ssid");

let buscando = false;

async function buscarRedes() {

  if (buscando) return;

  buscando = true;

  selector.innerHTML =
    '<option value="">Buscando redes...</option>';

  estado.textContent = "Escaneando redes WiFi...";

  try {

    let terminado = false;

    while (!terminado) {

      const respuesta = await fetch("/scan");

      const datos = await respuesta.json();

      if (datos.status === "scanning") {

        await new Promise(resolve =>
          setTimeout(resolve, 1500)
        );

        continue;
      }

      selector.innerHTML = "";

      if (datos.length === 0) {

        selector.innerHTML =
          '<option value="">No se encontraron redes</option>';

        estado.textContent =
          "No se detectaron redes. Intenta nuevamente.";

      } else {

        datos.sort((a, b) => b.rssi - a.rssi);

        datos.forEach(red => {

          const opcion = document.createElement("option");

          opcion.value = red.ssid;

          opcion.textContent =
            red.ssid +
            " (" + red.rssi + " dBm)" +
            (red.secure ? " 🔒" : " - Abierta");

          selector.appendChild(opcion);

        });

        estado.textContent =
          datos.length + " redes encontradas.";

        campoSSID.value = selector.value;
      }

      terminado = true;
    }

  } catch (error) {

    estado.textContent =
      "Error al buscar redes. Intenta nuevamente.";

  }

  buscando = false;
}

selector.addEventListener("change", function() {

  campoSSID.value = selector.value;

});

buscarRedes();

</script>

</body>
</html>
)rawliteral";

  server.send(200, "text/html", pagina);
});


  // ---------------------------------------------------
  // GUARDAR NUEVAS CREDENCIALES
  // ---------------------------------------------------

  server.on("/save", HTTP_POST, []() {

    String nuevoSSID = server.arg("ssid");
    String nuevaPassword = server.arg("pass");

    nuevoSSID.trim();

    if (nuevoSSID.length() == 0 ||
        nuevoSSID.length() > 32 ||
        nuevaPassword.length() > 63) {

      server.send(
        400,
        "text/plain",
        "Datos WiFi no validos."
      );

      return;
    }

    preferencias.putString("ssid", nuevoSSID);
    preferencias.putString("pass", nuevaPassword);

    server.send(
      200,
      "text/html",
      "<h2>Configuracion guardada</h2>"
      "<p>El equipo se reiniciara en unos segundos.</p>"
    );

    Serial.println("Nuevas credenciales guardadas.");

    reinicioPendiente = true;
    momentoReinicio = millis() + 1500;
  });


// ---------------------------------------------------
// ESCANEAR REDES WIFI
// ---------------------------------------------------

server.on("/scan", HTTP_GET, []() {

  int n = WiFi.scanComplete();

  // Escaneo en proceso.
  if (n == -1) {

    server.send(
      200,
      "application/json",
      "{\"status\":\"scanning\"}"
    );

    return;
  }

  // Escaneo todavía no iniciado o fallido.
  if (n == -2) {

    WiFi.scanDelete();

    WiFi.scanNetworks(true, false);

    server.send(
      200,
      "application/json",
      "{\"status\":\"scanning\"}"
    );

    return;
  }

  // Preparar resultados.
  StaticJsonDocument<2048> doc;

  JsonArray redes = doc.to<JsonArray>();

  for (int i = 0; i < n; i++) {

    String nombre = WiFi.SSID(i);

    // Ignorar redes sin nombre.
    if (nombre.length() == 0) continue;

    JsonObject red = redes.createNestedObject();

    red["ssid"] = nombre;
    red["rssi"] = WiFi.RSSI(i);

    red["secure"] =
      WiFi.encryptionType(i) != WIFI_AUTH_OPEN;
  }

  String respuesta;

  serializeJson(doc, respuesta);

  server.send(
    200,
    "application/json",
    respuesta
  );

  WiFi.scanDelete();

  Serial.printf(
    "Escaneo WiFi terminado. Redes detectadas: %d\n",
    redes.size()
  );
});





  // ---------------------------------------------------
  // REDIRECCION CAPTIVE PORTAL
  // ---------------------------------------------------






  server.onNotFound([]() {

    server.sendHeader(
      "Location",
      String("http://") + WiFi.softAPIP().toString(),
      true
    );

    server.send(302, "text/plain", "");
  });

  server.begin();

  Serial.println("Servidor del portal iniciado.");
}

// =====================================================
// GESTIONAR PORTAL
// =====================================================

void gestionarPortal() {

  if (!portalActivo) return;

  dnsServer.processNextRequest();

  server.handleClient();
}

// =====================================================
// ABRIR PUERTA SIN BLOQUEAR LOOP
// =====================================================

void abrirPuerta() {

  Serial.println(">> [ABRIENDO PUERTA] Activando rele...");

  digitalWrite(PIN_RELE, RELE_ACTIVADO);

  puertaAbierta = true;

  momentoCierrePuerta = millis() + tiempoApertura;

  notificarAperturaCodigo();
}

// =====================================================
// ACTUALIZAR PUERTA
// =====================================================

void actualizarPuerta() {

  if (!puertaAbierta) return;

  if ((long)(millis() - momentoCierrePuerta) >= 0) {

    digitalWrite(PIN_RELE, RELE_DESACTIVADO);

    puertaAbierta = false;

    Serial.println(">> [CERRANDO PUERTA] Rele desactivado.");
  }
}

// =====================================================
// FEEDBACK ACCESO CONCEDIDO
// =====================================================

void feedbackConcedido() {

  digitalWrite(PIN_LED_LECTOR, LOW);
  digitalWrite(PIN_BEEP_LECTOR, LOW);

  feedbackActual = FEEDBACK_GRANTED;

  siguienteFeedback = millis() + 1000;

  // Conserva el segundo de confirmacion anterior
  // antes de abrir la puerta.
  aperturaQRPendiente = true;

  momentoAperturaQR = millis() + 1000;
}

// =====================================================
// FEEDBACK ACCESO DENEGADO
// =====================================================

void feedbackDenegado() {

  feedbackActual = FEEDBACK_DENIED;

  pasoFeedbackDenegado = 0;

  digitalWrite(PIN_LED_LECTOR, LOW);
  digitalWrite(PIN_BEEP_LECTOR, LOW);

  siguienteFeedback = millis() + 150;
}

// =====================================================
// ACTUALIZAR FEEDBACK
// =====================================================

void actualizarFeedback() {

  unsigned long ahora = millis();

  // Confirmacion de acceso.
  if (feedbackActual == FEEDBACK_GRANTED &&
      ahora >= siguienteFeedback) {

    digitalWrite(PIN_LED_LECTOR, HIGH);
    digitalWrite(PIN_BEEP_LECTOR, HIGH);

    feedbackActual = FEEDBACK_NONE;
  }

  // Rechazo: tres pulsos.
  if (feedbackActual == FEEDBACK_DENIED &&
      ahora >= siguienteFeedback) {

    pasoFeedbackDenegado++;

    if (pasoFeedbackDenegado >= 6) {

      digitalWrite(PIN_LED_LECTOR, HIGH);
      digitalWrite(PIN_BEEP_LECTOR, HIGH);

      feedbackActual = FEEDBACK_NONE;

    } else {

      bool activar = (pasoFeedbackDenegado % 2 == 0);

      digitalWrite(
        PIN_LED_LECTOR,
        activar ? LOW : HIGH
      );

      digitalWrite(
        PIN_BEEP_LECTOR,
        activar ? LOW : HIGH
      );

      siguienteFeedback = ahora + 150;
    }
  }

  // Abrir despues de la confirmacion QR.
  if (aperturaQRPendiente &&
      ahora >= momentoAperturaQR) {

    aperturaQRPendiente = false;

    abrirPuerta();
  }
}

// =====================================================
// REVISION DE LOS TRES SENSORES
// =====================================================

void revisarSensoresSalida() {

  for (int i = 0; i < NUM_SENSORES; i++) {

    int lectura = digitalRead(pinesSensores[i]);

    if (lectura != ultimasLecturas[i]) {

      tiemposCambio[i] = millis();

      ultimasLecturas[i] = lectura;
    }

    if (millis() - tiemposCambio[i] >= debounceSensor) {

      if (lectura != estadosEstables[i]) {

        estadosEstables[i] = lectura;

        if (estadosEstables[i] == LOW) {

          Serial.print(">> SENSOR DE SALIDA ");
          Serial.print(i + 1);
          Serial.println(" ACTIVADO");

          abrirPuerta();
        }
      }
    }
  }
}

// =====================================================
// VALIDACION LOCAL OFFLINE (RESPALDO)
// =====================================================

void validarAccesoLocal(unsigned long codigo) {
  Serial.println("--- VALIDANDO EN BASE LOCAL (OFFLINE) ---");

  if (codigoExisteEnBaseLocal(codigo)) {
    Serial.println(">> ACCESO CONCEDIDO (LOCAL) <<");
    feedbackConcedido();
  } else {
    Serial.println("!! ACCESO DENEGADO (LOCAL) !!");
    feedbackDenegado();
  }
}

// =====================================================
// TAREA DE VALIDACION ONLINE (API DIRECTA POR CODIGO)
// =====================================================

void tareaValidacionOnline(void* parametro) {
  unsigned long codigo = (unsigned long)(uintptr_t)parametro;
  bool apiRespondio = false;
  bool concedidoOnline = false;

  String urlConsulta = String(apiUrl) +"codigos"+ "/" + String(codigo);
  Serial.print("--- CONSULTANDO API: ");
  Serial.println(urlConsulta);

  HTTPClient http;
  http.setTimeout(2500); // 2.5 segundos máximo de espera

  if (http.begin(urlConsulta)) {
    int httpCode = http.GET();

    if (httpCode == HTTP_CODE_OK) {
      String payload = http.getString();
      StaticJsonDocument<256> doc;
      DeserializationError error = deserializeJson(doc, payload);

      if (!error) {
        apiRespondio = true;
        const char* estado = doc["estado"];

        if (estado != nullptr && strcmp(estado, "ACT") == 0) {
          concedidoOnline = true;
        }
      } else {
        Serial.println("Error parseando JSON, pasando a respaldo local...");
      }
    } 
    else if (httpCode == HTTP_CODE_NOT_FOUND) {
      // El servidor respondió que el código no existe (404)
      apiRespondio = true;
      concedidoOnline = false;
    } 
    else {
      // Error de conexión (< 0) o error del servidor (500, 502, 503...)
      Serial.printf("Fallo de red/servidor (HTTP %d), pasando a respaldo local...\n", httpCode);
    }

    http.end();
  } else {
    Serial.println("No se pudo iniciar HTTP, pasando a respaldo local...");
  }

  // Resolución final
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

// =====================================================
// PUNTO DE ENTRADA DE VALIDACION
// =====================================================

void validarAcceso(unsigned long codigo) {
  Serial.println("================================");
  Serial.print("VALIDANDO CODIGO: ");
  Serial.println(codigo);

  // Ignorar lecturas repetidas mientras se procesa la actual
  if (validacionEnCurso) {
    Serial.println("Validacion en curso, ignorando lectura...");
    return;
  }

  // Si no hay WiFi o se está sincronizando la BD masiva, usar base local directo
  if (WiFi.status() != WL_CONNECTED || syncTaskRunning) {
    Serial.println("Sin WiFi o sync activa -> Validando en modo Offline.");
    validarAccesoLocal(codigo);
    return;
  }

  validacionEnCurso = true;

  BaseType_t res = xTaskCreate(
    tareaValidacionOnline,
    "ValidarAPI",
    6144,
    (void*)(uintptr_t)codigo,
    2,
    NULL
  );

  if (res != pdPASS) {
    validacionEnCurso = false;
    validarAccesoLocal(codigo);
  }
}

// =====================================================
// INICIAR SINCRONIZACION
// =====================================================

void iniciarSincronizacion() {


  if (WiFi.status() != WL_CONNECTED) return;

  if (syncTaskRunning || validacionEnCurso) return;

  if (!fsDisponible || fsMutex == NULL) return;

  syncTaskRunning = true;

  sincronizacionExitosa = false;

  ultimoIntentoSync = millis();

  BaseType_t resultado = xTaskCreate(
    tareaSincronizacion,
    "SyncAPI",
    8192,
    NULL,
    1,
    NULL
  );

  if (resultado != pdPASS) {

    syncTaskRunning = false;

    Serial.println("ERROR: No se pudo crear tarea de sincronizacion.");
  }
}

// =====================================================
// TAREA DE SINCRONIZACION HTTP
// =====================================================

void tareaSincronizacion(void* parametro) {

  Serial.println("Iniciando sincronizacion con API...");

  HTTPClient http;

  http.setTimeout(8000);

  // Se conserva el metodo de conexion HTTPS
  // que utilizaba el sketch original.
  if (!http.begin(apiUrl)) {

    Serial.println("ERROR: No se pudo iniciar HTTP.");

    syncTaskRunning = false;

    vTaskDelete(NULL);

    return;
  }

  int httpCode = http.GET();

  if (httpCode == HTTP_CODE_OK) {

    String payload = http.getString();

    DynamicJsonDocument doc(8192);

    DeserializationError error = deserializeJson(doc, payload);

    if (!error) {

      JsonArray arr = doc.as<JsonArray>();

      String nuevaBD = "";

      int cont = 0;

      for (JsonObject obj : arr) {

        if (obj["tipo"] == 1 &&
            obj["estado"] == "ACT") {

          nuevaBD += obj["codigo"].as<String>();
          nuevaBD += "\n";

          cont++;
        }
      }

      // Guardar archivo temporal y reemplazar BD.
      if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(5000)) == pdTRUE) {

        File temporal = LittleFS.open("/db.tmp", "w");

        bool escrituraOK = false;

        if (temporal) {

          size_t escritos = temporal.print(nuevaBD);

          temporal.close();

          escrituraOK = escritos == nuevaBD.length();
        }

        if (escrituraOK) {

          if (LittleFS.exists("/db.bak")) {
            LittleFS.remove("/db.bak");
          }

          bool respaldoCreado = true;

          if (LittleFS.exists("/db.txt")) {

            respaldoCreado = LittleFS.rename(
              "/db.txt",
              "/db.bak"
            );
          }

          if (respaldoCreado) {

            bool reemplazoOK = LittleFS.rename(
              "/db.tmp",
              "/db.txt"
            );

            if (reemplazoOK) {

              if (LittleFS.exists("/db.bak")) {
                LittleFS.remove("/db.bak");
              }

              sincronizacionExitosa = true;

              Serial.printf(
                "Sincronizacion exitosa. %d usuarios guardados.\n",
                cont
              );

            } else {

              Serial.println("ERROR al reemplazar la BD.");

              if (LittleFS.exists("/db.bak")) {

                LittleFS.rename(
                  "/db.bak",
                  "/db.txt"
                );
              }
            }

          } else {

            Serial.println("ERROR al respaldar la BD.");
          }

        } else {

          Serial.println("ERROR al escribir archivo temporal.");
        }

        if (LittleFS.exists("/db.tmp")) {
          LittleFS.remove("/db.tmp");
        }

        xSemaphoreGive(fsMutex);

      } else {

        Serial.println("ERROR: No se pudo bloquear LittleFS.");
      }

    } else {

      Serial.print("Error JSON: ");
      Serial.println(error.c_str());
    }

  } else {

    Serial.printf("Error de API: %d\n", httpCode);
  }

  http.end();

  syncTaskRunning = false;

  vTaskDelete(NULL);
}

// =====================================================
// GESTIONAR SINCRONIZACION
// =====================================================

void gestionarSincronizacion() {

  if (WiFi.status() != WL_CONNECTED) return;

  if (syncTaskRunning) return;

  unsigned long intervalo;

  if (primeraSincronizacion || !sincronizacionExitosa) {

    intervalo = SYNC_RETRY_INTERVAL;

  } else {

    intervalo = SYNC_INTERVAL;
  }

  if (primeraSincronizacion ||
      millis() - ultimoIntentoSync >= intervalo) {

    primeraSincronizacion = false;

    iniciarSincronizacion();
  }
}

// =====================================================
// WIEGAND
// =====================================================

void onData0() {
  w.onData0();
}

void onData1() {
  w.onData1();
}

void procesarTeclaWiegand(uint8_t tecla) {
  ultimaTeclaMillis = millis();

  // Tecla '*' (0x0A / 10): Borrar buffer
  if (tecla == 10) {
    bufferTeclado = "";
    Serial.println("[TECLADO] Entrada borrada (*)");
    return;
  }

  // Tecla '#' (0x0B / 11): Confirmar y validar
  if (tecla == 11) {
    if (bufferTeclado.length() > 0) {
      Serial.print("[TECLADO] PIN ingresado: ");
      Serial.println(bufferTeclado);
      
      unsigned long pinNumerico = strtoul(bufferTeclado.c_str(), NULL, 10);
      bufferTeclado = "";
      validarAcceso(pinNumerico);
    }
    return;
  }

  // Dígitos 0 - 9
  if (tecla <= 9) {
    if (bufferTeclado.length() < 12) { // Límite de longitud del PIN
      bufferTeclado += String(tecla);
      Serial.print("[TECLADO] Buffer actual: ");
      Serial.println(bufferTeclado);
    }
  }
}

void actualizarTimeoutTeclado() {
  if (bufferTeclado.length() > 0 && (millis() - ultimaTeclaMillis >= TIMEOUT_TECLADO)) {
    bufferTeclado = "";
    Serial.println("[TECLADO] Tiempo agotado, buffer limpiado.");
  }
}

void tareaMarcarCodigoUsado(void* parametro) {
  unsigned long codigo = (unsigned long)(uintptr_t)parametro;

  if (WiFi.status() == WL_CONNECTED && codigo > 0) {
    String urlUpdate = String(apiUrl) + "codigos/lector/" + String(codigo);
    Serial.print("--- MARCAR CODIGO COMO USADO: ");
    Serial.println(urlUpdate);

    HTTPClient http;
    http.setTimeout(2500);

    if (http.begin(urlUpdate)) {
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

  xTaskCreate(
    tareaMarcarCodigoUsado,
    "UpdateCodigo",
    4096,
    (void*)(uintptr_t)codigoAEnviar,
    1,
    NULL
  );
}


bool codigoExisteEnBaseLocal(unsigned long codigo) {
  if (!fsDisponible || fsMutex == NULL) {
    Serial.println("ERROR: LittleFS no disponible para validar /code.");
    return false;
  }

  if (xSemaphoreTake(fsMutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
    Serial.println("ERROR: No se pudo bloquear LittleFS para /code.");
    return false;
  }

  File f = LittleFS.open("/db.txt", "r");
  if (!f) {
    xSemaphoreGive(fsMutex);
    Serial.println("ERROR: No existe /db.txt para validar /code.");
    return false;
  }

  bool encontrado = false;
  String target = String(codigo);

  while (f.available()) {
    String line = f.readStringUntil('\n');
    line.trim();
    if (line == target) {
      encontrado = true;
      break;
    }
  }

  f.close();
  xSemaphoreGive(fsMutex);
  return encontrado;
}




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

  if (mdnsActivo) {
    MDNS.update();
  }
}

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

  // Ruta /code disponible en modo normal (STA) y en portal (AP_STA)
  server.on("/code", HTTP_GET, []() {
    server.send(200, "text/html", renderizarPaginaCodigo());
  });

  server.on("/code", HTTP_POST, []() {
    String rawCodigo = server.arg("codigo");
    rawCodigo.trim();

    // Verificar que solo contenga dígitos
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
    Serial.print("[WEB /code] Validando código en base local: ");
    Serial.println(codigoNum);

    if (codigoExisteEnBaseLocal(codigoNum)) {
      Serial.println(">> [WEB /code] ACCESO CONCEDIDO <<");
      feedbackConcedido();
      server.send(200, "text/html", renderizarPaginaCodigo("Código válido. Abriendo puerta...", true));
    } else {
      Serial.println("!! [WEB /code] ACCESO DENEGADO !!");
      feedbackDenegado();
      server.send(401, "text/html", renderizarPaginaCodigo("Código no encontrado o inactivo en base local.", false));
    }
  });

  // Rutas del portal cautivo (solo se atienden si portalActivo == true)
  server.on("/", HTTP_GET, []() {
    if (!portalActivo) {
      server.send(404, "text/plain", "No encontrado. Usa /code");
      return;
    }

    // AQUÍ VA TU HTML ACTUAL DEL PORTAL WIFI
  });

  server.on("/save", HTTP_POST, []() {
    if (!portalActivo) {
      server.send(404, "text/plain", "Portal inactivo");
      return;
    }

    // AQUÍ VA TU LÓGICA ACTUAL DE /save
  });

  server.on("/scan", HTTP_GET, []() {
    if (!portalActivo) {
      server.send(404, "text/plain", "Portal inactivo");
      return;
    }

    // AQUÍ VA TU LÓGICA ACTUAL DE /scan
  });

  server.onNotFound([]() {
    if (portalActivo) {
      server.sendHeader(
        "Location",
        String("http://") + WiFi.softAPIP().toString(),
        true
      );
      server.send(302, "text/plain", "");
    } else {
      server.send(404, "text/plain", "Ruta no encontrada");
    }
  });

  server.begin();
  servidorIniciado = true;
  Serial.println("Servidor web iniciado (ruta /code disponible).");
}