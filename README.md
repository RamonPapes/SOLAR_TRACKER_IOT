# Solar Tracker Server

Backend em **FastAPI** com banco **SQLite** e dashboard web em tempo real para um solar tracker de 2 eixos
(ESP32-S3 + 4 LDRs + 2 servos + INA219).
Baseado no projeto `Mqtt_Server_GPS_Location`, trocando MQTT por **HTTP** e Socket.IO por **WebSocket nativo**.

```
ESP32-S3 ──HTTP POST /api/readings──▶ FastAPI ──▶ SQLite
                                        │
                                        └──WebSocket /ws──▶ Dashboard (navegador)
```

## Estrutura

| Arquivo | Descrição |
|---|---|
| `app.py` | API FastAPI, banco SQLite e WebSocket |
| `templates/index.html` | Dashboard (Chart.js) |
| `esp32/solar_tracker/solar_tracker.ino` | Firmware completo: rastreamento + INA219 + envio HTTP |
| `simulator.py` | Simula o ESP32 enviando leituras fictícias |
| `Dockerfile`, `render.yaml` | Deploy no Render |

## Executar o servidor localmente

```bash
python -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt
uvicorn app:app --host 0.0.0.0 --port 8000 --reload
```

- Dashboard: http://localhost:8000
- Documentação interativa (Swagger): http://localhost:8000/docs

`--host 0.0.0.0` é necessário para o ESP32 conseguir acessar o servidor pela rede.
No WSL2 o ESP32 não enxerga o IP interno do Linux: use o IP do Windows e libere/encaminhe a porta 8000
(`netsh interface portproxy add v4tov4 listenport=8000 connectport=8000 connectaddress=<IP_DO_WSL>`), ou rode o
servidor direto no Windows.

Para gerar dados de teste sem o hardware:

```bash
python simulator.py --url http://localhost:8000 --interval 1
```

### Variáveis de ambiente

| Variável | Padrão | Descrição |
|---|---|---|
| `DATABASE` | `./db.sqlite` | Caminho do banco SQLite |
| `API_KEY` | *(vazia)* | Se definida, o `POST /api/readings` exige o cabeçalho `X-API-Key` com esse valor |
| `PORT` | `8000` | Porta HTTP (o Render define sozinho) |

## Firmware do ESP32-S3

Arquivo: `esp32/solar_tracker/solar_tracker.ino` — une o código do rastreador e o teste do INA219.

1. Instale pelo Gerenciador de Bibliotecas: **ESP32Servo** e **Adafruit INA219** (traz junto a Adafruit BusIO).
2. Placa: **ESP32S3 Dev Module** (core "esp32" da Espressif).
3. Ajuste no topo do arquivo: `WIFI_SSID`, `WIFI_PASS`, `SERVER_URL` e, se usar, `API_KEY`.

Ligações (iguais aos códigos originais):

| Componente | Pino |
|---|---|
| Servo horizontal / vertical | GPIO 19 / GPIO 20 |
| LDR bottom left / bottom right | GPIO 6 / GPIO 5 |
| LDR top left / top right | GPIO 7 / GPIO 4 |
| INA219 SDA / SCL | GPIO 3 / GPIO 8 |

O que o firmware faz:

- **Rastreamento:** a mesma lógica do código original (tolerância 150, passo a cada 10 ms, limites
  horizontal 5–175° e vertical 30–150°).
- **INA219:** amostra a cada 10 ms (sem `delay`) e envia a média da janela; a tensão do painel é
  `barramento + shunt` (VIN+), como no código de teste. Se o INA219 não responder, o rastreador continua
  funcionando, as leituras vão sem tensão/corrente e o firmware tenta reconectar o sensor a cada 5 s.
- **Envio:** a cada 2 s coloca uma leitura (médias da janela) numa fila. Uma tarefa separada no núcleo 0
  faz o POST, então rede lenta ou servidor fora do ar **não travam os servos**. Sem conexão, até 150 leituras
  (5 min) ficam guardadas e são enviadas depois com o horário real (NTP, UTC).
