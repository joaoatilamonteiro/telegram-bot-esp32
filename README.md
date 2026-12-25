# **Telegram Bot ESP32 \+ Radar Wi-Fi (CSI)**

Este projeto transforma um ESP32 em um assistente residencial controlado via Telegram. Ele atua como ponte para controlar o seu computador pela rede local e, ao mesmo tempo, funciona como um radar de movimento invisível: usa a distorção do sinal Wi-Fi (CSI, Channel State Information) para detectar movimento no ambiente e enviar alertas.

O radar roda inteiro no ESP32: captura, calibração, classificação, alertas e painel web. Não é preciso computador ligado nem Raspberry Pi para o radar funcionar.

# **Funcionalidades**

**Controle do computador (PC)**

* `ligar computador`: envia um pacote mágico (Wake-on-LAN) para ligar o PC remotamente.  
* `desligar computador`: localiza o PC na rede por broadcast UDP, valida o MAC Address e envia o comando de desligamento ao agente `escuta.py`. O ESP32 tenta até 5 vezes e informa no Telegram se o PC parou de responder.

**Radar CSI (detecção de movimento por Wi-Fi)**

* `ativar radar` e `desativar radar`: armam e desarmam os alertas pelo Telegram.  
* `recalibrar radar`: refaz a calibração de 60 segundos (útil quando o ambiente mudou, por exemplo móveis de lugar).  
* `status`: informa se o PC está online (com o IP) e o estado do radar: armado ou desarmado, situação (calibrando, sem movimento ou movimento), pacotes por segundo, horário do último alerta e o link do painel.  
* **Sem câmeras:** o ESP32 mede o CSI de cada resposta do roteador no núcleo 0 e decide sozinho, com uma árvore de decisão embutida no firmware.  
* **Painel web ao vivo (servido pelo próprio ESP32):** situação atual, probabilidade de movimento e limiar, as características usadas pela árvore (`osc_p90` e `energia`), a oscilação de cada subportadora, o caminho percorrido na árvore e diagnósticos (pacotes por segundo, memória livre).  
* **Alertas com cooldown:** notificações no Telegram com intervalo de silêncio (padrão de 5 min) e contagem dos picos registrados nesse intervalo.

# **Fluxo da aplicação**

A aplicação é dividida em três fluxos integrados:

```mermaid
flowchart LR
    %% Coleta e Pipeline MLOps (Nuvem)
    ESP_BIN[ESP32<br/>Coleta .bin] --> S3[(Bucket S3<br/>esp32/)]
    S3 --> REC[receptor_arquivos.py<br/>filtra ts_unix]
    HF[(Hugging Face<br/>csi_parte_*.csv)] <-->|hf sync| REC
    REC --> DVC[dvc repro<br/>extração + treino]
    DVC --> MOD[(modelo_arvore.h<br/>modelo campeão)]
    DVC -->|dvc push| HF

    %% Execução no ESP32
    MOD -.->|git pull + upload| RADAR[ESP32 Núcleo 0<br/>csi_radar.cpp]
    ROUTER[Roteador<br/>Ping ICMP 20 ms] --> RADAR
    RADAR -->|estado compartilhado<br/>radar_api.h| WEB[Painel Web]
    RADAR -->|alerta 4/10| CORE1[ESP32 Núcleo 1<br/>main.cpp]

    %% Controle via Telegram
    TG[Telegram] <--> CORE1
    CORE1 -->|Wake-on-LAN / UDP| PC[PC Windows<br/>escuta.py]
```

Os módulos se comunicam por arquivos e estado compartilhado: na nuvem, o receptor filtra pelo maior `ts_unix` e o pipeline DVC gera o `modelo_arvore.h`; no ESP32, o núcleo 0 processa o CSI e atualiza o `radar_api.h` enquanto o núcleo 1 atende ao Telegram e controla o PC.

## **1\. Controle do PC e Bot do Telegram (Núcleo 1 do ESP32)**

1. O usuário envia um comando no Telegram (`start`, `ligar computador`, `desligar computador`, `status`, `ativar radar`, `desativar radar` ou `recalibrar radar`).  
2. O `loop()` no núcleo 1 valida se a mensagem veio do `chatID` autorizado (demais recebem "Acesso negado").  
3. Para `ligar computador`, o ESP32 dispara o pacote mágico Wake-on-LAN na rede local.  
4. Para `desligar computador`, o ESP32 faz broadcast UDP para localizar o PC, valida o MAC Address e envia o comando ao agente `escuta.py` no Windows (até 5 tentativas).  
5. Comandos do radar apenas atualizam flags de estado compartilhadas (`radar_api.h`) entre os núcleos.

## **2\. Radar CSI em tempo real (Núcleo 0 do ESP32)**

