#include "envio_s3.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <LittleFS.h>
#include <time.h>
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "config/secrets.h"

// ============================================================================
// Configurações e Helpers Internos (isolados do escopo global)
// ============================================================================
namespace {
  // Endpoint S3 do Hugging Face Storage
  const char* S3_HOST    = "adomo74.s3.hf.co";
  const int   S3_PORT    = 443;
  const char* S3_REGION  = "us-east-1";
  const char* S3_SERVICE = "s3";

  // Parâmetros de streaming e limites de bloqueio de rede
  const size_t   CHUNK_SIZE          = 8192;  // 8 KB por envio TCP (equilíbrio RAM x throughput)
  const uint32_t TIMEOUT_CONEXAO_MS  = 5000;  // 5 s máximos para handshake TCP/TLS
  const uint32_t TIMEOUT_RESPOSTA_MS = 10000; // 10 s máximos aguardando resposta do servidor

  // Certificado raiz AWS (Amazon RSA 2048 M04 / Amazon Root CA 1)
  const char* ROOT_CA_PEM = R"EOF(
-----BEGIN CERTIFICATE-----
MIIEXjCCA0agAwIBAgITB3MSTyqVLj7Rili9uF0bwM5fJzANBgkqhkiG9w0BAQsF
ADA5MQswCQYDVQQGEwJVUzEPMA0GA1UEChMGQW1hem9uMRkwFwYDVQQDExBBbWF6
b24gUm9vdCBDQSAxMB4XDTIyMDgyMzIyMjYzNVoXDTMwMDgyMzIyMjYzNVowPDEL
MAkGA1UEBhMCVVMxDzANBgNVBAoTBkFtYXpvbjEcMBoGA1UEAxMTQW1hem9uIFJT
QSAyMDQ4IE0wNDCCASIwDQYJKoZIhvcNAQEBBQADggEPADCCAQoCggEBAM3pVR6A
lQOp4xe776FdePXyejgA38mYx1ou9/jrpV6Sfn+/oqBKgwhY6ePsQHHQayWBJdBn
v4Wz363qRI4XUh9swBFJ11TnZ3LqOMvHmWq2+loA0QPtOfXdJ2fHBLrBrngtJ/GB
0p5olAVYrSZgvQGP16Rf8ddtNyxEEhYm3HuhmNi+vSeAq1tLYJPAvRCXonTpWdSD
xY6hvdmxlqTYi82AtBXSfpGQ58HHM0hw0C6aQakghrwWi5fGslLOqzpimNMIsT7c
qa0GJx6JfKqJqmQQNplO2h8n9ZsFJgBowof01ppdoLAWg6caMOM0om/VILKaa30F
9W/r8Qjah7ltGVkCAwEAAaOCAVowggFWMBIGA1UdEwEB/wQIMAYBAf8CAQAwDgYD
VR0PAQH/BAQDAgGGMB0GA1UdJQQWMBQGCCsGAQUFBwMBBggrBgEFBQcDAjAdBgNV
HQ4EFgQUH1KSYVaCVH+BZtgdPQqqMlyH3QgwHwYDVR0jBBgwFoAUhBjMhTTsvAyU
lC4IWZzHshBOCggwewYIKwYBBQUHAQEEbzBtMC8GCCsGAQUFBzABhiNodHRwOi8v
b2NzcC5yb290Y2ExLmFtYXpvbnRydXN0LmNvbTA6BggrBgEFBQcwAoYuaHR0cDov
L2NydC5yb290Y2ExLmFtYXpvbnRydXN0LmNvbS9yb290Y2ExLmNlcjA/BgNVHR8E
ODA2MDSgMqAwhi5odHRwOi8vY3JsLnJvb3RjYTEuYW1hem9udHJ1c3QuY29tL3Jv
b3RjYTEuY3JsMBMGA1UdIAQMMAowCAYGZ4EMAQIBMA0GCSqGSIb3DQEBCwUAA4IB
AQA+1O5UsAaNuW3lHzJtpNGwBnZd9QEYFtxpiAnIaV4qApnGS9OCw5ZPwie7YSlD
ZF5yyFPsFhUC2Q9uJHY/CRV1b5hIiGH0+6+w5PgKiY1MWuWT8VAaJjFxvuhM7a/e
fN2TIw1Wd6WCl6YRisunjQOrSP+unqC8A540JNyZ1JOE3jVqat3OZBGgMvihdj2w
Y23EpwesrKiQzkHzmvSH67PVW4ycbPy08HVZnBxZ5NrlGG9bwXR3fNTaz+c+Ej6c
5AnwI3qkOFgSkg3Y75cdFz6pO/olK+e3AqygAcv0WjzmkDPuBjssuZjCHMC56oH3
GJkV29Di2j5prHJbwZjG1inU
-----END CERTIFICATE-----
)EOF";

  // --- Criptografia e Assinatura AWS Signature V4 ---

  String toHex(const uint8_t* data, size_t len) {
    String hexStr;
    hexStr.reserve(len * 2);
    char buf[3];
    for (size_t i = 0; i < len; i++) {
      snprintf(buf, sizeof(buf), "%02x", data[i]);
      hexStr += buf;
    }
    return hexStr;
  }

  void sha256String(const String& input, uint8_t output[32]) {
    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, (const unsigned char*)input.c_str(), input.length());
    mbedtls_sha256_finish(&ctx, output);
    mbedtls_sha256_free(&ctx);
  }

  void hmacSha256(const uint8_t* key, size_t keyLen, const String& data, uint8_t output[32]) {
    mbedtls_md_context_t ctx;
    mbedtls_md_init(&ctx);
    mbedtls_md_setup(&ctx, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1);
    mbedtls_md_hmac_starts(&ctx, key, keyLen);
    mbedtls_md_hmac_update(&ctx, (const unsigned char*)data.c_str(), data.length());
    mbedtls_md_hmac_finish(&ctx, output);
    mbedtls_md_free(&ctx);
  }

  // Gera o cabeçalho Authorization (AWS4-HMAC-SHA256) com UNSIGNED-PAYLOAD
  // para permitir streaming direto da Flash sem carregar o arquivo inteiro na RAM
  String gerarCabecalhoAuthorization(const char* metodoHttp, const char* objectPath,
                                     const char* amzDate, const char* dateStamp) {
    String canonicalHeaders =
      String("host:") + S3_HOST + "\n" +
      "x-amz-content-sha256:UNSIGNED-PAYLOAD\n" +
      "x-amz-date:" + amzDate + "\n";
    String signedHeaders = "host;x-amz-content-sha256;x-amz-date";

    String canonicalRequest =
      String(metodoHttp) + "\n" + objectPath + "\n\n" +
      canonicalHeaders + "\n" + signedHeaders + "\nUNSIGNED-PAYLOAD";

    uint8_t canonicalHash[32];
    sha256String(canonicalRequest, canonicalHash);

    String credentialScope = String(dateStamp) + "/" + S3_REGION + "/" + S3_SERVICE + "/aws4_request";
    String stringToSign =
      String("AWS4-HMAC-SHA256\n") + amzDate + "\n" + credentialScope + "\n" + toHex(canonicalHash, 32);

    String kSecret = String("AWS4") + HF_SECRET_KEY;
    uint8_t kDate[32], kRegion[32], kService[32], kSigning[32], sig[32];
    hmacSha256((const uint8_t*)kSecret.c_str(), kSecret.length(), String(dateStamp), kDate);
    hmacSha256(kDate, 32, String(S3_REGION), kRegion);
    hmacSha256(kRegion, 32, String(S3_SERVICE), kService);
    hmacSha256(kService, 32, String("aws4_request"), kSigning);
    hmacSha256(kSigning, 32, stringToSign, sig);

    return String("AWS4-HMAC-SHA256 Credential=") + HF_ACCESS_KEY + "/" + credentialScope +
           ", SignedHeaders=" + signedHeaders + ", Signature=" + toHex(sig, 32);
  }

  // --- Leitura HTTP Resiliente e Verificação Pós-Upload ---

  // Lê uma linha terminada em '\n' respeitando timeout estrito (evita travar em rede muda)
  bool lerLinhaHttpComTimeout(WiFiClient& client, String& outLine, uint32_t timeoutMs) {
    outLine = "";
    unsigned long inicio = millis();
    while (millis() - inicio < timeoutMs) {
      while (client.available()) {
        char c = client.read();
        if (c == '\n') {
          outLine.trim();
          return true;
        }
        if (c != '\r') {
          outLine += c;
        }
      }
      if (!client.connected() && !client.available()) {
        return outLine.length() > 0;
      }
      delay(1);
    }
    return false;
  }

  // Extrai o código numérico exato da linha de status (ex: "HTTP/1.1 200 OK" -> 200)
  int extrairCodigoHttp(const String& statusLine) {
    int p1 = statusLine.indexOf(' ');
    if (p1 == -1) return -1;
    int p2 = statusLine.indexOf(' ', p1 + 1);
    String codeStr = (p2 == -1) ? statusLine.substring(p1 + 1) : statusLine.substring(p1 + 1, p2);
    return codeStr.toInt();
  }

  // Consulta o objeto via HEAD após o PUT para garantir que o Content-Length remoto
  // corresponde exatamente ao tamanho do arquivo enviado (substitui ETag no Xet Storage)
  bool confirmarTamanhoNoBucket(const char* objectPath, size_t tamanhoEsperado) {
    struct tm timeinfo;
    if (!([&](){ time_t _t = time(nullptr); return _t > 1700000000 && gmtime_r(&_t, &timeinfo) != nullptr; }())) return false;

    char amzDate[17], dateStamp[9];
    strftime(amzDate, sizeof(amzDate), "%Y%m%dT%H%M%SZ", &timeinfo);
    strftime(dateStamp, sizeof(dateStamp), "%Y%m%d", &timeinfo);

    String auth = gerarCabecalhoAuthorization("HEAD", objectPath, amzDate, dateStamp);

    WiFiClientSecure client;
    client.setTimeout(TIMEOUT_CONEXAO_MS / 1000);
    client.setCACert(ROOT_CA_PEM);

    if (!client.connect(S3_HOST, S3_PORT, TIMEOUT_CONEXAO_MS)) {
      client.stop();
      return false;
    }

    client.print(String("HEAD ") + objectPath + " HTTP/1.1\r\n");
    client.print(String("Host: ") + S3_HOST + "\r\n");
    client.print(String("x-amz-date: ") + amzDate + "\r\n");
    client.print("x-amz-content-sha256: UNSIGNED-PAYLOAD\r\n");
    client.print(String("Authorization: ") + auth + "\r\n");
    client.print("Connection: close\r\n\r\n");

    String statusLine;
    if (!lerLinhaHttpComTimeout(client, statusLine, TIMEOUT_RESPOSTA_MS)) {
      client.stop();
      return false;
    }

    int code = extrairCodigoHttp(statusLine);
    size_t remoteLength = 0;

    while (true) {
      String header;
      if (!lerLinhaHttpComTimeout(client, header, 3000) || header.length() == 0) break;
      if (header.startsWith("Content-Length:") || header.startsWith("content-length:")) {
        String val = header.substring(15);
        val.trim();
        remoteLength = (size_t)val.toInt();
      }
    }
    client.stop();

    return (code == 200) && (remoteLength == tamanhoEsperado);
  }
}

