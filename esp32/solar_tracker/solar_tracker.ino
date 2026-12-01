/*
 * ==========================================================================
 *  Solar Tracker - ESP32-S3
 *  Rastreamento (4 LDRs + 2 servos) + medição do painel (INA219)
 *  + envio das leituras via HTTP POST para o servidor FastAPI.
 * ==========================================================================
 *
 *  Circuito de energia: Painel -> INA219 -> Solar Charger (CN3065) -> 18650
 *  INA219: VCC -> 3V3 | GND -> GND | SDA -> GPIO 3 | SCL -> GPIO 8
 *
 *  Bibliotecas (Gerenciador de Bibliotecas da Arduino IDE):
 *    - ESP32Servo
 *    - Adafruit INA219 (instala junto a Adafruit BusIO)
 *  WiFi, HTTPClient e WiFiClientSecure já vêm com o core "esp32" da Espressif.
 *
 *  Como funciona:
 *    - loop() (núcleo 1): a cada 10 ms lê os LDRs, move os servos e lê o INA219.
 *      A cada SEND_INTERVAL_MS calcula as médias da janela e coloca a leitura numa fila.
 *    - tarefaEnvio() (núcleo 0): tira leituras da fila e faz o POST.
 *      Como o HTTP roda em outra tarefa, uma rede lenta NÃO trava o rastreamento.
 *      Se o Wi-Fi/servidor cair, as leituras ficam guardadas na fila (até FILA_TAMANHO)
 *      e são enviadas depois com o horário correto (obtido via NTP).
 *    - tarefaControle() (núcleo 0): a cada CONTROL_POLL_MS pergunta ao servidor o modo dos servos.
 *      AUTOMÁTICO (padrão ao ligar): segue a luz pelos LDRs.
 *      MANUAL (ligado pelo dashboard, com senha): os servos vão até a posição dos sliders.
 *      Se ficar CONTROL_TIMEOUT_MS sem falar com o servidor, volta sozinho para o automático.
 *
 *  Comandos no monitor serial (115200):
 *    r -> zera o pico de potência
 * ==========================================================================
 */

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Wire.h>
#include <time.h>
#include <Adafruit_INA219.h>
#include <ESP32Servo.h>

// ==========================================================================
//  CONFIGURAÇÃO - ajuste aqui
// ==========================================================================
const char* WIFI_SSID = "SEU_WIFI";
const char* WIFI_PASS = "SUA_SENHA";

// Local:  "http://<IP_DO_PC>:8000/api/readings"   (descubra o IP com ipconfig / ip addr)
// Render: "https://<seu-app>.onrender.com/api/readings"
const char* SERVER_URL = "http://192.168.0.10:8000/api/readings";

// Igual à variável de ambiente API_KEY do servidor. Deixe "" se o servidor não usa chave.
const char* API_KEY = "";

const unsigned long SEND_INTERVAL_MS = 2000;  // de quanto em quanto tempo envia uma leitura
const int FILA_TAMANHO = 150;                 // 150 x 2 s = 5 min guardados sem rede

// Controle manual pelo dashboard. A URL de consulta é montada a partir do SERVER_URL
// (troca "/api/readings" por "/api/device/control"), então não há outra URL para configurar.
const unsigned long CONTROL_POLL_MS    = 400;    // de quanto em quanto tempo consulta o modo
const unsigned long CONTROL_TIMEOUT_MS = 30000;  // sem resposta por 30 s no manual -> volta ao automático

// ==========================================================================
//  Servos
// ==========================================================================
// ATENÇÃO: no ESP32-S3 os GPIO 19 e 20 são o USB nativo (D- / D+).
// Se você grava/usa o monitor serial pela porta "USB" (nativa), mova os servos
// para outros pinos (ex.: 15 e 16). Pela porta "COM"/"UART" funciona normalmente.
#define PIN_SERVO_HORI 19
#define PIN_SERVO_VERT 20

