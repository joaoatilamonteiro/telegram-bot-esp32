"""Etapa 1: CSVs brutos de CSI -> features por janela (osc_p90, energia).

Porte de radar_features.h (janela 1000 ms, passo 500 ms, calibração 60 s, máscara 5 s).
Entrada : <extrair_features.dir_raw>/<padrao_csv>  (ts_unix, ts_ms, rssi, len, d0..d127)
Saída   : <extrair_features.saida>                 (data/processed/features_janelas.csv)
Parâmetros: params.yaml -> extrair_features. Sem gráficos nem barras de progresso.
"""

import sys
import time
from pathlib import Path

import numpy as np
import pandas as pd
import yaml

RAIZ = Path(__file__).resolve().parent.parent


def carregar_params():
    with open(RAIZ / "params.yaml", encoding="utf-8") as f:
        return yaml.safe_load(f)["extrair_features"]


def log(msg):
    print(f"[extrair_features] {msg}", flush=True)


# ------------------------------------------------------------------ carga
def carregar_csvs(dir_raw: Path, padrao: str, n_sub: int):
    """Lê os CSVs um a um (só guarda ts e amplitudes float32) e ordena cronologicamente."""
    arquivos = sorted(dir_raw.glob(padrao))
    if not arquivos:
        raise FileNotFoundError(f"Nenhum {padrao} em {dir_raw}")

    cols_d = [f"d{i}" for i in range(2 * n_sub)]
    dtypes = {c: np.float32 for c in cols_d}
    unix, ms, amps = [], [], []
    for arq in arquivos:
        df = pd.read_csv(arq, dtype=dtypes)
        df = df.dropna(subset=["ts_ms", "len"])
        df = df[df["len"] >= 2 * n_sub]
        t_unix = pd.to_numeric(df["ts_unix"], errors="coerce").fillna(0)
        t_ms = pd.to_numeric(df["ts_ms"], errors="coerce")
        ok = t_ms.notna().to_numpy()
        df, t_unix, t_ms = df[ok], t_unix[ok], t_ms[ok]
        bruto = df[cols_d].to_numpy(dtype=np.float32)
        pares = bruto.reshape(len(df), n_sub, 2)          # (imag, real) por subportadora
        amps.append(np.hypot(pares[:, :, 0], pares[:, :, 1]))
        unix.append(t_unix.to_numpy(dtype=np.int64))
        ms.append(t_ms.to_numpy(dtype=np.int64))
        del df, bruto, pares

    ts_unix = np.concatenate(unix)
    ts_ms = np.concatenate(ms)
    amps = np.concatenate(amps)
    if len(ts_ms) == 0:
        raise ValueError("Nenhum pacote válido (len >= 2*n_sub) nos CSVs.")

    # ts_unix desempata resets de millis(); lexsort é estável (mesma ordem do notebook)
    ordem = np.lexsort((ts_ms, ts_unix))
    if not np.array_equal(ordem, np.arange(len(ordem))):
        ts_unix, ts_ms, amps = ts_unix[ordem], ts_ms[ordem], amps[ordem]
    return len(arquivos), ts_unix, ts_ms, amps


def reconstruir_tempo_ms(ts_ms: np.ndarray, ts_unix: np.ndarray) -> np.ndarray:
    """Relógio monotônico em ms, mesmo se o ESP32 reiniciar entre arquivos (vetorizado)."""
    t = np.zeros(len(ts_ms), dtype=np.int64)
    if len(ts_ms) < 2:
        return t
    dt_ms = np.diff(ts_ms)
    dt_unix = np.maximum(0, np.diff(ts_unix) * 1000)
    passo = np.where((dt_ms >= 0) & (dt_ms < 60_000), dt_ms, np.where(dt_unix > 0, dt_unix, 50))
    t[1:] = np.cumsum(passo)
    return t


# ------------------------------------------------------------------ features
def calcular_medidas(amp_janela: np.ndarray, idx: np.ndarray):
    """Espelha radar::Detector::medidas()."""
    sub = amp_janela[:, idx]
    media_pkt = sub.mean(axis=1)
    denom = np.maximum(media_pkt, 1e-9)[:, None]
    x = sub / denom
    s = x.std(axis=0, ddof=0)                  # desvio populacional
    mm = media_pkt.mean()
    en = media_pkt.std(ddof=0) / max(mm, 1e-9)
    return s, float(en)