// ============================================================================
// Interface Pública
// ============================================================================
bool enviarArquivoParaS3(const char* caminhoLocal, const char* caminhoRemotoS3) {
  // 1. Pré-condições: rede ativa, arquivo válido na Flash e relógio NTP sincronizado
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("[S3] Erro: Wi-Fi desconectado.");
    return false;
  }

  File file = LittleFS.open(caminhoLocal, FILE_READ);
  if (!file) {
    Serial.printf("[S3] Erro: Arquivo local nao encontrado (%s).\n", caminhoLocal);
    return false;
  }
  size_t tamanhoArquivo = file.size();
  if (tamanhoArquivo == 0) {
    file.close();
    Serial.println("[S3] Erro: Arquivo vazio.");
    return false;
  }

  struct tm timeinfo;
  if (!([&](){ time_t _t = time(nullptr); return _t > 1700000000 && gmtime_r(&_t, &timeinfo) != nullptr; }())) {
    file.close();
    Serial.println("[S3] Erro: Relogio NTP nao sincronizado.");
    return false;
  }

  // 2. Montagem da assinatura AWS SigV4
  char amzDate[17], dateStamp[9];
  strftime(amzDate, sizeof(amzDate), "%Y%m%dT%H%M%SZ", &timeinfo);
  strftime(dateStamp, sizeof(dateStamp), "%Y%m%d", &timeinfo);

  String auth = gerarCabecalhoAuthorization("PUT", caminhoRemotoS3, amzDate, dateStamp);

  // 3. Conexão TLS com validação de certificado raiz
  WiFiClientSecure tlsClient;
  tlsClient.setTimeout(TIMEOUT_CONEXAO_MS / 1000);
  tlsClient.setCACert(ROOT_CA_PEM);

  if (!tlsClient.connect(S3_HOST, S3_PORT, TIMEOUT_CONEXAO_MS)) {
    Serial.println("[S3] Erro: Falha/timeout na conexao TLS.");
    file.close();
    tlsClient.stop();
    return false;
  }
  tlsClient.setNoDelay(true);

  // 4. Envio dos cabeçalhos HTTP PUT
  tlsClient.print(String("PUT ") + caminhoRemotoS3 + " HTTP/1.1\r\n");
  tlsClient.print(String("Host: ") + S3_HOST + "\r\n");
  tlsClient.print(String("x-amz-date: ") + amzDate + "\r\n");
  tlsClient.print("x-amz-content-sha256: UNSIGNED-PAYLOAD\r\n");
  tlsClient.print(String("Content-Length: ") + (unsigned long)tamanhoArquivo + "\r\n");
  tlsClient.print(String("Authorization: ") + auth + "\r\n");
  tlsClient.print("Connection: close\r\n\r\n");

  // 5. Streaming Flash (LittleFS) -> Socket TLS em blocos de 8 KB
  static uint8_t buffer[CHUNK_SIZE];
  size_t enviados = 0;

  while (enviados < tamanhoArquivo) {
    size_t lidos = file.read(buffer, CHUNK_SIZE);
    if (lidos == 0) break;

    size_t escritos = tlsClient.write(buffer, lidos);
    if (escritos == 0 || WiFi.status() != WL_CONNECTED) {
      Serial.printf("[S3] Erro: Falha no streaming TCP (%lu/%lu bytes).\n",
                    (unsigned long)enviados, (unsigned long)tamanhoArquivo);
      file.close();
      tlsClient.stop();
      return false;
    }
    enviados += escritos;
  }
  file.close();

  // 6. Leitura da resposta HTTP e confirmação de integridade no bucket via HEAD
  String statusLine;
  if (!lerLinhaHttpComTimeout(tlsClient, statusLine, TIMEOUT_RESPOSTA_MS)) {
    Serial.println("[S3] Erro: Timeout aguardando resposta HTTP.");
    tlsClient.stop();
    return false;
  }

  int httpCode = extrairCodigoHttp(statusLine);
  tlsClient.stop();

  if (httpCode != 200 || enviados != tamanhoArquivo) {
    Serial.printf("[S3] Erro: Upload falhou (HTTP %d, enviados %lu/%lu).\n",
                  httpCode, (unsigned long)enviados, (unsigned long)tamanhoArquivo);
    return false;
  }

  if (!confirmarTamanhoNoBucket(caminhoRemotoS3, tamanhoArquivo)) {
    Serial.println("[S3] Aviso: PUT retornou 200, mas HEAD nao confirmou o tamanho exato.");
    return false;
  }

  Serial.printf("[S3] Upload confirmado (%lu bytes) -> %s\n",
                (unsigned long)tamanhoArquivo, caminhoRemotoS3);
  return true;
}

