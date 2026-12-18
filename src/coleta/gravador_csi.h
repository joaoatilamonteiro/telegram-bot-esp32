#pragma once
#include <Arduino.h>

// Estrutura fixa por pacote (134 bytes) para facilitar a leitura no Python (struct.unpack)
struct __attribute__((packed)) PacoteCSIBinario {
  uint32_t ts_ms;     // millis() no momento da captura
  int8_t   rssi;      // sinal RSSI em dBm
  uint8_t  len;       // tamanho real util (<= 128)
  int8_t   dados[128];
};

void gravadorSetup();
bool gravadorIniciar(uint32_t duracaoSegundos, const char* caminhoLocal = "/csi_coleta.bin");
void gravadorParar();
bool gravadorAtivo();
bool gravadorFinalizouPendenteEnvio(uint32_t& totalPacotes, uint32_t& descartados, uint32_t& bytesGravados);

// Chamado no callback CSI (Core 0): apenas copia para RAM, sem tocar na Flash
void gravadorRegistrarPacote(int8_t rssi, const int8_t* dados, uint16_t len);

// Chamado no loop() (Core 1): descarrega a RAM para o LittleFS e encerra no tempo certo
void gravadorLoop();
