/*
 * ==========================================================================
 *  Solar Tracker - ESP32-S3
 *  Rastreamento (4 LDRs + 2 servos) + medição do painel (INA219)
 *  + envio das leituras via HTTP POST para o servidor FastAPI.
 * ==========================================================================
 *
 *  Circuito de energia: Painel -> INA219 -> Solar Charger (CN3065) -> 18650
 *  INA219: VCC -> 3V3 | GND -> GND | SDA/SCL -> PINO_SDA/PINO_SCL (veja abaixo)
 *
 *  Bibliotecas (Gerenciador de Bibliotecas da Arduino IDE):
 *    - Adafruit INA219 (instala junto a Adafruit BusIO)
 *  WiFi, HTTPClient, WiFiClientSecure e o PWM dos servos (LEDC) já vêm com o core "esp32".
 *
 *  Por que não usa a biblioteca ESP32Servo: na versão 3.2.1, no ESP32-S3, ela escolhe o
 *  periférico MCPWM e depois lê timerCount[-1] (fora do vetor). Dependendo de como o programa
 *  fica na memória - por exemplo, ao incluir a Adafruit_INA219 - o attach() trava para sempre.
 *  Aqui os servos são controlados direto pelo LEDC do core (classe ServoLEDC abaixo).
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
 *  Diagnóstico (Serial Monitor a 115200, qualquer uma das portas USB):
 *    No boot: motivo do último reset, chip/memória, configuração, conferência dos pinos,
 *    teste dos servos, leitura dos LDRs, redes Wi-Fi visíveis e barramento I2C.
 *    Depois: eventos do Wi-Fi (com o motivo das desconexões), teste de internet / portal
 *    cativo, resultado dos envios e do controle, e uma linha [Status] a cada STATUS_INTERVAL_MS.
 *
 *  Comandos no monitor serial (digite a letra e Enter):
 *    s -> status agora      t -> testa os servos     l -> lê os LDRs
 *    w -> procura redes      i -> procura I2C          r -> zera o pico de potência
 *    h -> ajuda
 * ==========================================================================
 */

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Wire.h>
#include <time.h>
#include <Adafruit_INA219.h>
#include <stdarg.h>
#include <esp_system.h>
#include <esp_efuse.h>
#include <esp_efuse_table.h>

// ==========================================================================
//  CONFIGURAÇÃO - ajuste aqui
// ==========================================================================
const char* WIFI_SSID = "";
const char* WIFI_PASS = "";

// Local:  "http://<IP_DO_PC>:8000/api/readings"   (descubra o IP com ipconfig / ip addr)
// Render: "https://<seu-app>.onrender.com/api/readings"
const char* SERVER_URL = "";

// Igual à variável de ambiente API_KEY do servidor. Deixe "" se o servidor não usa chave.
const char* API_KEY = "";

const unsigned long SEND_INTERVAL_MS = 2000;  // de quanto em quanto tempo envia uma leitura
const int FILA_TAMANHO = 150;                 // 150 x 2 s = 5 min guardados sem rede

// Controle manual pelo dashboard. A URL de consulta é montada a partir do SERVER_URL
// (troca "/api/readings" por "/api/device/control"), então não há outra URL para configurar.
const unsigned long CONTROL_POLL_MS    = 400;    // de quanto em quanto tempo consulta o modo
const unsigned long CONTROL_TIMEOUT_MS = 30000;  // sem resposta por 30 s no manual -> volta ao automático

// Diagnóstico
// HABILITAR_SERVOS = false: não liga os servos (nem o PWM). Serve para testar o resto do sistema
// (Wi-Fi, servidor, LDRs, INA219) e descobrir se o travamento/reinício vem dos servos.
const bool HABILITAR_SERVOS = true;
const bool TESTE_SERVOS_NO_BOOT = true;          // move cada servo 60° -> 120° -> 90° ao ligar
const unsigned long STATUS_INTERVAL_MS = 10000;  // linha [Status] a cada 10 s

// ==========================================================================
//  Servos
// ==========================================================================
// ATENÇÃO: no ESP32-S3 os GPIO 19 e 20 são o USB nativo (D- / D+).
// Se você grava/usa o monitor serial pela porta "USB" (nativa), mova os servos
// para outros pinos (ex.: 15 e 16). Pela porta "COM"/"UART" funciona normalmente.
#define PIN_SERVO_HORI 38
#define PIN_SERVO_VERT 39