bool apagarArquivoNoS3(const char* caminhoRemotoS3) {
  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("ERRO: WI-FI desconectado");
    return false;
  }

  struct tm timeinfo;
  if (!([&](){ time_t _t = time(nullptr); return _t > 1700000000 && gmtime_r(&_t, &timeinfo) != nullptr; }())){
    Serial.println("ERRO: relogio NTP nao sincronizado");
    return false;
  }

  char amzDate[17], dateStamp[9];
  strftime(amzDate, sizeof(amzDate), "%Y%m%dT%H%M%SZ", &timeinfo);
  strftime(dateStamp, sizeof(dateStamp),"%Y%m%d", &timeinfo);
  String auth = gerarCabecalhoAuthorization("DELETE", caminhoRemotoS3, amzDate,dateStamp);

  WiFiClientSecure tlsClient;
  tlsClient.setTimeout(TIMEOUT_CONEXAO_MS/1000);
  tlsClient.setCACert(ROOT_CA_PEM);

  if (!tlsClient.connect(S3_HOST, S3_PORT, TIMEOUT_CONEXAO_MS)){
    Serial.println("S3 erro: falha/timeout na conexao TLS para DELETE");
    tlsClient.stop();
    return false;
  }

  tlsClient.print(String("DELETE ") + caminhoRemotoS3 + " HTTP/1.1\r\n");
  tlsClient.print(String("Host: ") + S3_HOST + "\r\n");
  tlsClient.print(String("x-amz-date: ") + amzDate + "\r\n");
  tlsClient.print("x-amz-content-sha256: UNSIGNED-PAYLOAD\r\n");
  tlsClient.print(String("Authorization: ") + auth + "\r\n");
  tlsClient.print("Connection: close\r\n\r\n");

  String statusLine;
  if (!lerLinhaHttpComTimeout(tlsClient, statusLine, TIMEOUT_RESPOSTA_MS)) {
    Serial.println("[S3] Erro: Timeout aguardando resposta do DELETE.");
    tlsClient.stop();
    return false;
  }

  int httpCode = extrairCodigoHttp(statusLine);
  tlsClient.stop();

  if (httpCode == 200 || httpCode == 204) {
    Serial.printf("[S3] Objeto removido do bucket (HTTP %d) -> %s\n", httpCode, caminhoRemotoS3);
    return true;
  }

  Serial.printf("[S3] Erro ao remover do bucket (HTTP %d) -> %s\n", httpCode, caminhoRemotoS3);
  return false;
}