def extrair_features(ts_unix, ts_ms, amps, p) -> pd.DataFrame:
    t_ms = reconstruir_tempo_ms(ts_ms, ts_unix)
    t_ini = t_ms[0]
    fim_mascara = t_ini + p["mascara_ms"]
    fim_calib = t_ini + p["calib_ms"]

    # máscara de subportadoras (primeiros mascara_ms)
    sel = t_ms <= fim_mascara
    if sel.sum() < p["min_pkts"]:
        raise ValueError("Poucos pacotes nos primeiros segundos para calibrar a máscara.")
    col = amps[sel].mean(axis=0)
    idx = np.where(col > 0.2 * col.mean())[0]
    if len(idx) < 8:
        raise ValueError(f"Apenas {len(idx)} subportadoras válidas (mínimo 8).")
    log(f"máscara: {len(idx)}/{amps.shape[1]} subportadoras válidas")

    s_calib, en_calib = [], []
    meta, s_jan, en_jan = [], [], []
    t_list = t_ms.tolist()
    janela_ms, passo_ms, min_pkts = p["janela_ms"], p["passo_ms"], p["min_pkts"]
    max_janelas = p["max_janelas"]
    ultimo_calc = None
    esq = 0
    for dir_i, ts in enumerate(t_list):
        while esq < dir_i and (ts - t_list[esq]) >= janela_ms:
            esq += 1
        if ts < fim_mascara:
            continue
        if ultimo_calc is not None and (ts - ultimo_calc) < passo_ms:
            continue
        ultimo_calc = ts

        n_pkts = dir_i - esq + 1
        if n_pkts < min_pkts:
            continue

        s, en = calcular_medidas(amps[esq:dir_i + 1], idx)
        if ts < fim_calib:
            s_calib.append(s)
            en_calib.append(en)
        else:
            if len(en_calib) < p["min_janelas_calib"]:
                raise ValueError(f"Poucas janelas de calibração ({len(en_calib)}).")
            meta.append((int(ts_unix[dir_i]), int(ts), n_pkts))
            s_jan.append(s)
            en_jan.append(en)
            if max_janelas and len(meta) >= max_janelas:
                break

    if not meta:
        raise ValueError("Nenhuma janela gerada após a calibração.")

    sd_base = np.maximum(np.mean(s_calib, axis=0), 1e-6)
    en_base = max(float(np.median(en_calib)), 1e-6)
    z = np.asarray(s_jan) / sd_base
    osc_p90 = np.percentile(z, 90, axis=1).astype(np.float64)
    energia = np.asarray(en_jan, dtype=np.float64) / en_base

    return pd.DataFrame({
        "ts_unix": [m[0] for m in meta],
        "ts_ms_rel": [m[1] for m in meta],
        "n_pacotes": [m[2] for m in meta],
        "osc_p90": osc_p90,
        "energia": energia,
    })


def main():
    t0 = time.time()
    p = carregar_params()
    n_arq, ts_unix, ts_ms, amps = carregar_csvs(RAIZ / p["dir_raw"], p["padrao_csv"], p["n_sub"])
    log(f"{n_arq} arquivos, {len(ts_ms)} pacotes válidos")

    feats = extrair_features(ts_unix, ts_ms, amps, p)
    saida = RAIZ / p["saida"]
    saida.parent.mkdir(parents=True, exist_ok=True)
    feats.to_csv(saida, index=False)
    log(f"{len(feats)} janelas pós-calibração -> {p['saida']} "
        f"(osc_p90 média={feats['osc_p90'].mean():.3f}, energia média={feats['energia'].mean():.3f}) "
        f"[{time.time() - t0:.0f} s]")


if __name__ == "__main__":
    try:
        main()
    except Exception as e:                      # saída limpa e código != 0 para o DVC/CI
        print(f"[extrair_features] ERRO: {e}", file=sys.stderr)
        sys.exit(1)