Servo horizontal;
int servohori = 0;
const int servohoriLimitHigh = 175;
const int servohoriLimitLow  = 5;

Servo vertical;
int servovert = 90;
const int servovertLimitHigh = 150;
const int servovertLimitLow  = 30;

// ==========================================================================
//  LDRs
// ==========================================================================
// No ESP32-S3 os GPIO 1 a 10 são do ADC1, que funciona com o Wi-Fi ligado.
// Os pinos 4-7 são seguros aqui (a restrição de flash nos GPIO 6-11 vale só
// para o ESP32 "clássico", não para o S3).
//
// Os nomes das variáveis vêm do código original (lt = "left top" etc.), mas a
// montagem física é invertida - os comentários indicam a posição REAL, e é ela
// que vai para o servidor.
const int ldrlt = 6;  // Bottom Left  (físico)
const int ldrrt = 5;  // Bottom Right (físico)
const int ldrld = 7;  // Top Left     (físico)
const int ldrrd = 4;  // Top Right    (físico)

// Parâmetros do rastreamento (mesmos do código original)
const unsigned long DTIME_MS = 10;
const int TOL = 150;  // se ficar lento ou tremendo, ajuste entre 200 e 500

// ==========================================================================
//  INA219
// ==========================================================================
const int PINO_SDA = 3;
const int PINO_SCL = 8;
const uint8_t ENDERECO_INA = 0x40;

Adafruit_INA219 ina219(ENDERECO_INA);
bool inaOk = false;
unsigned long ultimaTentativaIna = 0;
float picoPotencia_mW = 0;

// ==========================================================================
//  Leitura enviada ao servidor
// ==========================================================================
struct Leitura {
  uint16_t ldr_bl, ldr_br, ldr_ur, ldr_ul;
  int16_t servo_h, servo_v;
  bool temIna;
  float voltage_V, current_mA, power_mW;
  time_t epoch;  // 0 = relógio ainda não sincronizado (o servidor usa a hora de chegada)
};

QueueHandle_t fila;

// ==========================================================================
//  Modo dos servos (escrito pela tarefaControle no núcleo 0, lido pelo loop no núcleo 1)
// ==========================================================================
volatile bool modoManual = false;  // começa SEMPRE no automático
volatile int alvoHori = 90;        // posição pedida pelo dashboard (graus)
volatile int alvoVert = 90;
String urlControle;

// Acumuladores da janela atual (médias enviadas a cada SEND_INTERVAL_MS)
uint32_t somaBL = 0, somaBR = 0, somaUR = 0, somaUL = 0, nLdr = 0;
float somaPainel_V = 0, somaCorrente_mA = 0, somaPotencia_mW = 0;
uint32_t nIna = 0;

unsigned long ultimoPasso = 0;
unsigned long ultimoEnvio = 0;

// ==========================================================================
//  INA219
// ==========================================================================
void procurarDispositivosI2C() {
  Serial.println("Procurando dispositivos no barramento I2C...");
  int encontrados = 0;
  for (uint8_t endereco = 1; endereco < 127; endereco++) {
    Wire.beginTransmission(endereco);
    if (Wire.endTransmission() == 0) {
      Serial.printf("  Dispositivo encontrado em 0x%02X\n", endereco);
      encontrados++;
    }
  }
  if (encontrados == 0) {
    Serial.println("  Nada encontrado. Confira SDA (GPIO 3), SCL (GPIO 8), VCC no 3V3 e GND.");
  }
}

void iniciarIna() {
  ultimaTentativaIna = millis();
  inaOk = ina219.begin();
  if (inaOk) {
    // Painel entrega no máximo ~6 V e 210 mA: faixa 16 V / 400 mA dá mais precisão
    ina219.setCalibration_16V_400mA();
    Serial.println("INA219 pronto.");
  } else {
    Serial.println("INA219 não respondeu em 0x40. O rastreador continua; nova tentativa em 5 s.");
  }
}