// Servo pelo LEDC do core: 50 Hz, pulso de 500 us (0°) a 2400 us (180°), igual ao attach(pino, 500, 2400)
class ServoLEDC {
 public:
  bool attach(int pino, int minUs = 500, int maxUs = 2400) {
    pino_ = pino;
    minUs_ = minUs;
    maxUs_ = maxUs;
    ok_ = ledcAttach(pino, FREQ_HZ, BITS);
    return ok_;
  }
  void write(int graus) {
    if (!ok_) return;
    graus = constrain(graus, 0, 180);
    uint32_t us = map(graus, 0, 180, minUs_, maxUs_);
    ledcWrite(pino_, us * ((1UL << BITS) - 1) / PERIODO_US);
  }
  bool attached() const { return ok_; }

 private:
  static constexpr uint32_t FREQ_HZ = 50;
  static constexpr uint32_t PERIODO_US = 1000000UL / FREQ_HZ;  // 20 ms
  static constexpr uint8_t BITS = 14;                          // ~1,2 us por passo
  int pino_ = -1, minUs_ = 500, maxUs_ = 2400;
  bool ok_ = false;
};

ServoLEDC horizontal;
int servohori = 0;
const int servohoriLimitHigh = 175;
const int servohoriLimitLow  = 5;

ServoLEDC vertical;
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
const int ldrlt = 5;  // Bottom Left  (físico)
const int ldrrt = 6;  // Bottom Right (físico)
const int ldrrd = 7;  // Top Right    (físico)
const int ldrld = 4;  // Top Left     (físico)

// Parâmetros do rastreamento (mesmos do código original)
const unsigned long DTIME_MS = 10;
const int TOL = 150;  // se ficar lento ou tremendo, ajuste entre 200 e 500

// ==========================================================================
//  INA219
// ==========================================================================
const int PINO_SDA = 41;
const int PINO_SCL = 42;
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
//  Log: prefixa o tempo desde o boot, não embaralha linhas de tarefas diferentes
//  e, se "USB CDC On Boot" estiver ativado, escreve também na porta COM/UART.
// ==========================================================================
SemaphoreHandle_t mutexLog = nullptr;

void logf(const char* fmt, ...) {
  char msg[384];
  va_list args;
  va_start(args, fmt);
  vsnprintf(msg, sizeof(msg), fmt, args);
  va_end(args);

  char prefixo[16];
  snprintf(prefixo, sizeof(prefixo), "[%7.1fs] ", millis() / 1000.0);

  if (mutexLog) xSemaphoreTake(mutexLog, portMAX_DELAY);
  Serial.print(prefixo);
  Serial.print(msg);
  Serial.flush();  // garante que a linha saiu antes de seguir: se travar/reiniciar, a última linha é o último passo
#if ARDUINO_USB_CDC_ON_BOOT
  Serial0.print(prefixo);
  Serial0.print(msg);
  Serial0.flush();
#endif
  if (mutexLog) xSemaphoreGive(mutexLog);
}

// Contadores para o diagnóstico. Cada um é escrito por uma única tarefa e só lido no [Status]
// (leitura de 32 bits é atômica no ESP32), então não precisam de proteção extra.
uint32_t enviosOk = 0, enviosFalha = 0, controleOk = 0, controleFalha = 0;
int ultimoCodigoEnvio = 0, ultimoCodigoControle = 0;
unsigned long ultimaDuracaoEnvioMs = 0;
// Rede "pronta": depois de cada conexão, a tarefaEnvio faz a PRIMEIRA busca de DNS sozinha e só então
// libera a tarefaControle. Motivo: no core 3.3.12 a primeira hostByName() após conectar limpa o cache
// de DNS sem o lock do lwIP; se outra consulta estiver pendente nessa hora (de outra tarefa ou do NTP),
// o callback dela roda na tarefa errada e o ESP32 reinicia ("Required to lock TCPIP core functionality").
volatile bool redePronta = false;
int movimentosH = 0, movimentosV = 0;   // passos dados pelos servos desde o último [Status]
int ultimoDH = 0, ultimoDV = 0;                 // diferenças de luz usadas no rastreamento
unsigned long ultimoStatus = 0;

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
  logf("[I2C] Procurando dispositivos (SDA=GPIO %d, SCL=GPIO %d)...\n", PINO_SDA, PINO_SCL);
  int encontrados = 0;
  for (uint8_t endereco = 1; endereco < 127; endereco++) {
    Wire.beginTransmission(endereco);
    if (Wire.endTransmission() == 0) {
      logf("[I2C]   Dispositivo encontrado em 0x%02X%s\n", endereco, endereco == ENDERECO_INA ? " (INA219)" : "");
      encontrados++;
    }
  }
  if (encontrados == 0) {
    logf("[I2C]   Nada encontrado. Confira SDA (GPIO %d), SCL (GPIO %d), VCC no 3V3 e GND.\n", PINO_SDA, PINO_SCL);
  }
}

