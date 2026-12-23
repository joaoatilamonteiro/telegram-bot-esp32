#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <UniversalTelegramBot.h>
#include <ArduinoJson.h>
#include <WiFiUdp.h>
#include <LittleFS.h>
#include <time.h>
#include "config/secrets.h"
#include "radar/radar_api.h"
#include "painel/painel_web.h"
#include "coleta/envio_s3.h"
#include "coleta/gravador_csi.h"

// Suspende so o DNS do radar durante conversas TLS (o ping/CSI continua). Definida em csi_radar.cpp;
// pode ser movida para radar_api.h.
void radarReduzTrafego(bool reduzir);

// Suspender o DNS durante o TLS derruba o CSI para ~5 pps (so sobra o ICMP, limitado pelo roteador),
// entao fica desligado. Ligue so para testar se o Telegram melhora sem o DNS.
static const bool REDUZ_DNS_DURANTE_TLS = false;
static inline void radarTls(bool ocupado) {
  if (REDUZ_DNS_DURANTE_TLS) radarReduzTrafego(ocupado);
}

// Intervalo entre getUpdates(). Cada chamada abre um TLS novo (a biblioteca fecha o socket ao fim),
// entao sem esse espaco o loop fazia handshake TLS em sequencia, sem parar.
static const unsigned long INTERVALO_BOT_MS = 2000;
// Durante a gravacao o loop() precisa esvaziar o buffer de 8 KB do gravador; cada poll bloqueia ~2 s
// (ate 8 s em picos) e o buffer enche em ~1,6 s. Por isso, 0 = NAO consulta o Telegram enquanto grava
// (sem descartes). Para parar antes do tempo use 'p' no Serial Monitor. Valor > 0 permite
// "parar gravacao" pelo Telegram, ao custo de ~2 s de descartes a cada poll.
static const unsigned long INTERVALO_BOT_GRAVANDO_MS = 0;

// Coleta continua ("gravar csi" sem numero): blocos de BLOCO_CONTINUO_S segundos. Entre um bloco e outro
// o loop sobe o .bin ao S3 e consulta o Telegram (1 poll); so entao o proximo bloco comeca.
static const uint32_t BLOCO_CONTINUO_S = 15;
static bool modoContinuo = false;
static bool checarBotAntesDoProximoBloco = false;

WiFiClientSecure client;
WiFiClient tcpClient;
WiFiUDP udp;

UniversalTelegramBot bot(BOT_TOKEN, client);
unsigned long ultimo_momento_visto = 0;

IPAddress ip_pc(0, 0, 0, 0);
const int pino_led = 2;

unsigned long tuv = 0;
const unsigned long intervalo_varredura = 5000;

// Ultimo aviso do radar enviado ao Telegram (epoch via NTP; 0 = hora indisponivel no envio).
bool alerta_ja_enviado = false;
time_t ultimo_alerta_epoch = 0;

// Diagnóstico de saúde da RAM (free, pico mínimo e maior bloco contínuo)
void logMemoria(const char* etapa) {
  Serial.printf("[MEM][%s] Free: %lu | MinFree: %lu | MaxAlloc: %lu\n",
                etapa,
                (unsigned long)ESP.getFreeHeap(),
                (unsigned long)ESP.getMinFreeHeap(),
                (unsigned long)ESP.getMaxAllocHeap());
}

static const uint8_t S3_MAX_TENTATIVAS = 3;
static const unsigned long S3_BACKOFF_BASE_MS = 2000;

bool enviaArquivoS3Seguro(const char* localPath, const char* remotePath) {
  // 1. Fecha o TLS do Telegram para liberar RAM
  client.stop();
  // 2. Pausa ping ICMP e DNS UDP do radar para liberar o rádio/lwIP
  radarPausaTrafego(true);
  delay(150);

  bool ok = false;
  for (uint8_t tentativa = 1; tentativa <= S3_MAX_TENTATIVAS; tentativa++) {
    if (WiFi.status() != WL_CONNECTED) {
      Serial.printf("[S3] Wi-Fi desconectado antes da tentativa %u/%u. Aguardando...\n",
                    tentativa, S3_MAX_TENTATIVAS);
      delay(S3_BACKOFF_BASE_MS);
      if (WiFi.status() != WL_CONNECTED) {
        continue;
      }
    }

    Serial.printf("[S3] Upload tentativa %u/%u -> %s\n",
                  tentativa, S3_MAX_TENTATIVAS, remotePath);
    logMemoria("PRE-UPLOAD");
    ok = enviarArquivoParaS3(localPath, remotePath);
    logMemoria("POS-UPLOAD");

    if (ok) {
      break;
    }

    if (tentativa < S3_MAX_TENTATIVAS) {
      unsigned long esperaMs = S3_BACKOFF_BASE_MS * tentativa;
      Serial.printf("[S3] Falha na tentativa %u/%u. Nova tentativa em %lu ms...\n",
                    tentativa, S3_MAX_TENTATIVAS, esperaMs);
      delay(esperaMs);
    }
  }

  // 3. Religa o tráfego do radar
  radarPausaTrafego(false);
  return ok;
}