void amostrarIna() {
  if (!inaOk) return;
  float barramento_V = ina219.getBusVoltage_V();     // tensão no VIN- (entrada do carregador)
  float shunt_mV     = ina219.getShuntVoltage_mV();
  somaPainel_V    += barramento_V + shunt_mV / 1000.0;  // tensão no VIN+ (saída do painel)
  somaCorrente_mA += ina219.getCurrent_mA();
  somaPotencia_mW += ina219.getPower_mW();
  nIna++;
}

const char* situacaoPainel(const Leitura& r) {
  if (!r.temIna)            return "INA219 sem resposta";
  if (r.current_mA < -2)    return "Corrente negativa: VIN+ e VIN- estao trocados";
  if (r.voltage_V < 0.5)    return "Sem tensao: painel desligado, no escuro ou GND nao comum";
  if (r.current_mA < 2)     return "Tensao sem corrente: bateria cheia, sem bateria ou pouca luz";
  return "Painel gerando e carregando";
}

// ==========================================================================
//  Modo manual: aproxima cada servo do alvo 1 grau por passo (a cada 10 ms),
//  para o movimento ser suave e sem picos de corrente.
// ==========================================================================
void passoManual() {
  int alvoH = constrain(alvoHori, servohoriLimitLow, servohoriLimitHigh);
  int alvoV = constrain(alvoVert, servovertLimitLow, servovertLimitHigh);

  if (servohori != alvoH) {
    servohori += (alvoH > servohori) ? 1 : -1;
    horizontal.write(servohori);
  }
  if (servovert != alvoV) {
    servovert += (alvoV > servovert) ? 1 : -1;
    vertical.write(servovert);
  }
}

// ==========================================================================
//  Rastreamento (lógica idêntica ao código original)
// ==========================================================================
void passoRastreador() {
  int lt = analogRead(ldrlt);
  int rt = analogRead(ldrrt);
  int ld = analogRead(ldrld);
  int rd = analogRead(ldrrd);

  // acumula para a média enviada ao servidor (posição física)
  somaBL += lt;
  somaBR += rt;
  somaUL += ld;
  somaUR += rd;
  nLdr++;

  // No manual os LDRs continuam sendo lidos e enviados, mas quem manda nos servos é o dashboard
  if (modoManual) {
    passoManual();
    return;
  }

  int avt = (lt + rt) / 2;
  int avd = (ld + rd) / 2;
  int avl = (lt + ld) / 2;
  int avr = (rt + rd) / 2;

  int dvert  = avt - avd;
  int dhoriz = avl - avr;

  if (abs(dvert) > TOL) {
    if (avt > avd) {
      servovert--;
      if (servovert < servovertLimitLow) servovert = servovertLimitLow;
    } else {
      servovert++;
      if (servovert > servovertLimitHigh) servovert = servovertLimitHigh;
    }
    vertical.write(servovert);
  }

  if (abs(dhoriz) > TOL) {
    if (avl > avr) {
      servohori--;
      if (servohori < servohoriLimitLow) servohori = servohoriLimitLow;
    } else {
      servohori++;
      if (servohori > servohoriLimitHigh) servohori = servohoriLimitHigh;
    }
    horizontal.write(servohori);
  }
}

// ==========================================================================
//  Fechamento da janela: monta a leitura e coloca na fila
// ==========================================================================
bool relogioSincronizado() {
  return time(nullptr) > 1700000000;  // > nov/2023 => NTP já respondeu
}

void enfileirar(const Leitura& r) {
  if (xQueueSend(fila, &r, 0) != pdTRUE) {
    Leitura descartada;
    xQueueReceive(fila, &descartada, 0);  // fila cheia: descarta a mais antiga
    xQueueSend(fila, &r, 0);
  }
}

