#include "gravador_csi.h"
#include <LittleFS.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static const size_t CAPACIDADE_BUFFER = 8192; // 8 KB alocados somente durante a gravacao
// Bloco de escrita no LittleFS: 1 KB e o tamanho que ja funciona no comando "teste s3".
// (512 B e exatamente o cache_size do littlefs; evitamos esse tamanho.)
static const size_t BLOCO_ESCRITA = 1024;
static const size_t LIMIAR_FLUSH  = 2048;
// Roda 4 escritas de teste (16/128/512/1024 B) num arquivo auxiliar ao iniciar cada coleta e
// imprime errno. Desligue (false) quando o problema estiver resolvido.
static const bool DIAGNOSTICO_NO_INICIO = true;

static uint8_t* volatile bufferRam = nullptr;

static volatile size_t headBuf = 0;
static volatile size_t tailBuf = 0;

static portMUX_TYPE muxGravador = portMUX_INITIALIZER_UNLOCKED;

static volatile bool gravando = false;
static volatile bool envioPendente = false;
static volatile uint32_t fimGravacaoMs = 0;
static volatile uint32_t qtdPacotes = 0;
static volatile uint32_t qtdDescartes = 0;
static uint32_t totalBytesArquivo = 0;
static bool erroEscrita = false;

static File arquivoColeta;
static String caminhoAtual = "/csi_coleta.bin";

static size_t bytesDisponiveis() {
  if (headBuf >= tailBuf) return headBuf - tailBuf;
  return CAPACIDADE_BUFFER - (tailBuf - headBuf);
}

static size_t bytesLivres() {
  return (CAPACIDADE_BUFFER - 1) - bytesDisponiveis();
}

static unsigned long fsLivre() {
  return (unsigned long)(LittleFS.totalBytes() - LittleFS.usedBytes());
}

// Escreve N bytes num arquivo auxiliar, fecha, le o tamanho real e apaga. Mostra errno.
static void diagnosticoEscritaFs() {
  static const size_t tamanhos[] = {16, 128, 512, 1024};
  static const char* sonda = "/_sonda.bin";
  uint8_t buf[1024];
  memset(buf, 0x5A, sizeof(buf));

  for (size_t t = 0; t < sizeof(tamanhos) / sizeof(tamanhos[0]); t++) {
    size_t n = tamanhos[t];
    errno = 0;
    File f = LittleFS.open(sonda, FILE_WRITE);
    if (!f) {
      int e = errno;
      Serial.printf("[GRAV][DIAG] %4lu B: open FALHOU errno=%d (%s)\n",
                    (unsigned long)n, e, strerror(e));
      continue;
    }
    errno = 0;
    size_t w = f.write(buf, n);
    int eW = errno;
    errno = 0;
    f.flush();
    f.close();
    size_t real = 0;
    File c = LittleFS.open(sonda, "r");
    if (c) { real = c.size(); c.close(); }
    Serial.printf("[GRAV][DIAG] %4lu B: write=%lu errno=%d (%s) | no flash=%lu | %s\n",
                  (unsigned long)n, (unsigned long)w, eW, strerror(eW),
                  (unsigned long)real, (w == n && real == n) ? "OK" : "FALHOU");
    LittleFS.remove(sonda);
  }
}

void gravadorSetup() {
  headBuf = 0;
  tailBuf = 0;
  gravando = false;
  envioPendente = false;
}

bool gravadorIniciar(uint32_t duracaoSegundos, const char* caminhoLocal) {
  if (gravando) return false;
  if (duracaoSegundos < 5) duracaoSegundos = 5;
  if (duracaoSegundos > 300) duracaoSegundos = 300;

  if (!bufferRam) {
    bufferRam = (uint8_t*)malloc(CAPACIDADE_BUFFER);
    if (!bufferRam) {
      Serial.println("[GRAV] Sem RAM suficiente para alocar buffer de gravacao.");
      return false;
    }
  }

  caminhoAtual = caminhoLocal;
  if (LittleFS.exists(caminhoAtual)) LittleFS.remove(caminhoAtual);
  erroEscrita = false;
  Serial.printf("[GRAV] LittleFS: total=%lu | usado=%lu | livre=%lu bytes\n",
                (unsigned long)LittleFS.totalBytes(), (unsigned long)LittleFS.usedBytes(), fsLivre());

  if (DIAGNOSTICO_NO_INICIO) diagnosticoEscritaFs();

  errno = 0;
  arquivoColeta = LittleFS.open(caminhoAtual, FILE_WRITE);
  if (!arquivoColeta) {
    int e = errno;
    Serial.printf("[GRAV] Erro ao criar arquivo no LittleFS: errno=%d (%s)\n", e, strerror(e));
    free(bufferRam);
    bufferRam = nullptr;
    return false;
  }

  // Tudo o que e lento (flash) ja foi feito: so agora liga a captura, para nao perder pacotes no inicio.
  portENTER_CRITICAL(&muxGravador);
  headBuf = 0;
  tailBuf = 0;
  qtdPacotes = 0;
  qtdDescartes = 0;
  totalBytesArquivo = 0;
  envioPendente = false;
  fimGravacaoMs = millis() + (duracaoSegundos * 1000UL);
  gravando = true;
  portEXIT_CRITICAL(&muxGravador);

  Serial.printf("[GRAV] Iniciada coleta por %lu s -> %s\n",
                (unsigned long)duracaoSegundos, caminhoAtual.c_str());
  return true;
}

void gravadorParar() {
  if (!gravando) return;
  gravando = false;
}

bool gravadorAtivo() {
  return gravando;
}