void iniciarIna() {
  ultimaTentativaIna = millis();
  inaOk = ina219.begin();
  if (inaOk) {
    // Painel entrega no máximo ~6 V e 210 mA: faixa 16 V / 400 mA dá mais precisão
    ina219.setCalibration_16V_400mA();
    logf("[INA219] Pronto.\n");
  } else {
    logf("[INA219] Não respondeu em 0x%02X. O rastreador continua; nova tentativa em 5 s.\n", ENDERECO_INA);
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
    movimentosH++;
  }
  if (servovert != alvoV) {
    servovert += (alvoV > servovert) ? 1 : -1;
    vertical.write(servovert);
    movimentosV++;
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
  ultimoDV = dvert;
  ultimoDH = dhoriz;

  if (abs(dvert) > TOL) {
    if (avt > avd) {
      servovert--;
      if (servovert < servovertLimitLow) servovert = servovertLimitLow;
    } else {
      servovert++;
      if (servovert > servovertLimitHigh) servovert = servovertLimitHigh;
    }
    vertical.write(servovert);
    movimentosV++;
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
    movimentosH++;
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

  logf("LDR UL:%4u UR:%4u BL:%4u BR:%4u | dH:%5d dV:%5d (TOL %d) | Servo H:%3d V:%3d %s | "
       "Painel: %5.2f V | %6.1f mA | %6.1f mW | pico %6.1f mW | %s | fila %u\n",
       r.ldr_ul, r.ldr_ur, r.ldr_bl, r.ldr_br, ultimoDH, ultimoDV, TOL, r.servo_h, r.servo_v,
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

  unsigned long t0 = millis();
  int codigo = http.POST((uint8_t*)corpo, strlen(corpo));
  ultimaDuracaoEnvioMs = millis() - t0;
  ultimoCodigoEnvio = codigo;
  if (codigo >= 400) {
    logf("[HTTP] Resposta %d em %lu ms: %s\n", codigo, ultimaDuracaoEnvioMs, http.getString().c_str());
  }
  http.end();
  return codigo;
}

// Explica os códigos de erro mais comuns
const char* dicaHttp(int codigo) {
  switch (codigo) {
    case -1:  return "sem conexao com o servidor: URL errada, rede sem internet ou portal cativo (rede pede login)";
    case -11: return "tempo esgotado: servidor lento ou Render acordando (ate ~1 min)";
    case 401: return "API_KEY do firmware diferente da do servidor";
    case 404: return "URL errada (confira o SERVER_URL)";
    case 422: return "dado recusado pelo servidor (veja o texto da resposta)";
    case 502: case 503: return "servidor reiniciando/fora do ar (Render em deploy ou acordando)";
    default:  return codigo < 0 ? "erro de rede/TLS" : "";
  }
}

// Testa DNS do servidor e acesso à internet (detecta rede com página de login / portal cativo)
void diagnosticarInternet() {
  String host = SERVER_URL;
  int i = host.indexOf("://");
  if (i >= 0) host.remove(0, i + 3);
  i = host.indexOf('/');
  if (i >= 0) host.remove(i);
  i = host.indexOf(':');
  if (i >= 0) host.remove(i);

  IPAddress ip;
  if (WiFi.hostByName(host.c_str(), ip)) {
    logf("[Rede] DNS ok: %s -> %s\n", host.c_str(), ip.toString().c_str());
  } else {
    logf("[Rede] DNS FALHOU para %s: rede sem internet/DNS ou nome errado no SERVER_URL\n", host.c_str());
  }

  WiFiClient cliente;
  HTTPClient http;
  http.setTimeout(5000);
  if (!http.begin(cliente, "http://connectivitycheck.gstatic.com/generate_204")) return;
  int codigo = http.GET();
  if (codigo == 204) {
    logf("[Rede] Internet ok (teste generate_204)\n");
  } else if (codigo > 0) {
    logf("[Rede] ATENCAO: teste de internet respondeu %d em vez de 204. A rede provavelmente exige login "
         "numa pagina (portal cativo) - o ESP32 nao consegue fazer esse login. Use o roteador do celular.\n", codigo);
  } else {
    logf("[Rede] Teste de internet falhou (%d: %s)\n", codigo, HTTPClient::errorToString(codigo).c_str());
  }
  http.end();
}

void tarefaEnvio(void*) {
  Leitura r;
  bool pendente = false;
  bool falhando = false;
  unsigned long desconectadoDesde = 0;

  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      if (desconectadoDesde == 0) desconectadoDesde = millis();
      if (millis() - desconectadoDesde > 15000) {  // auto-reconnect não resolveu: força
        logf("[WiFi] Sem conexão há 15 s, forçando reconexão a \"%s\"...\n", WIFI_SSID);
        WiFi.disconnect();
        WiFi.begin(WIFI_SSID, WIFI_PASS);
        desconectadoDesde = millis();
      }
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    desconectadoDesde = 0;

    if (!redePronta) {
      diagnosticarInternet();  // primeira busca de DNS após conectar, sem concorrência (veja redePronta)
      redePronta = true;
    }

    if (!pendente) {
      if (xQueueReceive(fila, &r, pdMS_TO_TICKS(1000)) != pdTRUE) continue;
      pendente = true;
    }

    int codigo = enviarLeitura(r);

    if (codigo >= 200 && codigo < 300) {
      pendente = false;
      enviosOk++;
      if (enviosOk == 1 || falhando) {
        logf("[HTTP] Envio OK (%d em %lu ms)%s\n", codigo, ultimaDuracaoEnvioMs,
             enviosOk == 1 ? " - primeira leitura chegou ao servidor" : " - voltou a funcionar");
      }
      falhando = false;
    } else if (codigo >= 400 && codigo < 500 && codigo != 408 && codigo != 429) {
      // erro do cliente (dado inválido, chave errada): reenviar não resolve
      enviosFalha++;
      falhando = true;
      logf("[HTTP] Leitura descartada (%d): %s\n", codigo, dicaHttp(codigo));
      pendente = false;
    } else {
      // sem conexão com o servidor / erro 5xx: mantém a leitura e tenta de novo
      enviosFalha++;
      falhando = true;
      logf("[HTTP] Falha (%d: %s) - %s. Nova tentativa em 3 s\n",
           codigo, HTTPClient::errorToString(codigo).c_str(), dicaHttp(codigo));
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
      logf("[Controle] Modo MANUAL (alvo H:%d V:%d)\n", h, v);
    }
  } else if (!manual && modoManual) {
    modoManual = false;
    logf("[Controle] Modo AUTOMATICO\n");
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
  unsigned long ultimoLogErro = 0;
  bool falhando = false;

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(CONTROL_POLL_MS));

    // Segurança: sem servidor por muito tempo no manual, o tracker volta a seguir a luz
    if (modoManual && millis() - ultimoContato > CONTROL_TIMEOUT_MS) {
      modoManual = false;
      logf("[Controle] Sem contato com o servidor: voltando ao modo AUTOMATICO\n");
    }

    if (WiFi.status() != WL_CONNECTED || !redePronta) continue;

    bool ok = https ? http.begin(clienteHttps, urlControle) : http.begin(clienteHttp, urlControle);
    if (!ok) continue;
    http.setTimeout(5000);
    if (API_KEY[0] != '\0') http.addHeader("X-API-Key", API_KEY);

    int codigo = http.GET();
    ultimoCodigoControle = codigo;
    if (codigo == 200) {
      String corpo = http.getString();
      controleOk++;
      if (controleOk == 1 || falhando) {
        logf("[Controle] Consulta OK (resposta: %s)%s\n", corpo.c_str(),
             controleOk == 1 ? " - recebendo comandos do dashboard" : " - voltou a funcionar");
      }
      falhando = false;
      aplicarControle(corpo);
      ultimoContato = millis();
    } else {
      controleFalha++;
      falhando = true;
      if (millis() - ultimoLogErro > 10000) {  // no máximo 1 log de erro a cada 10 s
        ultimoLogErro = millis();
        logf("[Controle] Falha na consulta (%d: %s) - %s\n", codigo,
             codigo < 0 ? HTTPClient::errorToString(codigo).c_str() : "HTTP", dicaHttp(codigo));
      }
      if (codigo == 404) {
        // servidor antigo, sem a rota de controle: não insiste tão rápido
        vTaskDelay(pdMS_TO_TICKS(10000));
      }
    }
    http.end();  // com reuse, mantém a conexão aberta para a próxima consulta
  }
}

// ==========================================================================
//  Diagnóstico
// ==========================================================================
const char* nomeReset(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "ligado na energia (normal)";
    case ESP_RST_EXT:       return "pino de reset externo";
    case ESP_RST_SW:        return "reinicio por software (normal apos gravar)";
    case ESP_RST_PANIC:     return "TRAVOU (panic/excecao) - veja o erro impresso antes do reboot";
    case ESP_RST_INT_WDT:   return "TRAVOU (watchdog de interrupcao)";
    case ESP_RST_TASK_WDT:  return "TRAVOU (watchdog de tarefa)";
    case ESP_RST_WDT:       return "TRAVOU (watchdog)";
    case ESP_RST_DEEPSLEEP: return "acordou do deep sleep";
    case ESP_RST_BROWNOUT:  return "QUEDA DE TENSAO (brownout) - alimentacao fraca";
    case ESP_RST_SDIO:      return "SDIO";
    case ESP_RST_USB:       return "USB";
    case ESP_RST_JTAG:      return "JTAG";
    default:                return "desconhecido";
  }
}