1. O ESP32 envia um ping ICMP ao roteador a cada 20 ms; as respostas geram de 40 a 50 pacotes/s com leitura de CSI.  
2. O callback do CSI copia as 64 subportadoras (LLTF) para uma fila circular; a task do radar no núcleo 0 converte os dados em amplitudes.  
3. Nos primeiros 60 s (ambiente parado), o radar define a máscara de subportadoras úteis e aprende a linha de base de oscilação.  
4. A cada 0,5 s, avalia a janela do último 1 s (mínimo de 20 pacotes), calcula `osc_p90` e `energia` e executa a árvore de decisão embutida (`src/decisao/modelo_arvore.h`).  
5. Se pelo menos 4 das últimas 10 janelas ultrapassarem o limiar (`0,5`) e o radar estiver armado e fora do cooldown, o estado é sinalizado para que o núcleo 1 envie o alerta no Telegram. O painel web lê esse mesmo estado compartilhado em tempo real.

## **3\. Ciclo contínuo de coleta e retreino (Nuvem / MLOps)**

1. As coletas brutas do ESP32 em formato `.bin` são armazenadas em um bucket compatível com S3 (`esp32/`).  
2. No último dia de cada mês (ou manualmente via `workflow_dispatch`), o GitHub Actions (`.github/workflows/pipeline-csi.yml`) restaura os CSVs já processados do Hugging Face (`hf://buckets/Adomo74/csi-coleta/datasets`) usando `hf sync`.  
3. O script `python/scripts/receptor_arquivos.py --uma-vez` lê o maior `ts_unix` do último `csi_parte_*.csv` e baixa do S3 apenas os arquivos `.bin` mais novos, convertendo-os e anexando-os ao CSV com rotação automática.  
4. O `dvc repro` executa somente os estágios cujas entradas mudaram (extração de features, treino, seleção do modelo campeão, exportação de `src/decisao/modelo_arvore.h` e publicação no Hugging Face), seguido de `dvc push`.  
5. Se `python/dvc.lock` ou `src/decisao/modelo_arvore.h` mudarem, o bot do GitHub Actions commita e envia as alterações diretamente para a branch `main`. Para aplicar no dispositivo, basta dar `git pull` e regravar com `pio run -t upload`.

# **Estrutura do projeto**

```
telegram-bot-esp32/
├── .github/
│   └── workflows/
│       └── pipeline-csi.yml     # Pipeline de CI
├── src/                         # Firmware do ESP32
│   ├── main.cpp
│   ├── coleta/                  # Gravação de CSI e envio para o S3
│   │   ├── envio_s3.cpp / .h
│   │   └── gravador_csi.cpp / .h
│   ├── config/
│   │   └── secrets.h            # Credenciais
│   ├── decisao/                 # Features e modelo de decisão embarcado
│   │   ├── modelo_arvore.h
│   │   ├── radar_decisao.h
│   │   └── radar_features.h
│   ├── painel/                  # Painel web
│   │   └── painel_web.cpp / .h
│   └── radar/                   # Captura do radar CSI
│       ├── csi_radar.cpp
│       └── radar_api.h
├── python/                      # Pipeline de dados e treinamento
│   ├── scripts/
│   │   ├── receptor_arquivos.py
│   │   ├── extrair_features.py
│   │   ├── treinar_modelos.py
│   │   └── converte_joblib.py
│   ├── notebooks/
│   │   └── experimentos_funil-v2.ipynb
│   ├── pc-remote/
│   │   └── escuta.py
│   ├── data/
│   │   ├── raw/                 # Dados brutos (versionados com DVC)
│   │   ├── processed/           # Coletas .bin e features_janelas.csv
│   │   └── csvs_archives/
│   ├── modelos/                 # Modelos treinados (.joblib)
│   ├── metrics/                 # Métricas de treino e comparações
│   ├── relatorios/
│   │   └── funil/
│   ├── codigo-legado/
│   ├── dvc.yaml
│   ├── params.yaml
│   └── requirements.txt
├── include/
├── lib/
├── platformio.ini
└── README.md
```

# **Como o radar funciona**

1. O ESP32 envia um **ping ICMP ao roteador** a cada 20 ms. As respostas são pacotes recebidos, e é neles que o CSI é medido (cerca de 40 a 50 por segundo).  
2. O callback do CSI copia as 64 subportadoras (LLTF) de cada pacote para uma fila circular. A task do radar (núcleo 0\) converte em amplitudes.  
3. Nos primeiros **60 segundos**, com o ambiente parado, o radar aprende o "normal": quais subportadoras são úteis (máscara, definida nos 5 primeiros segundos) e a oscilação típica de cada uma. Se chegarem pacotes de menos, a calibração recomeça.  
4. Depois, a cada 0,5 s ele avalia a janela do último 1 s (mínimo de 20 pacotes) e calcula `osc_p90` e `energia`.  
5. A **árvore de decisão** embutida (`src/decisao/modelo_arvore.h`) transforma as duas características em uma probabilidade de movimento. O limiar é 0,5.  
6. O alerta é ativado quando pelo menos 4 das últimas 10 janelas passam do limiar. Ele só vai ao Telegram se o radar estiver armado e fora do cooldown. Quem envia a mensagem é o `loop()` do núcleo 1, nunca a task do radar.