bool hora_valida() {
  return time(nullptr) > 1700000000;
}

String formata_hora(time_t t) {
  struct tm info;
  localtime_r(&t, &info);
  char buf[12];
  strftime(buf, sizeof(buf), "%H:%M:%S", &info);
  return String(buf);
}

String link_painel() {
  return "http://" + WiFi.localIP().toString() + "/";
}

String texto_ultimo_alerta() {
  if (!alerta_ja_enviado) return "nenhum";
  if (ultimo_alerta_epoch == 0) return "enviado (hora indisponível)";
  return formata_hora(ultimo_alerta_epoch);
}

String monta_status_radar() {
  EstadoRadar s;
  radarCopiaEstado(s);

  String situacao;
  if (s.fase != RADAR_FASE_AO_VIVO) {
    situacao = "⏳ Calibrando... " + String((int)(s.prog * 100)) + "% (mantenha o ambiente parado)";
  } else if (s.alerta) {
    situacao = "🔴 Movimento detectado agora";
  } else {
    situacao = "🟢 Sem movimento";
  }

  String msg = "📡 Radar\n";
  msg += "Estado: " + String(s.armado ? "🛡️ ARMADO" : "🛌 DESARMADO") + "\n";
  msg += "Situação: " + situacao + "\n";
  msg += "Pacotes/s: " + String(s.pps) + "\n";
  msg += "Último alerta enviado: " + texto_ultimo_alerta() + "\n";
  msg += "Painel: " + link_painel();
  if (s.fase == RADAR_FASE_AO_VIVO && s.pps < 30) {
    msg += "\n⚠️ Poucos pacotes por segundo: a leitura pode estar pouco confiável.";
  }
  return msg;
}

void envia_alerta(uint16_t extras) {
  String proxima;
  if (hora_valida()) {
    proxima = formata_hora(time(nullptr) + RADAR_COOLDOWN_S);
  } else {
    proxima = "em " + String(RADAR_COOLDOWN_S / 60) + " min";
  }

  String msg = "🚨 *ALERTA DE MOVIMENTO DETECTADO!* 🚨\n\n";
  msg += "O radar interceptou atividade na área.\n";
  if (extras > 0) {
    msg += "📊 *Atividade no cooldown:* " + String(extras) + " novo(s) pico(s) registrado(s).\n";
  }
  msg += "⏳ *Próximo alerta liberado após:* " + proxima + "\n\n";
  msg += "Acompanhe os gráficos ao vivo no painel:\n" + link_painel();

  if (bot.sendMessage(chatID, msg, "Markdown")) {
    alerta_ja_enviado = true;
    ultimo_alerta_epoch = hora_valida() ? time(nullptr) : 0;
  } else {
    Serial.println("Falha ao enviar o alerta do radar ao Telegram");
  }
}

void liga_pc_wol() {
  byte packet_magic[102];
  for (int i = 0; i < 6; i++) {
    packet_magic[i] = 0xFF;
  }

  int indice_pacote = 6;
  for (int i = 0; i < 16; i++) {
    for (int a = 0; a < 6; a++) {
      packet_magic[indice_pacote] = MAC_ALVO[a];
      indice_pacote++;
    }
  }

  udp.beginPacket("255.255.255.255", 9);
  udp.write(packet_magic, 102);
  udp.endPacket();
}