- **Monitor serial (115200):** imprime LDRs, servos, tensão, corrente, potência, pico e a situação do painel.
  Envie `r` para zerar o pico.

⚠️ **GPIO 19/20 no ESP32-S3 são o USB nativo (D−/D+).** Se a placa for gravada/monitorada pela porta "USB"
(nativa), os servos nesses pinos derrubam a serial. Pela porta "COM"/"UART" funciona; se der problema,
mude `PIN_SERVO_HORI`/`PIN_SERVO_VERT` para outros pinos livres (ex.: 15 e 16).

## Payload

`POST /api/readings` com `Content-Type: application/json` (exatamente o que o firmware envia):

```json
{
  "ldr_bl": 2010, "ldr_br": 1985, "ldr_ur": 2150, "ldr_ul": 2120,
  "servo_h": 92, "servo_v": 90,
  "voltage": 5.421, "current": 180.53, "power": 975.31,
  "timestamp": "2026-11-29T21:00:00Z"
}
```

| Campo | Significado | Unidade / faixa | Obrigatório |
|---|---|---|---|
| `ldr_bl`, `ldr_br`, `ldr_ur`, `ldr_ul` | LDRs bottom left, bottom right, upper right, upper left | ADC 0–4095 | sim |
| `servo_h` | Servo horizontal | 0–180° | sim |
| `servo_v` | Servo vertical | 0–180° | sim |
| `voltage` | Tensão do painel (VIN+ do INA219) | V | não (omitido se o INA219 falhar) |
| `current` | Corrente do painel | mA | não (omitido se o INA219 falhar) |
| `power` | Potência medida pelo INA219 | mW | não (se omitida: V × mA) |
| `timestamp` | Horário da leitura, ISO 8601 | convertido para UTC | não (se omitido: hora de chegada) |

Payloads inválidos retornam **422** com o detalhe do campo; chave errada retorna **401**.

## Endpoints

| Método | Rota | Descrição |
|---|---|---|
| `POST` | `/api/readings` | Grava uma leitura (usado pelo ESP32) |
| `GET` | `/api/readings?limit=100&since=<ISO>` | Lista leituras (mais antiga → mais recente) |
| `GET` | `/api/readings/latest` | Última leitura |
| `GET` | `/api/stats` | Contagem, máximos e médias |
| `WS` | `/ws` | Evento `{"event": "nova_leitura", "data": {...}}` a cada POST |
| `GET` | `/` | Dashboard |

```bash
curl -X POST http://localhost:8000/api/readings \
  -H "Content-Type: application/json" \
  -d '{"ldr_bl":2010,"ldr_br":1985,"ldr_ur":2150,"ldr_ul":2120,"servo_h":92,"servo_v":90,"current":180.5,"voltage":5.42}'
```

## Banco de dados

Tabela `readings` (criada automaticamente; bancos da versão anterior são migrados sem perder dados):

```sql
id INTEGER PK, timestamp TEXT,               -- ISO 8601 em UTC
ldr_bl REAL, ldr_br REAL, ldr_ur REAL, ldr_ul REAL,
servo_h REAL, servo_v REAL,
current REAL NULL, voltage REAL NULL, power REAL NULL
```

## Deploy no Render

O `render.yaml` e o `Dockerfile` já estão prontos. Defina `API_KEY` nas variáveis de ambiente do serviço e
use a mesma chave no firmware. Use `https://` no `SERVER_URL` — o firmware detecta e usa `WiFiClientSecure`.

- No plano gratuito o serviço "dorme" após inatividade; o primeiro POST pode falhar por timeout enquanto ele
  acorda. O firmware guarda a leitura e tenta de novo, então nada se perde.
- O disco do plano gratuito é **efêmero**: o `db.sqlite` é apagado a cada deploy/reinício. Para manter o
  histórico, adicione um Persistent Disk e aponte `DATABASE` para ele (ex.: `DATABASE=/data/db.sqlite`).
