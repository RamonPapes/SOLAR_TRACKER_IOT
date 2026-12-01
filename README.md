# Solar Tracker Server

Backend em **FastAPI** com banco **SQLite** (local) ou **PostgreSQL** (Render) e dashboard web em tempo real para um solar tracker de 2 eixos
(ESP32-S3 + 4 LDRs + 2 servos + INA219).
Baseado no projeto `Mqtt_Server_GPS_Location`, trocando MQTT por **HTTP** e Socket.IO por **WebSocket nativo**.

```
ESP32-S3 ──HTTP POST /api/readings──────▶ FastAPI ──▶ SQLite (local) / PostgreSQL (Render)
         ◀─GET /api/device/control (0,4 s)─┤
                                           └──WebSocket /ws──▶ Dashboard (navegador)
                                                                 │ sliders + senha
                                              POST /api/control ◀┘
```

> 📘 **Passo a passo para ligar o ESP32 ao servidor (local e Render): [TUTORIAL.md](TUTORIAL.md)**

## Estrutura

| Arquivo | Descrição |
|---|---|
| `TUTORIAL.md` | Tutorial de integração ESP32 ↔ servidor (local e Render) |
| `app.py` | API FastAPI, banco (SQLite ou PostgreSQL) e WebSocket |
| `templates/index.html` | Dashboard (Chart.js) |
| `esp32/solar_tracker/solar_tracker.ino` | Firmware completo: rastreamento + INA219 + envio HTTP |
| `simulator.py` | Simula o ESP32 enviando leituras fictícias (e obedece ao modo manual) |
| `.env.example` | Modelo do `.env` (senha do controle manual etc.) |
| `Dockerfile`, `render.yaml` | Deploy no Render |

## Executar o servidor localmente

```bash
python -m venv .venv && source .venv/bin/activate
pip install -r requirements.txt
cp .env.example .env          # e preencha CONTROL_PASSWORD (senha do controle manual)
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

Localmente podem ficar num arquivo `.env` na raiz (veja `.env.example`); ele não vai para o GitHub.
No Render, cadastre-as em *Environment* do serviço.

| Variável | Padrão | Descrição |
|---|---|---|
| `DATABASE_URL` | *(vazia)* | URL do PostgreSQL. Se definida, usa Postgres; se vazia, usa SQLite |
| `DATABASE` | `./db.sqlite` | Caminho do banco SQLite (só quando não há `DATABASE_URL`) |
| `API_KEY` | *(vazia)* | Se definida, o ESP32 precisa mandar o cabeçalho `X-API-Key` com esse valor (leituras e controle) |
| `CONTROL_PASSWORD` | *(vazia)* | Senha do controle manual dos servos no dashboard. Vazia = controle manual desativado |
| `PORT` | `8000` | Porta HTTP (o Render define sozinho) |

## Firmware do ESP32-S3

Arquivo: `esp32/solar_tracker/solar_tracker.ino` — une o código do rastreador e o teste do INA219.

1. Instale pelo Gerenciador de Bibliotecas: **Adafruit INA219** (traz junto a Adafruit BusIO). Os servos usam o
   LEDC do próprio core — a biblioteca ESP32Servo 3.2.1 trava no `attach()` do ESP32-S3 junto com a INA219.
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
- **Controle manual:** começa sempre no **automático**. Uma tarefa consulta `GET /api/device/control` a cada
  0,4 s (conexão HTTPS reaproveitada). No **manual**, os servos vão até a posição dos sliders do dashboard,
  1° a cada 10 ms (movimento suave); os LDRs continuam sendo lidos e enviados. Se ficar 30 s sem falar com o
  servidor no manual, volta sozinho para o automático.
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
| `GET` | `/api/control` | Modo atual (`auto`/`manual`), posição comandada e se o ESP32 está consultando |
| `POST` | `/api/control/login` | Confere a senha do controle (cabeçalho `X-Control-Password`) |
| `POST` | `/api/control` | Muda o modo/posição: `{"mode":"manual","servo_h":90,"servo_v":120}` ou `{"mode":"auto"}`. Exige `X-Control-Password` |
| `GET` | `/api/device/control` | Consultado pelo ESP32 (exige `X-API-Key` se configurada) |
| `GET` | `/health` | Verifica servidor e banco (usado pelo Render) |
| `WS` | `/ws` | Eventos `nova_leitura` (a cada POST) e `controle` (a cada mudança de modo/posição) |
| `GET` | `/` | Dashboard |

```bash
curl -X POST http://localhost:8000/api/readings \
  -H "Content-Type: application/json" \
  -d '{"ldr_bl":2010,"ldr_br":1985,"ldr_ur":2150,"ldr_ul":2120,"servo_h":92,"servo_v":90,"current":180.5,"voltage":5.42}'