void gerencia_mensagem(int numero_mensagens) {
  Serial.print("Carregando...");
  Serial.print(numero_mensagens);
  Serial.println(" mensagens");

  for (int i = 0; i < numero_mensagens; i++) {
    String id_remetente = String(bot.messages[i].chat_id);
    String nome_remetente = String(bot.messages[i].from_name);
    String texto = bot.messages[i].text;
    texto.toLowerCase();

    if (id_remetente != chatID) {
      Serial.printf("Acesso não autorizado\nNome: %s / ID: %s / Texto enviado: %s/",
                    nome_remetente.c_str(), id_remetente.c_str(), texto.c_str());
      bot.sendMessage(id_remetente, "Acesso negado!");
      continue;
    }

    if (texto == "start" || texto == "iniciar") {
      String hello_world = "Olá " + nome_remetente + "\n";
      hello_world += "🟢 ligar computador\n";
      hello_world += "🔴 desligar computador\n";
      hello_world += "🔍 status\n";
      hello_world += "🛡️ ativar radar\n";
      hello_world += "🛌 desativar radar\n";
      hello_world += "🔄 recalibrar radar\n";
      hello_world += "🎙️ gravar csi (contínuo, blocos de " + String(BLOCO_CONTINUO_S) + " s enviados ao S3)\n";
      hello_world += "🎙️ gravar csi 60 (uma vez, 5 a 300 s)\n";
      hello_world += "🛑 parar gravacao\n";
      hello_world += "☁️ teste s3\n";

      bot.sendMessage(chatID, hello_world, "");
    }
    else if (texto.startsWith("gravar csi")) {
      uint32_t segundos = 60;
      bool continuo = true;            // sem numero => coleta continua em blocos
      int espaco = texto.lastIndexOf(' ');
      if (espaco > 6) {
        int val = texto.substring(espaco + 1).toInt();
        if (val > 0) {                 // com numero => grava uma vez (limitado a 5..300 s)
          continuo = false;
          segundos = (val < 5) ? 5 : (val > 300 ? 300 : val);
        }
      }
      if (continuo) segundos = BLOCO_CONTINUO_S;
      // ~45 pacotes/s no pior caso; margem de 16 KB para o LittleFS.
      size_t livreFs = LittleFS.totalBytes() - LittleFS.usedBytes();
      size_t porSeg = sizeof(PacoteCSIBinario) * 45;
      size_t precisa = (size_t)segundos * porSeg + 16384;
      if (livreFs < precisa) {
        uint32_t maxSeg = livreFs > 16384 ? (uint32_t)((livreFs - 16384) / porSeg) : 0;
        String m = "Espaço insuficiente no LittleFS: livre " + String((unsigned long)(livreFs / 1024)) +
                   " KB, preciso de ~" + String((unsigned long)(precisa / 1024)) + " KB para " + String(segundos) + " s.";
        if (maxSeg >= 5) m += "\nTente: gravar csi " + String(maxSeg);
        bot.sendMessage(chatID, m, "");
      } else {
        // Avisa ANTES de iniciar: sendMessage() faz TLS (1-2 s) e, com a gravacao ligada, o buffer estouraria.
        String aviso;
        if (continuo) {
          aviso = "🎙️ Coleta contínua: blocos de " + String(segundos) + "s, cada um enviado ao S3.\n"
                  "Só aviso se algum envio falhar. O bot só responde entre os blocos: "
                  "'parar gravacao' (fica na fila até o fim do bloco) ou 'p' no Serial.";
        } else {
          aviso = "🎙️ Gravando CSI por " + String(segundos) + "s. Ao final envio automaticamente para o S3.";
          if (INTERVALO_BOT_GRAVANDO_MS == 0) aviso += "\nO bot fica mudo durante a gravação (para parar antes: 'p' no Serial).";
        }
        bot.sendMessage(chatID, aviso, "");
        modoContinuo = continuo;
        checarBotAntesDoProximoBloco = false;
        if (!gravadorIniciar(segundos, "/csi_coleta.bin")) {
          modoContinuo = false;
          bot.sendMessage(chatID, "Não foi possível iniciar (já existe uma gravação ativa ou falha no LittleFS; veja [GRAV] no Serial).", "");
        }
      }
    }
    else if (texto.indexOf("parar gravacao") != -1 || texto.indexOf("parar gravação") != -1) {
      bool eraContinuo = modoContinuo;
      modoContinuo = false;            // desliga o modo continuo mesmo na janela entre dois blocos
      checarBotAntesDoProximoBloco = false;
      if (gravadorAtivo()) {
        gravadorParar();
        bot.sendMessage(chatID, "🛑 Encerrando gravação e preparando envio para o S3...", "");
      } else if (eraContinuo) {
        bot.sendMessage(chatID, "🛑 Coleta contínua encerrada.", "");
      } else {
        bot.sendMessage(chatID, "Nenhuma gravação ativa no momento.", "");
      }
    }
    else if (texto.indexOf("recalibrar") != -1) {
      radarPedeRecalibracao();
      bot.sendMessage(chatID, "🔄 Recalibrando o radar por 60 segundos. Mantenha a área parada.", "");
    }

    else if (texto.indexOf("teste s3") != -1) {
      bot.sendMessage(chatID, "Gerando arquivo de 500 KB e testando upload S3...", "");

      const char* localTeste  = "/amostra_500kb.bin";
      const char* remoteTeste = "/csi-coleta/teste_esp/amostra_500kb.bin";

      File f = LittleFS.open(localTeste, FILE_WRITE);
      if (!f) {
        bot.sendMessage(chatID, "Falha ao criar arquivo no LittleFS.", "");
      } else {
        uint8_t buf[1024];
        memset(buf, 0x5A, sizeof(buf));
        size_t gravados = 0;
        for (int b = 0; b < 500; b++) {
          gravados += f.write(buf, sizeof(buf));
        }
        f.close();

        bool fsOk = (gravados == 500u * 1024u);
        if (!fsOk) {
          Serial.printf("[FS] teste: LittleFS gravou so %lu de %lu bytes (livre=%lu)\n",
                        (unsigned long)gravados, (unsigned long)(500u * 1024u),
                        (unsigned long)(LittleFS.totalBytes() - LittleFS.usedBytes()));
          bot.sendMessage(chatID, "O LittleFS só gravou " + String((unsigned long)gravados) + " de 512000 bytes: o teste de upload não é válido (veja [FS] no Serial).", "");
          LittleFS.remove(localTeste);
        }
        bool ok = fsOk && enviaArquivoS3Seguro(localTeste, remoteTeste);
        if (ok) {
          LittleFS.remove(localTeste);
          apagarArquivoNoS3(remoteTeste);
          bot.sendMessage(chatID, "Upload S3 OK! Veja o Serial Monitor para [MEM].", "");
        } else {
          bot.sendMessage(chatID, "Falha no upload S3. Veja o Serial Monitor.", "");
        }
      }
      
      }
    else if (texto.indexOf("desativar") != -1 && texto.indexOf("radar") != -1) {
      radarDefineArmado(false);
      bot.sendMessage(chatID, "🛌 Radar DESARMADO. Sistema em modo silencioso.", "");
    }
    else if (texto.indexOf("ativar") != -1 && texto.indexOf("radar") != -1) {
      if (modoContinuo) {              // devolve o controle ao radar
        modoContinuo = false;
        checarBotAntesDoProximoBloco = false;
        if (gravadorAtivo()) gravadorParar();
        bot.sendMessage(chatID, "🛑 Coleta contínua encerrada para ativar o radar.", "");
      }
      radarDefineArmado(true);
      String resposta = "🛡️ Radar ARMADO! Avisarei sobre movimentos.";
      EstadoRadar s;
      radarCopiaEstado(s);
      if (s.fase != RADAR_FASE_AO_VIVO) {
        resposta += "\n⏳ O radar ainda está calibrando; os alertas começam quando terminar.";
      }
      bot.sendMessage(chatID, resposta, "");
    }
    else if (texto.indexOf("status") != -1) {
      if (ip_pc[0] != 0) {
        bot.sendMessage(chatID, "Computador ligado!\nIP: " + ip_pc.toString(), "");
      } else {
        bot.sendMessage(chatID, "Sem resposta do computador", "");
      }
      bot.sendMessage(chatID, monta_status_radar() +
                      "\n💾 LittleFS livre: " + String((unsigned long)((LittleFS.totalBytes() - LittleFS.usedBytes()) / 1024)) + " KB" +
                      "\n🎙️ Coleta contínua: " + (modoContinuo ? "ligada" : "desligada"), "");
    }
    else if (texto.indexOf("desligar") != -1 && texto.indexOf("computador") != -1) {
      bot.sendMessage(chatID, "Procurando o computador na rede...", "");

      udp.beginPacket("255.255.255.255", 5000);
      udp.print("01110110 01101111 01100011 01100101 00100000 01100101 01110011 01110100 01100001 00100000 01100001 01110001 01110101 01101001 00111111 00001010");
      udp.endPacket();

      char mac_str[18];
      snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
               MAC_ALVO[0], MAC_ALVO[1], MAC_ALVO[2], MAC_ALVO[3], MAC_ALVO[4], MAC_ALVO[5]);
      String mac_esperado = String(mac_str);

      unsigned long tempo_inicio = millis();
      bool pc_encontrado = false;

      while (millis() - tempo_inicio < 2000) {
        int tamanho_pacote = udp.parsePacket();
        if (tamanho_pacote) {
          char resposta_buffer[255];
          int tamanho_lido = udp.read(resposta_buffer, 255);
          resposta_buffer[tamanho_lido] = '\0';
          String resposta = String(resposta_buffer);
          resposta.toUpperCase();

          if (resposta.indexOf("01100101 01110011 01110100 01101111 01110101 00100000 01100001 01110001 01110101 01101001 00001010") != -1 &&
              resposta.indexOf(mac_esperado) != -1) {
            ip_pc = udp.remoteIP();
            pc_encontrado = true;
            break;
          }
        }
      }

      if (pc_encontrado) {
        bot.sendMessage(chatID, "PC encontrado! Iniciando protocolo de desligamento...", "");

        int tentativas = 0;
        bool pc_ainda_ligado = true;

        while (pc_ainda_ligado && tentativas < 5) {
          tentativas++;
          bot.sendMessage(chatID, "Tentativa de desligamento " + String(tentativas) + "/5", "");

          udp.beginPacket(ip_pc, 5000);
          udp.print("01000100 01000101 01010011 01001100 01001001 01000111 01000001 01010010 01011111 01010000 01000011");
          udp.endPacket();

          for (int d = 0; d < 10; d++) {
            delay(1000);
          }

          udp.beginPacket("255.255.255.255", 5000);
          udp.print("01110110 01101111 01100011 01100101 00100000 01100101 01110011 01110100 01100001 00100000 01100001 01110001 01110101 01101001 00111111 00001010");
          udp.endPacket();

          unsigned long tempo_checagem = millis();
          pc_ainda_ligado = false;

          while (millis() - tempo_checagem < 2000) {
            int tamanho = udp.parsePacket();
            if (tamanho) {
              char resp_buf[255];
              int t_lido = udp.read(resp_buf, 255);
              resp_buf[t_lido] = '\0';
              String resp = String(resp_buf);
              resp.toUpperCase();

              if (resp.indexOf("01100101 01110011 01110100 01101111 01110101 00100000 01100001 01110001 01110101 01101001 00001010") != -1 &&
                  resp.indexOf(mac_esperado) != -1) {
                pc_ainda_ligado = true;
                break;
              }
            }
          }
        }

        if (pc_ainda_ligado) {
          bot.sendMessage(chatID, "Alerta: Após 5 tentativas, o PC ainda está respondendo na rede.", "");
        } else {
          bot.sendMessage(chatID, "Sucesso: O computador parou de responder e foi desligado.", "");
        }
      } else {
        bot.sendMessage(chatID, "Falha: Computador não respondeu ao ping inicial.", "");
      }
    }
    else if (texto.indexOf("ligar") != -1 && texto.indexOf("computador") != -1) {
      bot.sendMessage(chatID, "Comando recebido!\nLigando o computador", "");
      liga_pc_wol();
      delay(2000);
      bot.sendMessage(chatID, "\nComputador ligado!", "");
    }
  }
}

