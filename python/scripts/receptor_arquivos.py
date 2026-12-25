import os
import re
import shutil
import time
from datetime import datetime, timezone, timedelta
from pathlib import Path
import struct
import boto3
from dotenv import load_dotenv
import csv
import sys



formato_pacote = "<IbB128b" #tem explicacao sobre essa "chave" em um txt na mesma pasta
tamanho_pacote = struct.calcsize(formato_pacote) #134 bytes

base_dir = Path(__file__).resolve().parent.parent
load_dotenv(base_dir / ".env")

endpoint_url = os.getenv("S3_ENDPOINT_URL") or None
bucket = os.environ["S3_BUCKET"]
prefix = os.getenv("S3_PREFIX", "csi-coleta/esp32/")
region = os.getenv("S3_REGION", "us-east-1")
poll_interval = int(os.getenv("POLL_INTERVAL_S", "5"))

raw_dir = base_dir / "data" / "raw"
processed_dir = base_dir / "data" / "processed"
csvs_archives = base_dir / "data" / "csvs_archives"
modelos_dir = base_dir / "modelos"
estado_file = base_dir / "data" / "baixados.txt"

max_linhas_csv = 943_718
cabecalho_csv = ["ts_unix", "ts_ms", "rssi", "len"]
for i in range (128):
    cabecalho_csv.append(f"d{i}")


raw_dir.mkdir(parents=True, exist_ok=True)
processed_dir.mkdir(parents=True, exist_ok=True)
modelos_dir.mkdir(parents=True, exist_ok=True)
csvs_archives.mkdir(parents = True, exist_ok = True)

tz_fortaleza = timezone(timedelta(hours=-3))

re_timestamp = re.compile(r"coleta_(\d+)\.bin$")
re_parte_csv = re.compile(r"csi_parte_(\d+)\.csv$")



def criar_cliente_s3():
    return boto3.client(
        "s3",
        endpoint_url=endpoint_url,
        aws_access_key_id=os.environ["S3_ACCESS_KEY"],
        aws_secret_access_key=os.environ["S3_SECRET_KEY"],
        region_name=region,
    )

def ler_pacote_bin(caminho: Path) -> list [dict]:
    conteudo = caminho.read_bytes()
    resto = len(conteudo)%tamanho_pacote
    if resto !=0:
        print(f"AVISO\n{caminho.name}:{resto} byte sobrando no final serão descartados")
        conteudo = conteudo[:-resto]

    pacotes = []
    for item in struct.iter_unpack(formato_pacote, conteudo):
        ts_ms, rssi, length =item[0], item[1], item[2]
        length_valido = min(length, 128)
        dados_csi = item[3: 3 +length_valido]

        pacotes.append({
            "ts_ms":ts_ms,
            "rssi": rssi,
            "len":length_valido,
            "dados":dados_csi
        })
    return pacotes



def carregar_baixados() -> set[str]:
    if not estado_file.exists():
        return set()
    return set(estado_file.read_text(encoding="utf-8").splitlines())

def obter_ultimo_ts_csv() -> int:
    """Maior ts_unix do ÚLTIMO csi_parte_*.csv (0 se não houver arquivo/registro válido)."""
    partes = []
    for arq in csvs_archives.glob("csi_parte_*.csv"):
        m = re_parte_csv.match(arq.name)
        if m:
            partes.append((int(m.group(1)), arq))
    if not partes:
        return 0

    partes.sort(key=lambda x: x[0])
    _, ultimo_arq = partes[-1]

    maior = 0
    with ultimo_arq.open("r", encoding="utf-8", newline="") as f:
        next(f, None)  # cabeçalho
        for linha in f:
            ts = linha.partition(",")[0].strip()
            if ts.isdigit():
                maior = max(maior, int(ts))
    return maior


def registrar_baixado(chave: str):
    with estado_file.open("a", encoding="utf-8") as f:
        f.write(chave + "\n")

def extrair_ts_unix(nome: str) -> str:
    m = re_timestamp.search(nome)
    return m.group(1) if m else ""


def contar_linhas_dados(caminho_csv: Path) -> int:
    if not caminho_csv.exists():
        return 0
    with caminho_csv.open("r", encoding="utf-8", newline="") as f:
        total = sum(1 for _ in f)
    return max(0, total - 1)

def obter_csv_atual() -> tuple[Path, int]:
    arquivos = []
    for arq in csvs_archives.glob("csi_parte_*.csv"):
        m = re_parte_csv.match(arq.name)
        if m:
            arquivos.append((int(m.group(1)), arq))

    if not arquivos:
        return csvs_archives / "csi_parte_001.csv", 0

    arquivos.sort(key=lambda x: x[0])
    ultimo_num, ultimo_arq = arquivos[-1]
    linhas = contar_linhas_dados(ultimo_arq)

    if linhas >= max_linhas_csv:
        return csvs_archives / f"csi_parte_{ultimo_num + 1:03d}.csv", 0

    return ultimo_arq, linhas



