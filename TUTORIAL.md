# Tutorial: integrando o ESP32-S3 com o servidor do Solar Tracker

Este guia mostra, passo a passo, como fazer o ESP32-S3 do solar tracker enviar as leituras para o servidor e
vê-las no dashboard, em dois cenários:

- **Parte A — Servidor local:** o servidor roda no seu computador e o ESP32 está na mesma rede Wi-Fi.
  Ideal para desenvolver e testar.
- **Parte B — Servidor no Render:** o servidor fica na internet e o ESP32 envia de qualquer lugar que tenha Wi-Fi.
  Os dados ficam guardados num banco PostgreSQL e não se perdem.

Os dois cenários usam **o mesmo firmware**. Só mudam três linhas de configuração.

O dashboard também permite **controlar os servos manualmente** (com senha) e voltar para o modo automático —
veja a [seção 6](#6-controle-manual-dos-servos).

```
                          Wi-Fi
  ┌──────────────┐   HTTP POST a cada 2 s   ┌────────────────────┐       ┌─────────────────┐
  │   ESP32-S3   │ ───────────────────────▶ │ Servidor (FastAPI) │ ────▶ │      Banco      │
  │ LDRs, servos │   /api/readings (JSON)   │  local ou Render   │       │ SQLite/Postgres │
  │    INA219    │                          └─────────┬──────────┘       └─────────────────┘
  └──────────────┘                                    │ WebSocket (tempo real)
                                                      ▼
                                             Dashboard no navegador
```

---

## Sumário

1. [Antes de começar](#1-antes-de-começar)
2. [Preparar a Arduino IDE](#2-preparar-a-arduino-ide)
3. [Parte A — Servidor local](#parte-a--servidor-local)
4. [Parte B — Servidor no Render](#parte-b--servidor-no-render)
5. [Como saber se está funcionando](#5-como-saber-se-está-funcionando)
6. [Controle manual dos servos](#6-controle-manual-dos-servos)
7. [Solução de problemas](#7-solução-de-problemas)

---

## 1. Antes de começar

**Hardware** (já montado):

| Componente | Pino do ESP32-S3 |
|---|---|
| Servo horizontal | GPIO 19 |
| Servo vertical | GPIO 20 |
| LDR bottom left / bottom right | GPIO 6 / GPIO 5 |
| LDR top left / top right | GPIO 7 / GPIO 4 |
| INA219 SDA / SCL | GPIO 3 / GPIO 8 (VCC no 3V3, GND comum) |

**Software:**

- [Arduino IDE 2](https://www.arduino.cc/en/software)
- Python 3.10 ou mais novo (só para a Parte A)
- Uma conta no GitHub (só para a Parte B)

**Rede Wi-Fi — leia isto antes de tudo:**

- O ESP32-S3 **só conecta em redes de 2,4 GHz**. Redes só de 5 GHz não aparecem para ele.
- Redes corporativas/universitárias com login por usuário (ex.: *eduroam*) ou com página de login no navegador
  **não funcionam** com este firmware. Use uma rede doméstica comum ou o **roteador do celular**.
- Na Parte A, o ESP32 e o computador precisam estar **na mesma rede**. Algumas redes de visitantes bloqueiam a
  comunicação entre aparelhos ("isolamento de clientes"); se for o caso, use o roteador do celular para os dois.

---

## 2. Preparar a Arduino IDE

Faça isto uma vez só, vale para as duas partes.

### 2.1 Instalar o suporte ao ESP32

1. *File → Preferences* → em **Additional boards manager URLs** cole:
   ```
   https://espressif.github.io/arduino-esp32/package_esp32_index.json
   ```
2. *Tools → Board → Boards Manager* → procure **esp32** → instale **esp32 by Espressif Systems**.

### 2.2 Instalar as bibliotecas

*Tools → Manage Libraries* e instale:

- **Adafruit INA219** — quando perguntar, clique em *Install all* para levar junto a **Adafruit BusIO**

`WiFi`, `HTTPClient`, `WiFiClientSecure` e o PWM dos servos (LEDC) já vêm com o pacote do ESP32.

> O firmware **não usa a biblioteca ESP32Servo**: na versão 3.2.1, no ESP32-S3, ela trava dentro do
> `attach()` quando o sketch também usa a Adafruit_INA219 (lê memória fora de um vetor). Os servos são
> controlados direto pelo LEDC do core. Se ela estiver instalada, não tem problema — só não é usada.

### 2.3 Abrir o firmware e escolher a placa

1. Abra `esp32/solar_tracker/solar_tracker.ino`.
   (A pasta e o arquivo têm o mesmo nome de propósito — a Arduino IDE exige isso.)
2. *Tools → Board → esp32 →* **ESP32S3 Dev Module**.
3. *Tools → Port →* a porta do ESP32 (no Windows, `COMx`; no Linux, `/dev/ttyUSB0` ou `/dev/ttyACM0`).

> ⚠️ **Qual porta USB usar.** Muitas placas ESP32-S3 têm dois conectores: **"COM"/"UART"** e **"USB"**.
> Os servos estão nos GPIO 19/20, que são justamente o USB nativo do S3. Por isso, **grave e use o monitor
> serial pelo conector "COM"/"UART"**, com *Tools → USB CDC On Boot →* **Disabled**.
> Se a sua placa só tiver o conector "USB" nativo, mude os servos para outros pinos (ex.: 15 e 16) em
> `PIN_SERVO_HORI` / `PIN_SERVO_VERT` e use *USB CDC On Boot → Enabled*.

### 2.4 As linhas que você vai configurar

No topo do `solar_tracker.ino`:

```cpp
const char* WIFI_SSID = "SEU_WIFI";
const char* WIFI_PASS = "SUA_SENHA";
const char* SERVER_URL = "http://192.168.0.10:8000/api/readings";
const char* API_KEY = "";
```

O valor de cada uma depende de onde o servidor está — veja a Parte A ou a Parte B.

---

## Parte A — Servidor local

### A.1 Subir o servidor

No terminal, na raiz do repositório (a pasta que tem o `app.py`):

```bash
python -m venv .venv
source .venv/bin/activate          # Windows (PowerShell): .venv\Scripts\Activate.ps1
pip install -r requirements.txt
cp .env.example .env               # Windows: copy .env.example .env
uvicorn app:app --host 0.0.0.0 --port 8000 --reload
```

Abra o arquivo `.env` e defina a senha do controle manual dos servos, por exemplo
`CONTROL_PASSWORD=minha-senha`. (Sem ela, o dashboard funciona, mas o controle manual fica desativado.)
O `.env` fica só no seu computador: ele não vai para o GitHub nem para o Render.

> O `--host 0.0.0.0` é **obrigatório**. Sem ele o servidor só aceita conexões do próprio computador e o ESP32
> não consegue enviar nada.

Abra http://localhost:8000 no navegador: o dashboard deve aparecer (ainda sem dados).

### A.2 Descobrir o IP do computador

O ESP32 precisa do IP do seu computador **na rede Wi-Fi**. Escolha o seu caso:

#### Caso 1 — Servidor rodando direto no Windows, Linux ou macOS

| Sistema | Comando | Onde olhar |
|---|---|---|
| Windows | `ipconfig` | "Endereço IPv4" do adaptador **Wi-Fi** |
| Linux | `hostname -I` | o primeiro endereço (ex.: `192.168.0.15`) |
| macOS | `ipconfig getifaddr en0` | o endereço mostrado |

No Windows, na primeira execução o firewall pode perguntar se o Python pode aceitar conexões: marque
**Redes privadas** e permita.

#### Caso 2 — Servidor rodando no WSL2 (Windows + Linux)

O WSL2 fica numa rede interna do Windows que o ESP32 não enxerga. É preciso "encaminhar" a porta 8000 do
Windows para o WSL:

1. No WSL, descubra o IP interno dele:
   ```bash
   hostname -I        # ex.: 172.28.112.5
   ```
2. No **PowerShell como Administrador**, crie o encaminhamento e libere o firewall
   (troque `172.28.112.5` pelo IP do passo 1):
   ```powershell
   netsh interface portproxy add v4tov4 listenaddress=0.0.0.0 listenport=8000 connectaddress=172.28.112.5 connectport=8000
   New-NetFirewallRule -DisplayName "Solar Tracker 8000" -Direction Inbound -Protocol TCP -LocalPort 8000 -Action Allow
   ```
3. Ainda no PowerShell, rode `ipconfig` e anote o **IPv4 do adaptador Wi-Fi do Windows**
   (ex.: `192.168.0.15`). **Esse é o IP que vai no ESP32**, não o do WSL.

> O IP do WSL muda quando o Windows reinicia. Se parar de funcionar depois de reiniciar, remova e recrie o
> encaminhamento:
> ```powershell
> netsh interface portproxy delete v4tov4 listenaddress=0.0.0.0 listenport=8000
> netsh interface portproxy add v4tov4 listenaddress=0.0.0.0 listenport=8000 connectaddress=<NOVO_IP_WSL> connectport=8000
> ```

### A.3 Testar o acesso pela rede (antes de mexer no ESP32)

Com o celular **conectado ao mesmo Wi-Fi**, abra no navegador dele:

```
http://192.168.0.15:8000          ← troque pelo IP do passo A.2
```

Se o dashboard abrir no celular, o ESP32 também vai conseguir chegar ao servidor. Se não abrir, resolva isso
antes de continuar (veja [Solução de problemas](#7-solução-de-problemas)) — o problema é de rede, não do firmware.

Opcional: teste o envio de uma leitura falsa a partir do computador:

```bash
curl -X POST http://192.168.0.15:8000/api/readings \
  -H "Content-Type: application/json" \
  -d '{"ldr_bl":2010,"ldr_br":1985,"ldr_ur":2150,"ldr_ul":2120,"servo_h":92,"servo_v":90,"voltage":5.4,"current":180}'
```

A leitura deve aparecer no dashboard na hora.

### A.4 Configurar e gravar o ESP32

```cpp
const char* WIFI_SSID = "NomeDaSuaRede";
const char* WIFI_PASS = "SenhaDaRede";
const char* SERVER_URL = "http://192.168.0.15:8000/api/readings";   // http, IP do passo A.2, porta 8000
const char* API_KEY = "";                                            // vazio: o servidor local não usa chave
```

Clique em **Upload**, abra o *Serial Monitor* em **115200 baud** e confira a saída na
[seção 5](#5-como-saber-se-está-funcionando).

> Se você iniciou o servidor local com `API_KEY=algumacoisa uvicorn ...`, coloque o mesmo valor no `API_KEY`
> do firmware.

---

## Parte B — Servidor no Render

No Render o servidor fica acessível pela internet com HTTPS, e os dados vão para um banco **PostgreSQL** fora do
servidor, então não se perdem quando o Render reinicia ou "adormece" o serviço.

### B.1 O banco de dados (criado junto com o serviço)

O banco é um **Render Postgres gratuito**, criado automaticamente pelo `render.yaml` no mesmo painel do
servidor. Você não precisa criar nada à parte nem copiar URL: o Render liga o servidor ao banco sozinho
(variável `DATABASE_URL`), pela rede interna, e as tabelas são criadas na primeira vez que o servidor sobe.

> ⚠️ **Limites do plano gratuito do Render Postgres:**
> - o banco **expira 30 dias depois de criado**; depois disso há 14 dias de carência e então o Render
>   **apaga o banco e todos os dados**;
> - não tem backup, e só pode existir **1 banco gratuito por conta** (se já houver um, o Blueprint falha);
> - o Render avisa por e-mail antes de expirar.
>
> Para testes e apresentações é suficiente. Para guardar o histórico por mais tempo, faça o upgrade do banco
> para um plano pago no painel antes de expirar (os dados são mantidos) ou use o Neon (veja o `README.md`).

### B.2 Colocar o código no GitHub

O código já está no GitHub, no repositório `SOLAR_TRACKER_IOT`, com o `render.yaml` e o `Dockerfile` na
**raiz** — que é onde o Render procura. Não é preciso criar outro repositório.

Só garanta que a versão mais recente foi enviada antes de criar o serviço (e sempre que alterar o código):

```bash
git status                 # deve dizer "nothing to commit" e "up to date with 'origin/main'"
git add .
git commit -m "descrição da mudança"
git push
```

Com `autoDeploy: true` no `render.yaml`, cada `git push` na branch `main` dispara um novo deploy sozinho.
O `.gitignore` já impede que o `db.sqlite` local e o `.venv` subam.

### B.3 Criar o serviço no Render

**Opção 1 — Blueprint (recomendado, usa o `render.yaml`):**

1. Em https://dashboard.render.com: **New → Blueprint**.
2. Conecte sua conta do GitHub e escolha o repositório `SOLAR_TRACKER_IOT`.
3. O Render lê o `render.yaml` e mostra o que vai criar: o banco **`solar-tracker-db`** e o serviço
   **`solar-tracker-backend`**. Ele pede duas variáveis:
   - **`API_KEY`**: invente uma senha (ex.: `solar-cimatec-8f3k2`). O ESP32 vai usar a mesma.
   - **`CONTROL_PASSWORD`**: a senha que vocês vão digitar no dashboard para controlar os servos.
     Use uma diferente da `API_KEY`.

   (O `DATABASE_URL` não aparece porque é preenchido sozinho com a URL do banco.)

   > Se o Blueprint já tinha sido criado antes, o Render não pergunta pela `CONTROL_PASSWORD`: adicione-a em
   > *solar-tracker-backend → Environment → Add Environment Variable* e salve (o serviço reinicia sozinho).
4. Clique em **Apply** e aguarde o deploy (alguns minutos na primeira vez — o banco é criado antes do serviço).

**Opção 2 — Manual (sem Blueprint):**

1. **New → Postgres** → nome `solar-tracker-db`, região **Virginia (US East)**, plano **Free** → *Create Database*.
   Quando ficar *Available*, copie a **Internal Database URL** na página do banco.
2. **New → Web Service** → escolha o repositório `SOLAR_TRACKER_IOT` e preencha:
   - **Language:** Docker
   - **Region:** Virginia (US East)
   - **Root Directory:** deixe **vazio** (o `Dockerfile` está na raiz)
   - **Instance Type:** Free
3. Em **Environment Variables**, adicione `DATABASE_URL` (a *Internal Database URL* do passo 1), `API_KEY` e
   `CONTROL_PASSWORD`.
4. Em **Advanced → Health Check Path**, coloque `/health`.
5. **Create Web Service**.

### B.4 Verificar o servidor

O Render mostra a URL do serviço no topo da página, algo como `https://solar-tracker-backend.onrender.com`.

1. Abra `https://<sua-url>/health`. Deve aparecer:
   ```json
   {"status":"ok","database":"postgresql"}
   ```
   Se aparecer `"database":"sqlite"`, o `DATABASE_URL` não foi configurado — os dados **não** estão sendo
   guardados no banco e somem a cada reinício. Confira em *Environment* e faça *Manual Deploy*.
2. Abra `https://<sua-url>/` para ver o dashboard.
3. Opcional: teste um envio com a chave:
   ```bash
   curl -X POST https://<sua-url>/api/readings \
     -H "Content-Type: application/json" \
     -H "X-API-Key: solar-cimatec-8f3k2" \
     -d '{"ldr_bl":2010,"ldr_br":1985,"ldr_ur":2150,"ldr_ul":2120,"servo_h":92,"servo_v":90,"voltage":5.4,"current":180}'
   ```
   Resposta esperada: `{"status":1,"data":{...}}`. Sem o cabeçalho `X-API-Key` a resposta é
   `X-API-Key inválida ou ausente` — isso é proposital.

### B.5 Configurar e gravar o ESP32

```cpp
const char* WIFI_SSID = "NomeDaSuaRede";
const char* WIFI_PASS = "SenhaDaRede";
const char* SERVER_URL = "https://solar-tracker-backend.onrender.com/api/readings";  // https, sem porta
const char* API_KEY = "solar-cimatec-8f3k2";                                          // igual à do Render
```

O firmware detecta o `https://` e usa conexão segura automaticamente. Aqui o ESP32 **não precisa** estar na mesma
rede que o seu computador — qualquer Wi-Fi 2,4 GHz com internet serve.

Clique em **Upload** e abra o *Serial Monitor* em **115200 baud**.

### B.6 O que esperar do plano gratuito do Render

- **Primeiro envio lento:** sem acessos por ~15 min, o serviço gratuito "adormece". O primeiro POST pode levar
  até ~1 minuto e falhar por timeout. É normal: o firmware guarda a leitura e tenta de novo a cada 3 s. Depois
  que acorda, como o ESP32 envia a cada 2 s, ele não volta a dormir.
- **Nada se perde no caminho:** se a internet ou o servidor caírem, o ESP32 guarda até 150 leituras
  (5 minutos) e envia depois, com o horário certo de cada uma.
- **Dados guardados no banco:** reinícios e novos deploys do servidor não apagam nada, porque os dados ficam
  no Render Postgres, fora do servidor. Lembre só do prazo: o banco gratuito **expira 30 dias após a criação**
  (veja B.1).

---

## 5. Como saber se está funcionando

### No Serial Monitor (115200 baud)

Saída esperada logo após ligar:

```
=== Rastreador Solar ESP32-S3 ===
Procurando dispositivos no barramento I2C...
  Dispositivo encontrado em 0x40
INA219 pronto.
Conectando ao Wi-Fi "NomeDaSuaRede" em segundo plano...
Enviando para http://192.168.0.15:8000/api/readings a cada 2000 ms.
Modo AUTOMATICO. Controle manual consultado em http://192.168.0.15:8000/api/device/control
Envie 'r' no monitor serial para zerar o pico de potência.
[WiFi] Conectado. IP: 192.168.0.42
LDR UL:2120 UR:2150 BL:2010 BR:1985 | Servo H: 92 V: 90 AUTO | Painel:  5.42 V |  180.5 mA |  975.3 mW | pico  975.3 mW | Painel gerando e carregando | fila 0
LDR UL:2131 UR:2144 BL:2005 BR:1990 | Servo H: 92 V: 90 AUTO | Painel:  5.43 V |  181.2 mA |  983.9 mW | pico  983.9 mW | Painel gerando e carregando | fila 0
```

O número mais importante é o **`fila`** no fim da linha:

- **`fila 0`** (ou 1 de vez em quando): tudo certo, as leituras estão chegando ao servidor.
- **`fila` subindo** (2, 3, 4…): o ESP32 não está conseguindo enviar. Procure as linhas `[HTTP] ...`
  e veja a [seção 7](#7-solução-de-problemas).

### No servidor

- **Local:** o terminal do `uvicorn` mostra uma linha por leitura:
  ```
  ✅ Leitura salva: {'id': 15, 'timestamp': '2026-11-29T21:00:00+00:00', ...}
  INFO:     192.168.0.42:51234 - "POST /api/readings HTTP/1.1" 201 Created
  ```
- **Render:** as mesmas linhas aparecem na aba **Logs** do serviço.

### No dashboard

Abra `http://<IP>:8000` (local) ou `https://<sua-url>` (Render):

- O indicador no canto superior direito mostra **"Ao vivo"** (bolinha verde).
- "Última leitura" se atualiza a cada ~2 s, e os gráficos andam sozinhos.
- Abaixo do título aparece a situação do painel (ex.: *Painel: gerando e carregando*).
- No cartão **Controle dos servos** aparece **"ESP32 recebendo comandos"**.

---

## 6. Controle manual dos servos

O ESP32 liga sempre no modo **automático** (segue a luz pelos LDRs). Pelo dashboard dá para assumir o controle:

1. No cartão **Controle dos servos**, digite a senha (`CONTROL_PASSWORD` do `.env` ou do Render) e clique em
   **Liberar controle**.
2. Clique em **Manual**. Os sliders começam na posição atual dos servos.
3. Arraste **Horizontal** (5–175°) e **Vertical** (30–150°). Os servos acompanham em menos de 1 s, com
   movimento suave. Ao lado de cada slider, "atual" mostra a posição que o ESP32 informou na última leitura.
4. Clique em **Automático** para o tracker voltar a seguir a luz a partir de onde está.
5. **Bloquear controle** esquece a senha naquela aba (ela também some ao fechar a aba).

O que mais é bom saber:

- Qualquer pessoa com o link **vê** o modo atual; só quem tem a senha **muda**.
- No Serial Monitor, cada linha mostra `AUTO` ou `MANUAL`, e as trocas aparecem como `[Controle] Modo MANUAL ...`.
- **Segurança:** se o ESP32 ficar 30 s sem falar com o servidor no modo manual (Wi-Fi caiu, servidor fora do
  ar), ele volta sozinho para o automático.
- Se o servidor reiniciar (novo deploy ou o Render "acordando"), o modo volta para o automático.
- Dá para testar sem o hardware: o `simulator.py` também obedece ao modo manual.

---

## 7. Solução de problemas

### Mensagens do Serial Monitor

| Mensagem | Causa provável | O que fazer |
|---|---|---|
| Fica só em `Conectando ao Wi-Fi...`, nunca aparece `[WiFi] Conectado` | SSID/senha errados, rede 5 GHz ou rede com login (eduroam/portal) | Confira `WIFI_SSID`/`WIFI_PASS` (maiúsculas contam). Teste com o roteador do celular em 2,4 GHz |
| `[WiFi] Reconectando...` repetindo | Sinal fraco ou rede instável | Aproxime o ESP32 do roteador |
| `[HTTP] Falha (-1: connection refused)` | **Local:** o ESP32 não alcança o computador | Veja a tabela "Servidor local" abaixo |
| `[HTTP] Falha (-11: read Timeout)` | **Render:** serviço acordando | Espere até 1 min; deve se resolver sozinho |
| `[HTTP] 401: {"detail":"X-API-Key inválida ou ausente"}` e `Leitura descartada (401)` | `API_KEY` do firmware diferente da do servidor | Copie exatamente a mesma chave nos dois lados e grave de novo |
| `[HTTP] 404` ou `[HTTP] 405` | `SERVER_URL` sem o `/api/readings` no final (ou com erro de digitação) | Corrija a URL |
| `[HTTP] 422: {...}` | Dado fora da faixa aceita | O texto da resposta diz qual campo; geralmente indica LDR/servo mal lido |
| `INA219 não respondeu em 0x40` / `Nada encontrado` | Fiação do I2C | Confira SDA→GPIO 3, SCL→GPIO 8, VCC→3V3, GND comum. O rastreador e o envio continuam funcionando, só sem tensão/corrente |
| `Painel: ... Corrente negativa: VIN+ e VIN- estao trocados` | Fios do INA219 invertidos | Inverta VIN+ e VIN- |
| `[Controle] Sem contato com o servidor: voltando ao modo AUTOMATICO` | O ESP32 ficou 30 s sem conseguir consultar o servidor | Veja o Wi-Fi e se o servidor está no ar; depois escolha Manual de novo no dashboard |
| Serial Monitor em branco ou com caracteres estranhos | Velocidade ou porta errada | Use 115200 baud e o conector "COM"/"UART" (veja 2.3) |

### Servidor local: o ESP32 não alcança o computador

Faça o teste do celular (passo [A.3](#a3-testar-o-acesso-pela-rede-antes-de-mexer-no-esp32)). Se o celular
também não abre o dashboard:

1. O `uvicorn` está rodando com `--host 0.0.0.0`?
2. O IP no `SERVER_URL` é o do computador **na rede Wi-Fi** (não `localhost`, não `127.0.0.1`, não o IP do WSL)?
3. O computador e o ESP32 estão na **mesma rede**? (Cabo e Wi-Fi do mesmo roteador também servem.)
4. O firewall do Windows está liberando a porta 8000? (Veja A.2.)
5. No WSL2: o encaminhamento de porta existe e aponta para o IP **atual** do WSL?
   Confira com `netsh interface portproxy show v4tov4`.
6. A rede tem isolamento de clientes? Teste com o roteador do celular.

### Render

| Sintoma | O que fazer |
|---|---|
| Deploy falhou | Veja a aba **Logs** do deploy. Confira se o `Dockerfile` está na raiz do repositório (ou se o *Root Directory* está certo) |
| `/health` dá erro 500 ou o serviço não sobe | Banco indisponível ou `DATABASE_URL` errada. Veja se o `solar-tracker-db` está *Available* no painel (e se não expirou). Na opção manual, use a *Internal Database URL* |
| Blueprint falha ao criar o banco | Já existe um banco gratuito na conta (o limite é 1). Apague o antigo ou use-o pela opção manual |
| `/health` mostra `"database":"sqlite"` | Falta a variável `DATABASE_URL` no serviço. Adicione em *Environment* |
| Dashboard abre mas fica "Desconectado — reconectando…" | Recarregue a página. Se persistir, confira os Logs; o WebSocket usa a mesma URL do site |
| Cartão de controle diz "Controle manual desativado no servidor" | Falta `CONTROL_PASSWORD` (no `.env` local ou em *Environment* no Render). Depois de adicionar, reinicie o servidor |
| "Senha incorreta" com a senha certa | Espaços sobrando ou outra senha no Render. Confira o valor em *Environment* (no Render vale a de lá, não a do `.env`) |
| Cartão diz "ESP32 ainda não consultou o controle" ou "sem contato" | Firmware antigo gravado (grave a versão nova), ESP32 sem Wi-Fi, ou `API_KEY` diferente (veja `[HTTP] 401` no Serial) |
| Os dados sumiram depois de um deploy | O serviço está usando SQLite (veja a linha acima). Com o banco configurado, os dados não somem |

### Testar o servidor sem o ESP32

O `simulator.py` envia leituras falsas, exatamente como o ESP32 faria. Útil para separar problema de rede/servidor
de problema de hardware:

```bash
# local
python simulator.py --url http://localhost:8000

# Render
python simulator.py --url https://<sua-url> --api-key solar-cimatec-8f3k2
```

Se o simulador funciona e o ESP32 não, o problema está no Wi-Fi do ESP32 ou na configuração do firmware.

---

## Resumo rápido

| | Servidor local | Servidor no Render |
|---|---|---|
| Iniciar o servidor | `uvicorn app:app --host 0.0.0.0 --port 8000` | Blueprint no Render (cria servidor + banco) |
| `SERVER_URL` | `http://<IP-do-PC>:8000/api/readings` | `https://<app>.onrender.com/api/readings` |
| `API_KEY` | `""` (vazio) | a mesma configurada no Render |
| Rede do ESP32 | mesma rede do computador | qualquer Wi-Fi 2,4 GHz com internet |
| Banco | SQLite (`db.sqlite`) | Render Postgres gratuito — expira em 30 dias |
| Dashboard | `http://<IP-do-PC>:8000` | `https://<app>.onrender.com` |