// Diagnostico do Telegram: digite 'd' no Serial Monitor. Faz getMe, getWebhookInfo e getUpdates
// na mao e mostra tempo de conexao TLS, tempo ate o 1o byte, status HTTP e o inicio do corpo.
static void diagTelegramRequisicao(const char* rotulo, const String& caminho) {
  client.stop();
  unsigned long t0 = millis();
  bool ok = client.connect("api.telegram.org", 443);
  unsigned long tConexao = millis() - t0;
  if (!ok) {
    Serial.printf("[DIAG] %s: connect FALHOU apos %lu ms | maxAlloc=%lu\n",
                  rotulo, tConexao, (unsigned long)ESP.getMaxAllocHeap());
    return;
  }
  client.print(String("GET /bot") + BOT_TOKEN + caminho +
               " HTTP/1.1\r\nHost: api.telegram.org\r\nConnection: close\r\n\r\n");
  unsigned long t1 = millis();
  unsigned long tPrimeiro = 0;
  String resp;
  while (millis() - t1 < 8000 && (client.connected() || client.available())) {
    while (client.available()) {
      if (!tPrimeiro) tPrimeiro = millis() - t1;
      char c = client.read();
      if (resp.length() < 900) resp += c;
    }
    delay(5);
  }
  unsigned long tTotal = millis() - t1;
  client.stop();

  int fimLinha = resp.indexOf("\r\n");
  String status = fimLinha > 0 ? resp.substring(0, fimLinha) : String("(sem resposta)");
  int ini = resp.indexOf("\r\n\r\n");
  String corpo = ini >= 0 ? resp.substring(ini + 4) : String("");
  if (corpo.length() > 300) corpo = corpo.substring(0, 300);
  Serial.printf("[DIAG] %s: conexao=%lu ms | 1o byte=%lu ms | total=%lu ms | %s\n",
                rotulo, tConexao, tPrimeiro, tTotal, status.c_str());
  Serial.printf("[DIAG] %s corpo: %s\n", rotulo, corpo.c_str());
}