// PSRAM octal embutida no chip (ESP32-S3R8 / módulos "N...R8") ocupa os GPIO 33 a 37
bool temPsramOctal() {
  uint8_t cap = 0;
  esp_efuse_read_field_blob(ESP_EFUSE_PSRAM_CAP, &cap, esp_efuse_get_field_size(ESP_EFUSE_PSRAM_CAP));
  return cap == 1;  // 1 = 8 MB octal embutida
}

int problemasPinos = 0;

void conferirPino(const char* nome, int pino, bool precisaAdc) {
  const char* problema = nullptr;
  if (pino < 0 || pino > 48 || (pino >= 22 && pino <= 25)) problema = "GPIO inexistente no ESP32-S3";
  else if (pino >= 26 && pino <= 32)                       problema = "ligado a memoria flash - NAO USE";
  else if (pino >= 33 && pino <= 37 && temPsramOctal())    problema = "ligado a PSRAM octal deste chip - NAO USE";
  else if (pino == 19 || pino == 20)                       problema = "USB nativo (D-/D+): conflita com a porta USB";
  else if (pino == 43 || pino == 44)                       problema = "UART0 (TX/RX) usada pelo Serial Monitor";
  else if (pino == 0 || pino == 3 || pino == 45 || pino == 46) problema = "strapping pin: pode impedir o boot";
  else if (precisaAdc && !(pino >= 1 && pino <= 10))       problema = "nao e ADC1 (use GPIO 1 a 10 para leitura analogica com Wi-Fi)";

  if (problema) {
    problemasPinos++;
    logf("[Pinos]   !! %-15s GPIO %2d: %s\n", nome, pino, problema);
  } else {
    logf("[Pinos]   ok %-15s GPIO %2d\n", nome, pino);
  }
}