```

## Controle manual dos servos

No dashboard, o cartão **Controle dos servos** mostra o modo atual para todo mundo. Para mudar:

1. Digite a senha (`CONTROL_PASSWORD`) e clique em **Liberar controle**. A senha fica guardada só naquela aba.
2. **Manual**: os sliders *Horizontal* (5–175°) e *Vertical* (30–150°) passam a mover os servos.
   Ao entrar no manual, os sliders começam na posição atual, então os servos não dão salto.
3. **Automático**: o tracker volta a seguir a luz a partir de onde está.

Detalhes:

- Todos os dashboards abertos veem a mudança na hora (WebSocket), mas só quem tem a senha consegue mudar.
- O modo fica **em memória** no servidor: se ele reiniciar (deploy, plano gratuito "dormindo"), volta para o
  automático.
- Senha errada leva 1 s para responder (dificulta tentativas). Sem `CONTROL_PASSWORD` no servidor, o controle
  manual fica desativado e o dashboard avisa.
- "ESP32 recebendo comandos" indica que o firmware consultou o servidor nos últimos 5 s.

```bash
# Exemplo pela linha de comando
curl -X POST http://localhost:8000/api/control -H "Content-Type: application/json" \
  -H "X-Control-Password: SUA_SENHA" -d '{"mode":"manual","servo_h":120,"servo_v":60}'
curl -X POST http://localhost:8000/api/control -H "Content-Type: application/json" \
  -H "X-Control-Password: SUA_SENHA" -d '{"mode":"auto"}'
```

## Banco de dados

O banco é escolhido pela variável `DATABASE_URL`:

- **Local (sem `DATABASE_URL`):** SQLite em `db.sqlite`. Bancos da versão anterior são migrados sem perder dados.
- **Render (com `DATABASE_URL`):** PostgreSQL. A tabela é criada automaticamente no primeiro start.
  Aceita URLs `postgres://` e `postgresql://` (formato do Render e do Neon).

Tabela `readings`:

```sql
id         -- INTEGER (SQLite) / BIGINT IDENTITY (Postgres)
timestamp  TEXT      -- ISO 8601 em UTC
ldr_bl, ldr_br, ldr_ur, ldr_ul, servo_h, servo_v   -- NOT NULL
current, voltage, power                            -- NULL se o INA219 falhou
```

Para testar o modo Postgres localmente:

```bash
docker run -d --name solar-pg -e POSTGRES_PASSWORD=senha -e POSTGRES_DB=solar -p 5432:5432 postgres:16-alpine
DATABASE_URL=postgres://postgres:senha@localhost:5432/solar uvicorn app:app --reload
```

## Deploy no Render

O disco do container no Render é **efêmero**: tudo que é gravado nele (inclusive um `db.sqlite`) some a cada
deploy, reinício ou quando o plano gratuito "dorme". Por isso, no Render os dados ficam num **PostgreSQL fora do
container**, indicado pela variável `DATABASE_URL`.

O `render.yaml` cria **o banco e o servidor juntos**, no mesmo painel do Render, e liga um ao outro sozinho
(o `DATABASE_URL` recebe a URL interna do banco).

### Passo a passo (Blueprint)

1. O código precisa estar no GitHub, com o `render.yaml` na raiz (já está).
2. No Render: *New → Blueprint* → selecione o repositório (ele lê o `render.yaml`).
3. O Render mostra o que vai criar — o banco `solar-tracker-db` e o serviço `solar-tracker-backend` — e pede
   duas variáveis:
   - `API_KEY`: uma senha qualquer (use a mesma no `API_KEY` do firmware);
   - `CONTROL_PASSWORD`: a senha do controle manual no dashboard.

   Se o Blueprint já tinha sido criado antes desta variável existir, adicione `CONTROL_PASSWORD` à mão em
   *serviço → Environment* (o `.env` local **não** vai para o Render).
4. Após o deploy, `https://<seu-app>.onrender.com/health` deve responder `{"status":"ok","database":"postgresql"}`.

No firmware use `SERVER_URL = "https://<seu-app>.onrender.com/api/readings"`.

### Limites do Render Postgres gratuito

| | Render Postgres Free (atual) | Alternativas permanentes |
|---|---|---|
| Duração | **expira 30 dias** após a criação; após mais 14 dias o Render **apaga** o banco | Render Postgres pago (`plan: basic-256mb`) ou Neon gratuito |
| Backup | não tem | — |
| Quantidade | 1 banco gratuito por conta | — |

Serve bem para testes e apresentações. Para guardar o histórico por mais tempo:

- **Render pago:** troque `plan: free` por `plan: basic-256mb` no bloco `databases` do `render.yaml`
  (ou faça o upgrade pelo painel antes de expirar — os dados são mantidos).
- **Neon (gratuito, não expira):** crie o projeto na região *AWS US East (N. Virginia)*, copie a connection
  string em *Connect*, remova o bloco `databases` do `render.yaml` e troque o `DATABASE_URL` por
  `sync: false` (o Render vai pedir a URL). O `app.py` aceita as duas URLs sem mudança.

### Observações

- O Render não tem região na América do Sul; o `render.yaml` usa **Virginia** (mais próxima do Brasil).
  O banco fica na mesma região e só aceita conexões da rede interna do Render (`ipAllowList: []`).
- No plano gratuito o serviço "dorme" após ~15 min sem acessos; o primeiro POST pode falhar por timeout enquanto
  ele acorda (até ~1 min). O firmware guarda a leitura na fila e tenta de novo, então nada se perde.
- Se a conexão com o banco cair, o servidor reconecta sozinho (`pool_pre_ping`).