void fecharJanela() {
  if (nLdr == 0) return;

  Leitura r;
  r.ldr_bl  = somaBL / nLdr;
  r.ldr_br  = somaBR / nLdr;
  r.ldr_ur  = somaUR / nLdr;
  r.ldr_ul  = somaUL / nLdr;
  r.servo_h = servohori;
  r.servo_v = servovert;
  r.temIna  = inaOk && nIna > 0;
  r.voltage_V  = r.temIna ? somaPainel_V / nIna : 0;
  r.current_mA = r.temIna ? somaCorrente_mA / nIna : 0;
  r.power_mW   = r.temIna ? somaPotencia_mW / nIna : 0;
  r.epoch = relogioSincronizado() ? time(nullptr) : 0;

  if (r.temIna && r.power_mW > picoPotencia_mW) picoPotencia_mW = r.power_mW;

  Serial.printf("LDR UL:%4u UR:%4u BL:%4u BR:%4u | Servo H:%3d V:%3d %s | "
                "Painel: %5.2f V | %6.1f mA | %6.1f mW | pico %6.1f mW | %s | fila %u\n",
                r.ldr_ul, r.ldr_ur, r.ldr_bl, r.ldr_br, r.servo_h, r.servo_v,
                modoManual ? "MANUAL" : "AUTO",
                r.voltage_V, r.current_mA, r.power_mW, picoPotencia_mW,
                situacaoPainel(r), (unsigned)uxQueueMessagesWaiting(fila));

  enfileirar(r);

  somaBL = somaBR = somaUR = somaUL = nLdr = 0;
  somaPainel_V = somaCorrente_mA = somaPotencia_mW = 0;
  nIna = 0;
}

// ==========================================================================
//  Envio HTTP (roda na tarefa do núcleo 0)
// ==========================================================================
int enviarLeitura(const Leitura& r) {
  char corpo[384];
  int n = snprintf(corpo, sizeof(corpo),
                   "{\"ldr_bl\":%u,\"ldr_br\":%u,\"ldr_ur\":%u,\"ldr_ul\":%u,"
                   "\"servo_h\":%d,\"servo_v\":%d",
                   r.ldr_bl, r.ldr_br, r.ldr_ur, r.ldr_ul, r.servo_h, r.servo_v);

  if (r.temIna) {
    n += snprintf(corpo + n, sizeof(corpo) - n,
                  ",\"voltage\":%.3f,\"current\":%.2f,\"power\":%.2f",
                  r.voltage_V, r.current_mA, r.power_mW);
  }
  if (r.epoch != 0) {
    struct tm t;
    gmtime_r(&r.epoch, &t);
    char ts[24];
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &t);
    n += snprintf(corpo + n, sizeof(corpo) - n, ",\"timestamp\":\"%s\"", ts);
  }
  snprintf(corpo + n, sizeof(corpo) - n, "}");

  static WiFiClient clienteHttp;
  static WiFiClientSecure clienteHttps;
  HTTPClient http;

  bool ok;
  if (strncmp(SERVER_URL, "https", 5) == 0) {
    clienteHttps.setInsecure();  // não valida o certificado (suficiente para o projeto)
    ok = http.begin(clienteHttps, SERVER_URL);
  } else {
    ok = http.begin(clienteHttp, SERVER_URL);
  }
  if (!ok) return -1;

  http.setTimeout(10000);
  http.addHeader("Content-Type", "application/json");
  if (API_KEY[0] != '\0') http.addHeader("X-API-Key", API_KEY);

  int codigo = http.POST((uint8_t*)corpo, strlen(corpo));
  if (codigo >= 400) {
    Serial.printf("[HTTP] %d: %s\n", codigo, http.getString().c_str());
  }
  http.end();
  return codigo;
}