void conferirPinos() {
  logf("[Pinos] Conferindo pinos (PSRAM octal embutida: %s)\n", temPsramOctal() ? "sim, GPIO 33-37 indisponiveis" : "nao");
  problemasPinos = 0;
  conferirPino("Servo horiz.", PIN_SERVO_HORI, false);
  conferirPino("Servo vert.", PIN_SERVO_VERT, false);
  conferirPino("LDR bottom L", ldrlt, true);
  conferirPino("LDR bottom R", ldrrt, true);
  conferirPino("LDR top R", ldrrd, true);
  conferirPino("LDR top L", ldrld, true);
  conferirPino("I2C SDA", PINO_SDA, false);
  conferirPino("I2C SCL", PINO_SCL, false);

  int pinos[] = {PIN_SERVO_HORI, PIN_SERVO_VERT, ldrlt, ldrrt, ldrrd, ldrld, PINO_SDA, PINO_SCL};
  const int n = sizeof(pinos) / sizeof(pinos[0]);
  for (int a = 0; a < n; a++)
    for (int b = a + 1; b < n; b++)
      if (pinos[a] == pinos[b]) {
        problemasPinos++;
        logf("[Pinos]   !! GPIO %d esta sendo usado duas vezes\n", pinos[a]);
      }

  if (problemasPinos) logf("[Pinos] %d problema(s) encontrado(s) - corrija antes de continuar o diagnostico\n", problemasPinos);
}