# **Como configurar e instalar**

## **1\. Firmware do ESP32**

Crie o arquivo `src/secrets.h` com as suas credenciais (ele está no `.gitignore` e não deve ser versionado):

```
#ifndef SECRETS_H
#define SECRETS_H
#include <Arduino.h>

const char* const WIFI_SSID = "SuaRedeWiFi";
const char* const WIFI_PASSWORD = "SuaSenha";

const char* const BOT_TOKEN = "TokenDoSeuBot";

// MAC do PC que será ligado e desligado (6 bytes)
const uint8_t MAC_ALVO[6] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF};
const String chatID = "SeuChatID";

#endif
```

Compile e grave o firmware com o **PlatformIO**:

```
pio run -t upload
```

Notas:

* A comunicação serial roda a **115200 baud**.  
* O ESP32 só usa a banda de 2.4 GHz. A rede configurada precisa oferecê-la.  
* A rede precisa aceitar WPA/WPA2 pessoal. Redes corporativas (WPA2 Enterprise) e com portal de login não são suportadas.  
* O roteador precisa **responder a ping** (ICMP). É isso que gera os pacotes do radar.  
* Para ligar o PC remotamente, o Wake-on-LAN precisa estar habilitado na BIOS e na placa de rede.

## **2\. Agente do PC (Windows) — só para ligar/desligar o computador**

O radar não depende dele. Só o controle do PC precisa do `escuta.py`:

```
python -m venv python\.venv
python\.venv\Scripts\activate
pip install getmac
python python/escuta.py
```

Libere a porta UDP/TCP 5000 no firewall do Windows.

# **Usando o radar**

1. Alimente o ESP32 e abra o monitor serial (`pio device monitor`). Quando o Wi-Fi conectar, ele mostra `Painel do radar: http://<IP>/`.  
2. Abra esse endereço no navegador do PC ou do celular, na mesma rede.  
3. Mantenha a área **parada por 60 segundos** até aparecer "SEM MOVIMENTO". Na serial você vê `Mascara definida`, `Calibracao concluida` e uma linha `janela:` a cada 0,5 s.  
4. No Telegram, envie `ativar radar` para armar os alertas.

Valores de referência (parado): `osc_p90` em torno de 1,1 a 1,2 e `energia` perto de 1\. Com alguém se movendo, osc\_p90 passa de 1,4. Por ser um percentil 90, o `osc_p90` fica um pouco acima de 1 mesmo sem movimento.

# **Atualizando o modelo (Pipeline Automatizado)**

O treino não roda no ESP32 — o firmware apenas executa a árvore exportada em `src/decisao/modelo_arvore.h`. O processo de coleta, conversão, extração de features, treino, seleção do modelo campeão, exportação do .h e publicação dos artefatos é automatizado com **DVC \+ Hugging Face \+ GitHub Actions**.

## **Como o pipeline funciona**

1. **Agendamento (`.github/workflows/pipeline-csi.yml`)**: roda automaticamente todo último dia do mês às `03:00 UTC` (`00:00` em Fortaleza) e também pode ser disparado manualmente pela aba **Actions** (`workflow_dispatch`).  
2. **Restauração incremental dos CSVs (`hf sync`)**: como a VM do GitHub Actions é efêmera, o estado persistente fica no bucket do Hugging Face (`hf://buckets/Adomo74/csi-coleta/datasets`). No início do job, o workflow baixa os `csi_parte_*.csv` já processados para `python/data/csvs_archives/` (ignorando `features_janelas.csv`).  
3. **Download apenas dos `.bin` novos (`python/scripts/receptor_arquivos.py`)**: a função `obter_ultimo_ts_csv()` lê apenas o último `csi_parte_*.csv` e identifica o maior `ts_unix` já registrado. Qualquer arquivo `.bin` no bucket S3 com timestamp menor ou igual a esse corte é pulado sem download. Apenas os `.bin` novos são baixados, convertidos e gravados nos CSVs (com rotação automática de partes).  
4. **Reprodução do pipeline (`dvc repro` e `dvc push`)**: o `dvc repro` executa apenas os estágios cujas entradas mudaram (extração de features, treino, escolha do campeão, exportação para `src/decisao/modelo_arvore.h` e publicação no Hugging Face). O `dvc push` envia os artefatos atualizados para o remote `hf-bucket`.  
5. **Commit automático**: se houver alteração em `python/dvc.lock` ou `src/decisao/modelo_arvore.h`, o bot do GitHub Actions commita e faz push automaticamente na branch `main`.