static void diagnosticaTelegram() {
  Serial.println("[DIAG] ---- inicio ----");
  diagTelegramRequisicao("getMe", "/getMe");
  diagTelegramRequisicao("getWebhookInfo", "/getWebhookInfo");
  diagTelegramRequisicao("getUpdates", "/getUpdates?limit=1");
  Serial.println("[DIAG] ---- fim ----");
}

// getUpdates proprio (substitui bot.getUpdates). A biblioteca le so o que ja chegou e para no
// primeiro pedaco (JSON truncado => ret=0) e nao mostra nada do que ocorreu. Aqui: HTTP/1.1 com
// Connection: close, le ate o servidor fechar (ou 8 s), tolera resposta chunked e loga cada poll.
static int buscaAtualizacoes(long offset) {
  client.stop();
  unsigned long t0 = millis();
  if (!client.connect("api.telegram.org", 443)) {
    Serial.printf("[TG] connect FALHOU apos %lu ms | maxAlloc=%lu\n",
                  millis() - t0, (unsigned long)ESP.getMaxAllocHeap());
    return 0;
  }
  unsigned long tConexao = millis() - t0;

  client.print(String("GET /bot") + BOT_TOKEN + "/getUpdates?limit=1&offset=" + String(offset) +
               " HTTP/1.1\r\nHost: api.telegram.org\r\nConnection: close\r\n\r\n");

  const size_t CAP = 6144;
  char* buf = (char*)malloc(CAP);
  if (!buf) {
    client.stop();
    Serial.println("[TG] sem RAM para o buffer de resposta");
    return 0;
  }
  size_t len = 0;
  unsigned long t1 = millis();
  unsigned long tPrimeiro = 0;
  while (len < CAP - 1 && millis() - t1 < 8000 && (client.connected() || client.available())) {
    int n = client.available();
    if (n > 0) {
      if (!tPrimeiro) tPrimeiro = millis() - t1;
      size_t quer = (size_t)n < (CAP - 1 - len) ? (size_t)n : (CAP - 1 - len);
      int lido = client.read((uint8_t*)buf + len, quer);
      if (lido > 0) len += lido;
    } else {
      delay(5);
    }
  }
  unsigned long tTotal = millis() - t1;
  client.stop();
  buf[len] = '\0';

  char status[40] = "(sem resposta)";
  char* fimLinha = strstr(buf, "\r\n");
  if (len > 0 && fimLinha) {
    size_t n = fimLinha - buf;
    if (n >= sizeof(status)) n = sizeof(status) - 1;
    memcpy(status, buf, n);
    status[n] = '\0';
  }

  int resultado = 0;
  const char* motivo = "sem atualizacoes";
  char* ini = strchr(buf, '{');
  char* fim = strrchr(buf, '}');
  if (ini && fim && fim > ini) {
    fim[1] = '\0';
    DynamicJsonDocument doc(6144);
    DeserializationError err = deserializeJson(doc, ini);
    if (err) {
      motivo = "JSON invalido";
    } else if (!doc["ok"].as<bool>()) {
      motivo = "ok=false (token/409/webhook?)";
    } else {
      JsonArray res = doc["result"].as<JsonArray>();
      if (!res.isNull() && res.size() > 0) {
        JsonObject u = res[0];
        bot.last_message_received = u["update_id"].as<long>();
        JsonObject m = u["message"];
        if (m.isNull()) {
          motivo = "update que nao e mensagem (ignorado)";
        } else {
          bot.messages[0].update_id = bot.last_message_received;
          bot.messages[0].text = (const char*)(m["text"] | "");
          bot.messages[0].chat_id = m["chat"]["id"].as<String>();
          bot.messages[0].from_id = m["from"]["id"].as<String>();
          bot.messages[0].from_name = (const char*)(m["from"]["first_name"] | "");
          bot.messages[0].type = "message";
          motivo = "mensagem recebida";
          resultado = 1;
        }
      }
    }
    if (!resultado && strcmp(motivo, "sem atualizacoes") != 0) {
      Serial.printf("[TG] corpo: %.200s\n", ini);
    }
  } else {
    motivo = "sem JSON na resposta";
  }

  // Silencioso no caso normal (200 OK, sem novidades, rapido); 1 linha a cada 30 polls como "batimento".
  static uint16_t contaPolls = 0;
  bool normal = (resultado == 0) && strcmp(motivo, "sem atualizacoes") == 0 &&
                strstr(status, " 200") != NULL && tTotal < 3000;
  if (!normal || ++contaPolls >= 30) {
    contaPolls = 0;
    Serial.printf("[TG] conexao=%lu ms | 1o byte=%lu ms | total=%lu ms | bytes=%u | %s | %s\n",
                  tConexao, tPrimeiro, tTotal, (unsigned)len, status, motivo);
  }
  free(buf);
  return resultado;
}