void diagnosticoInicial() {
  esp_reset_reason_t motivo = esp_reset_reason();
  logf("[Boot] Firmware compilado em %s %s\n", __DATE__, __TIME__);
  logf("[Boot] Motivo do reset: %s\n", nomeReset(motivo));
  if (motivo == ESP_RST_BROWNOUT) {
    logf("[Boot] DICA: os servos puxam muita corrente. Alimente-os com fonte 5 V externa (GND comum com o ESP32),\n");
    logf("[Boot]       nao pelo 3V3 nem so pela USB do computador.\n");
  }
  logf("[Boot] Chip %s rev %d, %d nucleos, %lu MHz | flash %lu MB | PSRAM habilitada: %lu KB | heap livre %lu KB\n",
       ESP.getChipModel(), ESP.getChipRevision(), ESP.getChipCores(), (unsigned long)ESP.getCpuFreqMHz(),
       (unsigned long)(ESP.getFlashChipSize() / (1024 * 1024)), (unsigned long)(ESP.getPsramSize() / 1024),
       (unsigned long)(ESP.getFreeHeap() / 1024));
#if ARDUINO_USB_CDC_ON_BOOT
  logf("[Boot] USB CDC On Boot: ATIVADO (log sai nas duas portas USB)\n");
#else
  logf("[Boot] USB CDC On Boot: desativado (log sai pela porta COM/UART)\n");
#endif
  logf("[Config] Wi-Fi: \"%s\" (senha %s)\n", WIFI_SSID, WIFI_PASS[0] ? "definida" : "VAZIA - rede aberta");
  logf("[Config] Servidor: %s\n", SERVER_URL);
  logf("[Config] API_KEY: %s\n", API_KEY[0] ? "definida" : "vazia (servidor sem chave)");
  if (strstr(SERVER_URL, "/api/readings") == nullptr) {
    logf("[Config] ATENCAO: SERVER_URL deveria terminar em /api/readings\n");
  }
  conferirPinos();
}

void lerLdrs() {
  const int pinos[] = {ldrld, ldrrd, ldrlt, ldrrt};
  const char* nomes[] = {"Top Left", "Top Right", "Bottom Left", "Bottom Right"};
  for (int i = 0; i < 4; i++) {
    uint32_t soma = 0;
    int minimo = 4095, maximo = 0;
    for (int k = 0; k < 20; k++) {
      int v = analogRead(pinos[i]);
      soma += v;
      minimo = min(minimo, v);
      maximo = max(maximo, v);
      delay(2);
    }
    int media = soma / 20;
    const char* obs = "";
    if (media < 50)        obs = " <- quase 0: LDR desligado, pino errado ou sem alimentacao no divisor";
    else if (media > 4040) obs = " <- saturado: falta o resistor do divisor ou curto com 3V3";
    else if (maximo - minimo > 400) obs = " <- leitura instavel: mau contato?";
    logf("[LDR] %-12s GPIO %2d: media %4d (min %4d, max %4d)%s\n", nomes[i], pinos[i], media, minimo, maximo, obs);
  }
  logf("[LDR] Tampe um LDR de cada vez e confira se cai o valor da posicao certa (comando 'l').\n");
  logf("[LDR] No automatico os servos so se mexem quando a diferenca de luz passa de TOL = %d.\n", TOL);
}

void moverDevagar(ServoLEDC& servo, int& atual, int alvo) {
  while (atual != alvo) {
    atual += (alvo > atual) ? 1 : -1;
    servo.write(atual);
    delay(10);
  }
}

void testarServos() {
  if (!HABILITAR_SERVOS) {
    logf("[Servo] Servos desabilitados (HABILITAR_SERVOS = false)\n");
    return;
  }
  logf("[Servo] Teste: horizontal (GPIO %d) attached=%s | vertical (GPIO %d) attached=%s\n",
       PIN_SERVO_HORI, horizontal.attached() ? "sim" : "NAO", PIN_SERVO_VERT, vertical.attached() ? "sim" : "NAO");
  bool estavaManual = modoManual;
  modoManual = false;
  int posicoes[] = {60, 120, 90};
  for (int p : posicoes) {
    int alvo = constrain(p, servohoriLimitLow, servohoriLimitHigh);
    logf("[Servo]   Horizontal -> %d graus\n", alvo);
    moverDevagar(horizontal, servohori, alvo);
    delay(400);
  }
  for (int p : posicoes) {
    int alvo = constrain(p, servovertLimitLow, servovertLimitHigh);
    logf("[Servo]   Vertical   -> %d graus\n", alvo);
    moverDevagar(vertical, servovert, alvo);
    delay(400);
  }
  modoManual = estavaManual;
  logf("[Servo] Fim do teste. Se nao mexeu: confira alimentacao 5 V dos servos, GND comum com o ESP32,\n");
  logf("[Servo]   fio de sinal no GPIO certo e os avisos [Pinos] acima. Se o ESP32 reiniciar no teste, e falta de corrente.\n");
}