void tarefaEnvio(void*) {
  Leitura r;
  bool pendente = false;
  unsigned long desconectadoDesde = 0;

  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      if (desconectadoDesde == 0) desconectadoDesde = millis();
      if (millis() - desconectadoDesde > 15000) {  // auto-reconnect não resolveu: força
        Serial.println("[WiFi] Reconectando...");
        WiFi.disconnect();
        WiFi.begin(WIFI_SSID, WIFI_PASS);
        desconectadoDesde = millis();
      }
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if (desconectadoDesde != 0) {
      Serial.printf("[WiFi] Conectado. IP: %s\n", WiFi.localIP().toString().c_str());
      desconectadoDesde = 0;
    }

    if (!pendente) {
      if (xQueueReceive(fila, &r, pdMS_TO_TICKS(1000)) != pdTRUE) continue;
      pendente = true;
    }

    int codigo = enviarLeitura(r);

    if (codigo >= 200 && codigo < 300) {
      pendente = false;
    } else if (codigo >= 400 && codigo < 500 && codigo != 408 && codigo != 429) {
      // erro do cliente (dado inválido, chave errada): reenviar não resolve
      Serial.printf("[HTTP] Leitura descartada (%d)\n", codigo);
      pendente = false;
    } else {
      // sem conexão com o servidor / erro 5xx: mantém a leitura e tenta de novo
      Serial.printf("[HTTP] Falha (%d: %s). Nova tentativa em 3 s\n",
                    codigo, HTTPClient::errorToString(codigo).c_str());
      vTaskDelay(pdMS_TO_TICKS(3000));
    }
  }
}

// ==========================================================================
//  Controle manual (roda na tarefa do núcleo 0)
// ==========================================================================
// Lê o número que vem depois de "chave": na resposta JSON. Retorna false se não achar (ou se for null).
bool lerInteiro(const String& corpo, const char* chave, int& valor) {
  int i = corpo.indexOf(chave);
  if (i < 0) return false;
  i = corpo.indexOf(':', i);
  if (i < 0) return false;
  i++;
  while (i < (int)corpo.length() && corpo[i] == ' ') i++;
  if (i >= (int)corpo.length() || !(isDigit(corpo[i]) || corpo[i] == '-')) return false;
  valor = corpo.substring(i).toInt();
  return true;
}

// Resposta do servidor: {"mode":"manual","servo_h":90,"servo_v":120}  ou  {"mode":"auto",...}
void aplicarControle(const String& corpo) {
  bool manual = corpo.indexOf("\"manual\"") >= 0;
  int h, v;
  if (manual && lerInteiro(corpo, "\"servo_h\"", h) && lerInteiro(corpo, "\"servo_v\"", v)) {
    alvoHori = h;
    alvoVert = v;
    if (!modoManual) {
      modoManual = true;  // só depois de definir o alvo
      Serial.printf("[Controle] Modo MANUAL (alvo H:%d V:%d)\n", h, v);
    }
  } else if (!manual && modoManual) {
    modoManual = false;
    Serial.println("[Controle] Modo AUTOMATICO");
  }
}

void tarefaControle(void*) {
  // Cliente e HTTPClient vivem a tarefa toda: com setReuse(true) a conexão fica aberta entre
  // as consultas (keep-alive), então cada consulta é rápida e não refaz o handshake HTTPS.
  static WiFiClient clienteHttp;
  static WiFiClientSecure clienteHttps;
  HTTPClient http;
  http.setReuse(true);
  const bool https = urlControle.startsWith("https");
  if (https) clienteHttps.setInsecure();

  unsigned long ultimoContato = millis();

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(CONTROL_POLL_MS));

    // Segurança: sem servidor por muito tempo no manual, o tracker volta a seguir a luz
    if (modoManual && millis() - ultimoContato > CONTROL_TIMEOUT_MS) {
      modoManual = false;
      Serial.println("[Controle] Sem contato com o servidor: voltando ao modo AUTOMATICO");
    }

    if (WiFi.status() != WL_CONNECTED) continue;

    bool ok = https ? http.begin(clienteHttps, urlControle) : http.begin(clienteHttp, urlControle);
    if (!ok) continue;
    http.setTimeout(5000);
    if (API_KEY[0] != '\0') http.addHeader("X-API-Key", API_KEY);

    int codigo = http.GET();
    if (codigo == 200) {
      aplicarControle(http.getString());
      ultimoContato = millis();
    } else if (codigo == 404) {
      // servidor antigo, sem a rota de controle: não insiste tão rápido
      vTaskDelay(pdMS_TO_TICKS(10000));
    }
    http.end();  // com reuse, mantém a conexão aberta para a próxima consulta
  }
}