bool gravadorFinalizouPendenteEnvio(uint32_t& totalPacotes, uint32_t& descartados, uint32_t& bytesGravados) {
  if (!envioPendente) return false;
  envioPendente = false;
  totalPacotes = qtdPacotes;
  descartados = qtdDescartes;
  bytesGravados = totalBytesArquivo;
  return true;
}

void IRAM_ATTR gravadorRegistrarPacote(int8_t rssi, const int8_t* dados, uint16_t len) {
  if (!gravando || !dados) return;

  PacoteCSIBinario pkt;
  pkt.ts_ms = millis();
  pkt.rssi = rssi;
  pkt.len = (len > 128) ? 128 : (uint8_t)len;
  memset(pkt.dados, 0, sizeof(pkt.dados));
  memcpy(pkt.dados, dados, pkt.len);

  const uint8_t* raw = (const uint8_t*)&pkt;
  const size_t tam = sizeof(PacoteCSIBinario);

  portENTER_CRITICAL(&muxGravador);
  // Rechecagem DENTRO da secao critica: gravadorLoop() pode ter liberado o buffer entre o teste acima e aqui.
  uint8_t* buf = bufferRam;
  if (!gravando || !buf) {
    // gravacao encerrando: ignora
  } else if (bytesLivres() < tam) {
    qtdDescartes++;
  } else {
    for (size_t i = 0; i < tam; i++) {
      buf[headBuf] = raw[i];
      headBuf = (headBuf + 1) % CAPACIDADE_BUFFER;
    }
    qtdPacotes++;
  }
  portEXIT_CRITICAL(&muxGravador);
}

// Escreve n bytes com checagem de escrita parcial. Em falha: loga errno e tenta reabrir em append (2x).
static bool escreverNoArquivo(const uint8_t* p, size_t n) {
  size_t off = 0;
  int tentativas = 0;
  while (off < n) {
    errno = 0;
    size_t w = arquivoColeta.write(p + off, n - off);
    int e = errno;
    if (w > 0) {
      off += w;
      totalBytesArquivo += w;
      continue;
    }
    Serial.printf("[GRAV] write()=0 (pediu %lu, acumulado=%lu, livre=%lu) errno=%d (%s) tentativa=%d\n",
                  (unsigned long)(n - off), (unsigned long)totalBytesArquivo, fsLivre(),
                  e, strerror(e), tentativas + 1);
    if (++tentativas > 2) return false;
    arquivoColeta.close();
    delay(20);
    arquivoColeta = LittleFS.open(caminhoAtual, FILE_APPEND);
    if (!arquivoColeta) {
      Serial.printf("[GRAV] reabrir em append FALHOU: errno=%d (%s)\n", errno, strerror(errno));
      return false;
    }
  }
  return true;
}

static void descarregarParaFlash(bool forcarTudo) {
  if (!arquivoColeta || !bufferRam) return;

  size_t disp;
  portENTER_CRITICAL(&muxGravador);
  disp = bytesDisponiveis();
  portEXIT_CRITICAL(&muxGravador);

  if (!forcarTudo && disp < LIMIAR_FLUSH) return;

  uint8_t tmp[BLOCO_ESCRITA];
  while (disp > 0) {
    size_t n = (disp > sizeof(tmp)) ? sizeof(tmp) : disp;

    portENTER_CRITICAL(&muxGravador);
    for (size_t i = 0; i < n; i++) {
      tmp[i] = bufferRam[tailBuf];
      tailBuf = (tailBuf + 1) % CAPACIDADE_BUFFER;
    }
    disp = bytesDisponiveis();
    portEXIT_CRITICAL(&muxGravador);

    if (!escreverNoArquivo(tmp, n)) {
      if (!erroEscrita) {
        erroEscrita = true;
        Serial.printf("[GRAV] ERRO de escrita no LittleFS (acumulado=%lu, livre=%lu). Gravacao interrompida.\n",
                      (unsigned long)totalBytesArquivo, fsLivre());
      }
      gravando = false;
      portENTER_CRITICAL(&muxGravador);
      tailBuf = headBuf;          // descarta o que sobrou no buffer
      portEXIT_CRITICAL(&muxGravador);
      break;
    }
  }
}

void gravadorLoop() {
  if (!gravando && !arquivoColeta) return;

  if (gravando && (int32_t)(millis() - fimGravacaoMs) >= 0) {
    gravando = false;
  }

  if (gravando) {
    descarregarParaFlash(false);
  } else {
    descarregarParaFlash(true);
    if (arquivoColeta) {
      arquivoColeta.flush();
      arquivoColeta.close();
    }

    // Tamanho REAL do arquivo no flash (o write() pode ter aceitado dados que nunca foram gravados).
    uint32_t bytesDriver = totalBytesArquivo;
    File chk = LittleFS.open(caminhoAtual, "r");
    totalBytesArquivo = chk ? (uint32_t)chk.size() : 0;
    if (chk) chk.close();
    Serial.printf("[GRAV] arquivo no LittleFS: %lu bytes (write() informou %lu)\n",
                  (unsigned long)totalBytesArquivo, (unsigned long)bytesDriver);
    if (totalBytesArquivo == 0) LittleFS.remove(caminhoAtual);   // nao deixa arquivo vazio ocupando o FS

    portENTER_CRITICAL(&muxGravador);
    uint8_t* ptr = bufferRam;
    bufferRam = nullptr;
    portEXIT_CRITICAL(&muxGravador);
    if (ptr) free(ptr);

    envioPendente = true;
    Serial.printf("[GRAV] Finalizado: %lu pacotes | %lu descartes | %lu bytes\n",
                  (unsigned long)qtdPacotes,
                  (unsigned long)qtdDescartes,
                  (unsigned long)totalBytesArquivo);
  }
}