void tarefaRadar(void *pvParameters) {
  for (;;) {
    csiLoop();
    vTaskDelay(1 / portTICK_PERIOD_MS);
  }
}

void setup() {
  pinMode(pino_led, OUTPUT);
  digitalWrite(pino_led, LOW);

  Serial.begin(115200);
  while (!Serial) {
    delay(10);
  }

  Serial.println("Iniciando o sistema (bot com radar)");

  gravadorSetup();
  if (!LittleFS.begin(true)) {
    Serial.println("[FS] Erro ao montar LittleFS.");
  } else {
    Serial.printf("[FS] total=%lu | usado=%lu | livre=%lu bytes\n",
                  (unsigned long)LittleFS.totalBytes(), (unsigned long)LittleFS.usedBytes(),
                  (unsigned long)(LittleFS.totalBytes() - LittleFS.usedBytes()));
  }

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("Conectando ao Wifi");

  while (WiFi.status() != WL_CONNECTED) {
    delay(500);
    Serial.print("estabilizando...");
  }

  Serial.println("");
  Serial.println("Wi-fi conectado com sucesso");
  Serial.println("Endereço IP: " + WiFi.localIP().toString());

  client.setInsecure();
  client.setHandshakeTimeout(8);   // handshake travado nao pode bloquear o loop por 120 s (padrao)
  ultimo_momento_visto = millis();

  // Hora de Fortaleza (UTC-3, sem horario de verao) para as mensagens do Telegram
  configTzTime("<-03>3", "pool.ntp.org", "time.google.com");

  csiSetup();
  xTaskCreatePinnedToCore(
    tarefaRadar,
    "TaskRadar",
    12288,
    NULL,
    1,
    NULL,
    0
  );

  painelSetup();
  Serial.println("Painel do radar: " + link_painel());

  // Diagnóstico inicial com Radar + Painel + Telegram prontos
  logMemoria("ESTAVEL");
}