void procurarRedes() {
  logf("[WiFi] Procurando redes (o ESP32 so enxerga 2,4 GHz)...\n");
  int n = WiFi.scanNetworks();
  bool achou = false;
  for (int i = 0; i < n; i++) {
    bool alvo = WiFi.SSID(i) == WIFI_SSID;
    achou |= alvo;
    if (i < 15 || alvo) {
      logf("[WiFi]   %s %-32s %4d dBm  canal %2d  %s\n", alvo ? ">>" : "  ", WiFi.SSID(i).c_str(), WiFi.RSSI(i),
           WiFi.channel(i), WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "aberta" : "com senha");
    }
  }
  if (n <= 0) logf("[WiFi]   Nenhuma rede encontrada (%d)\n", n);
  if (!achou) {
    logf("[WiFi] ATENCAO: a rede \"%s\" NAO apareceu. Nome errado (maiusculas contam), rede so 5 GHz ou fora de alcance.\n", WIFI_SSID);
  }
  WiFi.scanDelete();
}

void aoEventoWiFi(WiFiEvent_t evento, WiFiEventInfo_t info) {
  switch (evento) {
    case ARDUINO_EVENT_WIFI_STA_CONNECTED:
      logf("[WiFi] Associado a \"%s\" (canal %d). Aguardando IP...\n", WIFI_SSID, info.wifi_sta_connected.channel);
      break;
    case ARDUINO_EVENT_WIFI_STA_GOT_IP:
      logf("[WiFi] Conectado. IP %s | gateway %s | DNS %s | sinal %d dBm\n",
           WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str(),
           WiFi.dnsIP().toString().c_str(), WiFi.RSSI());
      break;
    case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
      redePronta = false;
      uint8_t motivo = info.wifi_sta_disconnected.reason;
      logf("[WiFi] Desconectado/falhou: motivo %u (%s)\n", motivo, WiFi.disconnectReasonName((wifi_err_reason_t)motivo));
      break;
    }
    case ARDUINO_EVENT_WIFI_STA_LOST_IP:
      redePronta = false;
      logf("[WiFi] Perdeu o IP\n");
      break;
    default:
      break;
  }
}

void imprimirStatus() {
  int mh = movimentosH, mv = movimentosV;
  movimentosH = movimentosV = 0;
  char wifi[80];
  if (WiFi.status() == WL_CONNECTED) {
    snprintf(wifi, sizeof(wifi), "conectado %s %d dBm", WiFi.localIP().toString().c_str(), WiFi.RSSI());
  } else {
    snprintf(wifi, sizeof(wifi), "DESCONECTADO (status %d)", (int)WiFi.status());
  }
  logf("[Status] WiFi %s | envios ok %lu falha %lu (ultimo %d, %lu ms) | controle ok %lu falha %lu (ultimo %d) | "
       "modo %s | passos servo H %d V %d | INA %s | NTP %s | fila %u | heap %lu KB\n",
       wifi, (unsigned long)enviosOk, (unsigned long)enviosFalha, ultimoCodigoEnvio, ultimaDuracaoEnvioMs,
       (unsigned long)controleOk, (unsigned long)controleFalha, ultimoCodigoControle,
       modoManual ? "MANUAL" : "AUTO", mh, mv, inaOk ? "ok" : "sem resposta",
       relogioSincronizado() ? "ok" : "aguardando", (unsigned)uxQueueMessagesWaiting(fila),
       (unsigned long)(ESP.getFreeHeap() / 1024));
  if (!modoManual && mh == 0 && mv == 0) {
    logf("[Status] Servos parados no automatico: diferenca de luz dentro da tolerancia (dH %d, dV %d, TOL %d).\n",
         ultimoDH, ultimoDV, TOL);
  }
}

void ajuda() {
  logf("Comandos: s=status  t=testa servos  l=le LDRs  w=procura redes  i=procura I2C  r=zera pico  h=ajuda\n");
}

// ==========================================================================
//  Serial
// ==========================================================================
void tratarComando(char c) {
  switch (tolower(c)) {
    case 'r': picoPotencia_mW = 0; logf(">> Pico zerado\n"); break;
    case 's': imprimirStatus(); break;
    case 't': testarServos(); break;
    case 'l': lerLdrs(); break;
    case 'w': procurarRedes(); break;
    case 'i': procurarDispositivosI2C(); break;
    case 'h': case '?': ajuda(); break;
    default: break;
  }
}

void verificarSerial() {
  while (Serial.available()) tratarComando(Serial.read());
#if ARDUINO_USB_CDC_ON_BOOT
  while (Serial0.available()) tratarComando(Serial0.read());
#endif
}