def salvar_pacotes_csv(nome_arquivo: str, pacotes: list[dict]):
    ts_unix = extrair_ts_unix(nome_arquivo)
    caminho_csv, linhas_atuais = obter_csv_atual()

    indice = 0
    while indice < len(pacotes):
        if linhas_atuais >= max_linhas_csv:
            m = re_parte_csv.match(caminho_csv.name)
            prox_num = (int(m.group(1)) + 1) if m else 1
            caminho_csv = csvs_archives / f"csi_parte_{prox_num:03d}.csv"
            linhas_atuais = 0

        novo_arquivo = not caminho_csv.exists()
        espaco_restante = max_linhas_csv - linhas_atuais
        lote = pacotes[indice : indice + espaco_restante]

        with caminho_csv.open("a", encoding="utf-8", newline="") as f:
            writer = csv.writer(f)
            if novo_arquivo:
                writer.writerow(cabecalho_csv)

            for p in lote:
                dados_pad = list(p["dados"]) + [""] * (128 - len(p["dados"]))
                writer.writerow([ts_unix, p["ts_ms"], p["rssi"], p["len"], *dados_pad])

        print(f"    -> Gravados {len(lote)} pacotes em {caminho_csv.relative_to(base_dir)}")
        indice += len(lote)
        linhas_atuais += len(lote)


def formatar_hora_arquivo(nome: str) -> str:
    m = re_timestamp.search(nome)
    if not m:
        return "timestamp desconhecido"
    ts = int(m.group(1))
    if ts < 1_700_000_000:
        return f"millis={ts}"
    dt = datetime.fromtimestamp(ts, tz=tz_fortaleza)
    return dt.strftime("%d/%m/%Y %H:%M:%S")


def processar_arquivo(caminho_raw: Path, modelo=None) -> bool:
    """Processa o .bin em data/raw/. Retorne True para mover para data/processed/."""
    tamanho = caminho_raw.stat().st_size
    pacotes = ler_pacote_bin(caminho_raw)

    if not pacotes:
        print(f"AVISO!\n{caminho_raw.name}-({tamanho}bytes) não contém pacotes completos")
        return False

    primeiro = pacotes[0]
    ultimo = pacotes[-1]
    duracao_ms = ultimo["ts_ms"] - primeiro["ts_ms"]
    rssi_medio = sum(p["rssi"] for p in pacotes) / len(pacotes)

    print(
        f"    -> {caminho_raw.name}: {len(pacotes)} pacotes | "
        f"{duracao_ms / 1000:.2f}s | RSSI médio: {rssi_medio:.1f} dBm | "
        f"1º pacote len={primeiro['len']}"
    )
    salvar_pacotes_csv(caminho_raw.name, pacotes)

    # Aqui entra o cálculo de features (radar_features.h) e a inferência com `modelo`
    return True


def mover_para_processed(caminho_raw: Path):
    destino = processed_dir / caminho_raw.name
    shutil.move(str(caminho_raw), str(destino))
    print(f"    -> Movido para {destino.relative_to(base_dir)}")



def main():
    uma_vez = "--uma-vez" in sys.argv
    s3 = criar_cliente_s3()
    baixados = carregar_baixados()
    print(f"Receptor iniciado. Monitorando s3://{bucket}/{prefix}")
    print(f"RAW: {raw_dir} | PROCESSED: {processed_dir} | CSVs: {csvs_archives} | MODELOS: {modelos_dir}")
    ultimo_ts = obter_ultimo_ts_csv()
    if ultimo_ts > 0:
        ultimo_ts_txt = datetime.fromtimestamp(ultimo_ts, tz=tz_fortaleza).strftime("%d/%m/%Y %H:%M:%S")
    else:
        ultimo_ts_txt = "nenhum registro nos CSVs"
    print(f"maior ts_unix nos CSVs: {ultimo_ts} ({ultimo_ts_txt}) | {len(baixados)} itens em baixados.txt")


    while True:
        novos = 0
        pulados = 0
        try:
            paginator = s3.get_paginator("list_objects_v2")
            for page in paginator.paginate(Bucket=bucket, Prefix=prefix):
                for obj in page.get("Contents", []):
                    chave = obj["Key"]
                    if not chave.endswith(".bin") or chave in baixados:
                        continue

                    nome = Path(chave).name
                    ts_str = extrair_ts_unix(nome)
                    if ts_str and ultimo_ts > 0 and int(ts_str) <= ultimo_ts:
                        pulados += 1
                        continue
                    destino_raw = raw_dir / nome
                    print(f"[NOVO] {nome} ({formatar_hora_arquivo(nome)}) | {obj['Size']} bytes")

                    # 1. Baixa para data/raw/
                    s3.download_file(bucket, chave, str(destino_raw))
                    registrar_baixado(chave)
                    baixados.add(chave)
                    if ts_str:
                        ultimo_ts = max(ultimo_ts, int(ts_str))
                    novos += 1

                    # 2. Processa e, se der certo, move para data/processed/
                    if processar_arquivo(destino_raw):
                        mover_para_processed(destino_raw)

        except Exception as e:
            print(f"[ERRO] Falha ao consultar/baixar do S3: {e}")
            if uma_vez:
                sys.exit(1)

        if uma_vez:
            print(f"Finalizado: {novos} arquivo(s) novo(s) baixado(s) e convertido(s) | "
                  f"{pulados} arquivo(s) antigo(s) pulado(s).")
            return

        time.sleep(poll_interval)
if __name__ == "__main__":
    main()