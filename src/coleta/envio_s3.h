#pragma once
#include <Arduino.h>

/**
 * @brief Envia um arquivo armazenado no LittleFS para o bucket S3 do Hugging Face.
 *
 * Realiza autenticação AWS Signature V4, validação de certificado raiz (Amazon Root CA 1),
 * streaming em blocos de 8 KB e confirmação pós-envio via requisição HEAD (Content-Length).
 *
 * @param caminhoLocal     Caminho do arquivo no LittleFS (ex: "/coleta_001.bin").
 * @param caminhoRemotoS3  Caminho completo no bucket (ex: "/csi-coleta/2026-12-16/coleta_001.bin").
 * @return true            Upload HTTP 200 confirmado e tamanho no bucket idêntico ao arquivo local.
 * @return false           Falha de rede, timeout, erro HTTP ou divergência de tamanho (não apague o arquivo local).
 */
bool enviarArquivoParaS3(const char* caminhoLocal, const char* caminhoRemotoS3);

// Remove um objeto do bucket S3 no Hugging Face (requisição DELETE assinada com AWS SigV4).
// Retorna true se o servidor responder HTTP 200 ou 204.
bool apagarArquivoNoS3(const char* caminhoRemotoS3);