// ==========================================================================
//  Setup / Loop
// ==========================================================================
void setup() {
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  Serial0.begin(115200);  // log também na porta COM/UART
#endif
  mutexLog = xSemaphoreCreateMutex();
  unsigned long inicio = millis();
  while (!Serial && millis() - inicio < 3000) delay(10);  // espera o monitor serial abrir

  logf("\n");
  logf("=== Rastreador Solar ESP32-S3 ===\n");
  diagnosticoInicial();

  // ---- Servos (um de cada vez, para o pico de corrente ser menor) ----
  servohori = constrain(servohori, servohoriLimitLow, servohoriLimitHigh);
  servovert = constrain(servovert, servovertLimitLow, servovertLimitHigh);
  if (HABILITAR_SERVOS) {
    logf("[Servo] Ligando servo HORIZONTAL (GPIO %d) e indo para %d graus...\n", PIN_SERVO_HORI, servohori);
    horizontal.attach(PIN_SERVO_HORI, 500, 2400);
    horizontal.write(servohori);
    logf("[Servo]   Horizontal: %s. Aguardando 1 s...\n", horizontal.attached() ? "PWM ativo" : "FALHOU ao configurar");
    delay(1000);
    logf("[Servo]   Horizontal ok (se a placa reiniciar logo apos ligar um servo, e falta de corrente)\n");

    logf("[Servo] Ligando servo VERTICAL (GPIO %d) e indo para %d graus...\n", PIN_SERVO_VERT, servovert);
    vertical.attach(PIN_SERVO_VERT, 500, 2400);
    vertical.write(servovert);
    logf("[Servo]   Vertical: %s. Aguardando 1 s...\n", vertical.attached() ? "PWM ativo" : "FALHOU ao configurar");
    delay(1000);
    logf("[Servo]   Vertical ok\n");

    if (TESTE_SERVOS_NO_BOOT) testarServos();
  } else {
    logf("[Servo] SERVOS DESABILITADOS (HABILITAR_SERVOS = false): pulando PWM e teste\n");
  }

  // ---- LDRs ----
  logf("[LDR] Lendo LDRs...\n");
  analogReadResolution(12);  // 0..4095
  lerLdrs();

  // ---- INA219 ----
  Wire.begin(PINO_SDA, PINO_SCL);
  procurarDispositivosI2C();
  iniciarIna();

  // ---- Wi-Fi (não bloqueia: o rastreador começa mesmo sem rede) ----
  logf("[WiFi] Iniciando Wi-Fi...\n");
  WiFi.onEvent(aoEventoWiFi);
  WiFi.mode(WIFI_STA);
  procurarRedes();
  WiFi.setAutoReconnect(true);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  logf("[WiFi] Conectando a \"%s\" em segundo plano...\n", WIFI_SSID);

  // Relógio via NTP (UTC). Sincroniza sozinho assim que o Wi-Fi conectar.
  // Servidores por IP (time.google.com e time.cloudflare.com, endereços anycast fixos): assim o NTP não
  // faz consulta de DNS, que podia coincidir com a limpeza do cache de DNS do core e reiniciar o ESP32.
  configTime(0, 0, "216.239.35.0", "162.159.200.1", "216.239.35.4");

  // ---- Fila + tarefa de envio no núcleo 0 ----
  fila = xQueueCreate(FILA_TAMANHO, sizeof(Leitura));
  xTaskCreatePinnedToCore(tarefaEnvio, "envio", 12288, nullptr, 1, nullptr, 0);

  // ---- Controle manual: mesma base do SERVER_URL ----
  urlControle = SERVER_URL;
  int fim = urlControle.indexOf("/api/readings");
  if (fim >= 0) urlControle.remove(fim);
  urlControle += "/api/device/control";
  xTaskCreatePinnedToCore(tarefaControle, "controle", 12288, nullptr, 1, nullptr, 0);

  logf("[HTTP] Enviando para %s a cada %lu ms.\n", SERVER_URL, SEND_INTERVAL_MS);
  logf("[Controle] Modo AUTOMATICO. Consultando %s a cada %lu ms\n", urlControle.c_str(), CONTROL_POLL_MS);
  ajuda();

  delay(500);
  logf("[Boot] Setup concluido. Iniciando o rastreamento.\n");
  ultimoPasso = ultimoEnvio = ultimoStatus = millis();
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

  if (agora - ultimoStatus >= STATUS_INTERVAL_MS) {
    ultimoStatus = agora;
    imprimirStatus();
  }

  delay(1);  // cede tempo ao watchdog / outras tarefas
}