// ==========================================================================
//  Serial
// ==========================================================================
void verificarSerial() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == 'r' || c == 'R') {
      picoPotencia_mW = 0;
      Serial.println(">> Pico zerado");
    }
  }
}

// ==========================================================================
//  Setup / Loop
// ==========================================================================
void setup() {
  Serial.begin(115200);
  unsigned long inicio = millis();
  while (!Serial && millis() - inicio < 3000) delay(10);  // espera o monitor serial abrir

  Serial.println();
  Serial.println("=== Rastreador Solar ESP32-S3 ===");

  // ---- Servos ----
  ESP32PWM::allocateTimer(0);
  ESP32PWM::allocateTimer(1);
  horizontal.setPeriodHertz(50);
  vertical.setPeriodHertz(50);
  horizontal.attach(PIN_SERVO_HORI, 500, 2400);
  vertical.attach(PIN_SERVO_VERT, 500, 2400);

  servohori = constrain(servohori, servohoriLimitLow, servohoriLimitHigh);
  servovert = constrain(servovert, servovertLimitLow, servovertLimitHigh);
  horizontal.write(servohori);
  vertical.write(servovert);

  // ---- LDRs ----
  analogReadResolution(12);  // 0..4095

  // ---- INA219 ----
  Wire.begin(PINO_SDA, PINO_SCL);
  procurarDispositivosI2C();
  iniciarIna();

  // ---- Wi-Fi (não bloqueia: o rastreador começa mesmo sem rede) ----
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.printf("Conectando ao Wi-Fi \"%s\" em segundo plano...\n", WIFI_SSID);

  // Relógio via NTP (UTC). Sincroniza sozinho assim que o Wi-Fi conectar.
  configTime(0, 0, "pool.ntp.org", "time.google.com");

  // ---- Fila + tarefa de envio no núcleo 0 ----
  fila = xQueueCreate(FILA_TAMANHO, sizeof(Leitura));
  xTaskCreatePinnedToCore(tarefaEnvio, "envio", 12288, nullptr, 1, nullptr, 0);

  // ---- Controle manual: mesma base do SERVER_URL ----
  urlControle = SERVER_URL;
  int fim = urlControle.indexOf("/api/readings");
  if (fim >= 0) urlControle.remove(fim);
  urlControle += "/api/device/control";
  xTaskCreatePinnedToCore(tarefaControle, "controle", 12288, nullptr, 1, nullptr, 0);

  Serial.printf("Enviando para %s a cada %lu ms.\n", SERVER_URL, SEND_INTERVAL_MS);
  Serial.printf("Modo AUTOMATICO. Controle manual consultado em %s\n", urlControle.c_str());
  Serial.println("Envie 'r' no monitor serial para zerar o pico de potência.");

  delay(2500);  // tempo para os servos chegarem à posição inicial
  ultimoPasso = ultimoEnvio = millis();
}

void loop() {
  unsigned long agora = millis();

  verificarSerial();

  if (agora - ultimoPasso >= DTIME_MS) {
    ultimoPasso = agora;
    passoRastreador();
    amostrarIna();
  }

  if (agora - ultimoEnvio >= SEND_INTERVAL_MS) {
    ultimoEnvio = agora;
    fecharJanela();
    if (!inaOk && agora - ultimaTentativaIna > 5000) iniciarIna();
  }

  delay(1);  // cede tempo ao watchdog / outras tarefas
}