void loop() {
  gravadorLoop();

  if (Serial.available()) {
    char c = Serial.read();
    if (c == 'd' || c == 'D') diagnosticaTelegram();
    else if (c == 'p' || c == 'P') {
      bool eraContinuo = modoContinuo;
      modoContinuo = false;            // 'p' encerra a sequencia inteira, nao so o bloco atual
      checarBotAntesDoProximoBloco = false;
      if (gravadorAtivo()) {
        gravadorParar();
        Serial.println("[GRAV] Parada pedida pelo Serial.");
      } else if (eraContinuo) {
        Serial.println("[GRAV] Coleta continua encerrada pelo Serial.");
      }
    }
  }

  uint32_t pkts = 0, desc = 0, tamBytes = 0;
  if (gravadorFinalizouPendenteEnvio(pkts, desc, tamBytes)) {
    radarTls(true);
    char remoto[80];
    snprintf(remoto, sizeof(remoto), "/csi-coleta/esp32/coleta_%lu.bin",
             (unsigned long)(hora_valida() ? time(nullptr) : millis()));

    bool ok = (tamBytes > 0) && enviaArquivoS3Seguro("/csi_coleta.bin", remoto);
    if (ok) {
      Serial.printf("[GRAV] Enviado ao S3: %s (%lu bytes)\n", remoto, (unsigned long)tamBytes);
      LittleFS.remove("/csi_coleta.bin");
      if (modoContinuo) {
        // nao inunda o Telegram a cada bloco; o proximo bloco so comeca depois de 1 poll do bot
        Serial.printf("[GRAV] Bloco continuo ok: %lu pacotes, %lu descartes\n", (unsigned long)pkts, (unsigned long)desc);
        checarBotAntesDoProximoBloco = true;
      } else {
        bot.sendMessage(chatID,
          "✅ Coleta enviada ao S3!\n"
          "Pacotes: " + String(pkts) + "\n"
          "Descartes: " + String(desc) + "\n"
          "Tamanho: " + String(tamBytes) + " bytes\n"
          "Arquivo: " + String(remoto), "");
      }
    } else {
      if (modoContinuo) {              // preserva o arquivo que falhou: para a sequencia para investigar
        modoContinuo = false;
        checarBotAntesDoProximoBloco = false;
        Serial.println("[GRAV] Coleta continua interrompida: bloco nao enviado (arquivo mantido no LittleFS).");
      }
      bot.sendMessage(chatID,
        (tamBytes == 0 ? String("⚠️ Gravação vazia: o LittleFS não gravou os dados (veja [GRAV] e [FS] no Serial). Nada foi enviado.") : "❌ Coleta salva no LittleFS (" + String(tamBytes) + " bytes), mas falhou o envio ao S3. Veja o Serial Monitor."), "");
    }
    radarTls(false);
  }
  // Log periódico de 1 em 1 minuto para acompanhar fragmentação e vazamentos
  static unsigned long ultimoLogMem = 0;
  if (millis() - ultimoLogMem >= 60000UL) {
    ultimoLogMem = millis();
    logMemoria("TICK-1MIN");
  }

  uint16_t extras = 0;
  // Durante a gravacao o alerta fica pendente (TLS bloquearia o loop e estouraria o buffer do gravador).
  if (!gravadorAtivo() && radarConsomeAlerta(extras)) {
    radarTls(true);
    envia_alerta(extras);
    radarTls(false);
  }

  if (!gravadorAtivo() && millis() - tuv > intervalo_varredura) {   // varredura do PC bloqueia ate 1 s
    tuv = millis();

    if (ip_pc[0] != 0) {
      if (tcpClient.connect(ip_pc, 5000)) {
        digitalWrite(pino_led, HIGH);
        tcpClient.stop();
      } else {
        digitalWrite(pino_led, LOW);
        ip_pc = IPAddress(0, 0, 0, 0);
      }
    } else {
      digitalWrite(pino_led, LOW);

      udp.beginPacket("255.255.255.255", 5000);
      udp.print("01110110 01101111 01100011 01100101 00100000 01100101 01110011 01110100 01100001 00100000 01100001 01110001 01110101 01101001 00111111 00001010");
      udp.endPacket();

      char mac_str[18];
      snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
               MAC_ALVO[0], MAC_ALVO[1], MAC_ALVO[2], MAC_ALVO[3], MAC_ALVO[4], MAC_ALVO[5]);
      String mac_esperado = String(mac_str);

      unsigned long tempo_escuta = millis();
      while (millis() - tempo_escuta < 1000) {
        delay(5);
        if (udp.parsePacket()) {
          char res_buf[255];
          int len = udp.read(res_buf, 255);
          res_buf[len] = '\0';
          String res = String(res_buf);
          res.toUpperCase();

          if (res.indexOf("01100101 01110011 01110100 01101111 01110101 00100000 01100001 01110001 01110101 01101001 00001010") != -1 &&
              res.indexOf(mac_esperado) != -1) {
            ip_pc = udp.remoteIP();
            Serial.print("PC Encontrado automaticamente! IP: ");
            Serial.println(ip_pc);
            break;
          }
        }
      }
    }
  }

  // Telegram: um getUpdates a cada INTERVALO_BOT_MS. Enquanto dura (TLS + respostas) o radar
  // suspende so o DNS; o ping continua e o CSI nao para.
  static unsigned long proximoPollBot = 0;
  static unsigned long tDebugBot = 0;
  const bool pollPermitido = !gravadorAtivo() || INTERVALO_BOT_GRAVANDO_MS > 0;
  if (pollPermitido && (long)(millis() - proximoPollBot) >= 0) {
    unsigned long inicioPoll = millis();
    radarTls(true);
    int conta_nova_mensagem = buscaAtualizacoes(bot.last_message_received + 1);
    int retPrimeiro = conta_nova_mensagem;
    unsigned long duracaoPoll = millis() - inicioPoll;
    while (conta_nova_mensagem) {
      gerencia_mensagem(conta_nova_mensagem);
      if (gravadorAtivo() && INTERVALO_BOT_GRAVANDO_MS == 0) break;   // nao faz outro poll TLS com a gravacao ligada
      conta_nova_mensagem = buscaAtualizacoes(bot.last_message_received + 1);
    }
    // Coleta continua: depois do poll (e se nenhum comando a desligou) abre o proximo bloco.
    if (checarBotAntesDoProximoBloco) {
      checarBotAntesDoProximoBloco = false;
      if (modoContinuo && !gravadorAtivo()) {
        size_t livreFs = LittleFS.totalBytes() - LittleFS.usedBytes();
        size_t precisa = (size_t)BLOCO_CONTINUO_S * sizeof(PacoteCSIBinario) * 45 + 16384;
        if (livreFs < precisa) {
          modoContinuo = false;
          bot.sendMessage(chatID, "⚠️ Coleta contínua encerrada: LittleFS com pouco espaço (" +
                          String((unsigned long)(livreFs / 1024)) + " KB livres).", "");
        } else if (!gravadorIniciar(BLOCO_CONTINUO_S, "/csi_coleta.bin")) {
          modoContinuo = false;
          bot.sendMessage(chatID, "⚠️ Coleta contínua encerrada: não foi possível iniciar o próximo bloco (veja [GRAV] no Serial).", "");
        }
      }
    }
    radarTls(false);
    proximoPollBot = millis() + (gravadorAtivo() ? INTERVALO_BOT_GRAVANDO_MS : INTERVALO_BOT_MS);

    if (millis() - tDebugBot >= 5000) {
      tDebugBot = millis();
      Serial.printf("[BOT] wifi=%d | ret=%d | last_id=%ld | poll=%lu ms | maxAlloc=%lu\n",
                    (int)WiFi.status(),
                    retPrimeiro,
                    (long)bot.last_message_received,
                    duracaoPoll,
                    (unsigned long)ESP.getMaxAllocHeap());
    }
  } else {
    delay(2);   // cede CPU entre os polls
  }
}