## **Secrets necessários no GitHub**

Em **Settings \-\> Secrets and variables \-\> Actions**, configure:

* `HF_TOKEN`: token do Hugging Face com permissão de leitura/escrita no bucket.  
* `S3_ENDPOINT_URL`: endpoint do bucket compatível com S3.  
* `S3_BUCKET`: nome do bucket (ex.: `csi-coleta`).  
* `S3_REGION`: região do bucket (ex.: `us-east-1`).  
* `S3_ACCESS_KEY`: chave de acesso S3.  
* `S3_SECRET_KEY`: chave secreta S3.

## **Rodando o pipeline manualmente (local)**

```
cd python
.\.venv\Scripts\activate
pip install -r requirements.txt
pip install dvc-s3 huggingface_hub boto3

# Baixa os CSVs já processados do Hugging Face
hf sync hf://buckets/Adomo74/csi-coleta/datasets data/csvs_archives --exclude "features_janelas.csv"

# Baixa e converte apenas os .bin novos
python scripts/receptor_arquivos.py --uma-vez

# Executa o pipeline DVC e envia artefatos
dvc repro
dvc push
```

Depois que o novo `src/decisao/modelo_arvore.h` for gerado (pelo Actions ou localmente), atualize o repositório (`git pull`) e regrave o firmware com `pio run -t upload`.

# **Comandos do Telegram**

| Comando | Ação |
| :---- | :---- |
| `start` | Mostra a lista de comandos. |
| `ligar computador` | Envia o Wake-on-LAN. |
| `desligar computador` | Localiza o PC e executa o protocolo de desligamento. |
| `status` | Informa o estado do PC e do radar. |
| `ativar radar` | Arma os alertas de movimento. |
| `desativar radar` | Desarma os alertas. |
| `recalibrar radar` | Refaz a calibração de 60 s. |

Somente o chat configurado em `chatID` é atendido. Outros usuários recebem "Acesso negado".

# **Solução de problemas**

| Sintoma | Causa provável e o que fazer |
| :---- | :---- |
| A calibração sobe até 100% e volta a 0% | Chegam menos de 20 pacotes por janela. A serial mostra `Calibracao FALHOU`. Confira se o roteador responde a ping e a linha `pps=` na serial. |
| `pps` perto de 10 | O roteador não está respondendo ao ping e só chegam os beacons. Teste outro roteador ou reduza filtros de ICMP. |
| `pps` baixo ou instável | Interferência no 2.4 GHz ou sinal fraco. Aproxime o ESP32 do roteador. |
| `ERRO: sessao de ping falhou` | O ESP32 não obteve o gateway. Verifique o Wi-Fi; o radar tenta de novo a cada 2 s. |
| O painel mostra "Sem resposta da ESP32..." | O navegador não alcança o IP da placa (outra rede, ou isolamento de clientes no roteador). |
| `parado` e `movendo` aparecem na mesma faixa de valores | O tráfego (respostas do roteador) pode ter características diferentes do usado no treino. Recoletar dados com esse tráfego e reexportar a árvore. |
| O bot não responde | Confira `BOT_TOKEN` e `chatID` no `secrets.h`. |
| O alerta demora a chegar | O `loop()` pode estar ocupado (por exemplo, no protocolo de desligamento, que dura cerca de 1 minuto). O aviso sai assim que ele terminar. |

# **Limitações conhecidas**

* O agente de controle (`escuta.py`) foi desenvolvido apenas para Windows.  
* O sistema CSI detecta **movimento**, não presença estática. Pessoas imóveis geram pouca alteração no sinal.  
* O painel web roda na rede local sem autenticação. Ele só exibe dados; armar, desarmar e recalibrar são feitos só pelo Telegram.  
* O alarme volta a **desarmado** quando o ESP32 reinicia.  
* A calibração é refeita a cada reinício (60 s) e não é salva.  
* O radar depende de o roteador responder a ping. Roteadores que bloqueiam ICMP impedem a captura.  
* A hora das mensagens vem de NTP (fuso fixo UTC-3). Sem internet, as mensagens trazem "em 5 min" no lugar do horário.  
* As credenciais do Wi-Fi ficam no firmware (`secrets.h`). Para trocar de rede é preciso recompilar e gravar a placa.  
* O limiar de sensibilidade é fixo (0,5). Para mudar, é preciso alterar `LIMIAR_PROB` em `radar_decisao.h`.  
* `demo_ao_vivo_web.py` não funciona com este firmware, porque o ESP32 não envia mais o CSV pela serial. Foi mantido só como referência.

