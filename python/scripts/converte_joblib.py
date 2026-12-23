"""Etapa 3: modelo_arvore.joblib -> src/decisao/modelo_arvore.h (para a ESP32).

Quality gate: o .h só é (atomicamente) sobrescrito se
  1) cv_f1_macro da destilação >= exportar_h.cv_f1_macro_min, e
  2) erro máximo do percurso exportado x sklearn <= exportar_h.erro_max.
Se algo falhar: mensagem em stderr, sys.exit(1) e o .h anterior fica intacto.

Uso (a partir da raiz):  python python/converte_joblib.py [modelo.joblib] [saida.h]
Parâmetros: params.yaml -> exportar_h
"""

import os
import sys
from pathlib import Path

import joblib
import numpy as np
import yaml

RAIZ = Path(__file__).resolve().parent.parent


def carregar_params():
    with open(RAIZ / "params.yaml", encoding="utf-8") as f:
        return yaml.safe_load(f)


def log(msg):
    print(f"[exportar_h] {msg}", flush=True)


def falhar(msg):
    print(f"[exportar_h] FALHA: {msg}", file=sys.stderr)
    print("[exportar_h] O .h anterior NÃO foi sobrescrito.", file=sys.stderr)
    sys.exit(1)


def fmt_float(v):
    """Número -> literal float do C.

    - "%.9g": 9 algarismos significativos bastam para reproduzir um float32 exatamente;
    - se o texto não tiver '.', 'e' ou 'E' (ex.: "2"), acrescenta ".0" para o C tratar como real;
    - o sufixo "f" faz o literal ser float (32 bits) e não double.
    Ex.: 3.96 -> "3.96f"; 2.0 -> "2.0f"; 1e-07 -> "1e-07f".
    """
    s = f"{float(v):.9g}"
    if not any(c in s for c in ".eE"):
        s += ".0"
    return s + "f"


def vetor(nome, tipo, valores, fmt):
    itens = ", ".join(fmt(v) for v in valores)
    return f"static const {tipo} {nome}[ARV_N] = {{{itens}}};\n"


def percurso(x, esq, dir_, feat, lim, prob):
    """Mesmo laço que o firmware vai executar."""
    n = 0
    while esq[n] != -1:
        n = esq[n] if x[feat[n]] <= lim[n] else dir_[n]
    return prob[n]


def pontos_por_folha(t, n_feat):
    """Um ponto no interior de cada folha: garante que TODA a árvore seja exercitada."""
    pts = []
    pilha = [(0, np.full(n_feat, -np.inf), np.full(n_feat, np.inf))]
    while pilha:
        n, lo, hi = pilha.pop()
        if t.children_left[n] == -1:
            ambos = np.isfinite(lo) & np.isfinite(hi)
            with np.errstate(invalid="ignore"):          # -inf + inf nos ramos sem limite
                pts.append(np.where(ambos, (lo + hi) / 2.0,
                           np.where(np.isfinite(lo), lo + 1.0,
                           np.where(np.isfinite(hi), hi - 1.0, 0.0))))
            continue
        f, th = int(t.feature[n]), float(t.threshold[n])
        hi_esq = hi.copy(); hi_esq[f] = min(hi[f], th)
        lo_dir = lo.copy(); lo_dir[f] = max(lo[f], th)
        pilha.append((int(t.children_left[n]), lo, hi_esq))
        pilha.append((int(t.children_right[n]), lo_dir, hi))
    return np.asarray(pts, dtype=np.float32)


def gerar_conteudo(pacote, p):
    """Valida o modelo e devolve (texto_do_h, resumo). Chama falhar() se não passar no gate."""
    modelo, nomes = pacote["modelo"], list(pacote["features"])
    t = modelo.tree_
    usadas_fw = set(p["features_firmware"])

    # --- gate 1: qualidade do modelo ---
    cv = pacote.get("cv_f1_macro_destilacao")
    if cv is None:
        falhar("o .joblib não traz 'cv_f1_macro_destilacao'.")
    if cv < p["cv_f1_macro_min"]:
        falhar(f"cv_f1_macro={cv:.4f} < mínimo {p['cv_f1_macro_min']}")

    # --- pré-condições do formato exportado ---
    if len(modelo.classes_) != 2:
        falhar(f"o exportador espera 2 classes (calmo/movimento); o modelo tem {len(modelo.classes_)}.")
    usadas = {nomes[i] for i in set(t.feature.tolist()) if i >= 0}
    if not usadas <= usadas_fw:
        falhar(f"a árvore usa features que a ESP não calcula: {sorted(usadas - usadas_fw)}")
    for nome in usadas_fw:
        if nome not in nomes:
            falhar(f"feature '{nome}' do firmware não existe no modelo ({nomes}).")

    esq = t.children_left.astype(int)
    dir_ = t.children_right.astype(int)
    feat = t.feature.astype(int)
    lim = t.threshold.astype(np.float32)
    prob = (t.value[:, 0, 1] / t.value[:, 0, :].sum(axis=1)).astype(np.float32)

    # --- gate 2: percurso exportado == sklearn, em amostras aleatórias + 1 ponto por folha ---
    rng = np.random.default_rng(p["seed"])
    n = p["n_amostras"]
    X = rng.uniform(0.0, 4.0, size=(n, len(nomes))).astype(np.float32)
    lo, hi = p["faixa_osc_p90"]
    X[:, nomes.index("osc_p90")] = rng.uniform(lo, hi, n)
    lo, hi = p["faixa_energia"]
    X[:, nomes.index("energia")] = rng.uniform(lo, hi, n)
    X = np.vstack([X, pontos_por_folha(t, len(nomes))])

    folhas = int((esq == -1).sum())
    cobertas = len(np.unique(modelo.apply(X)))
    esperado = modelo.predict_proba(X)[:, 1]
    obtido = np.array([percurso(x, esq, dir_, feat, lim, prob) for x in X])
    erro = float(np.abs(esperado - obtido).max())
    if erro > p["erro_max"]:
        falhar(f"exportação diverge do sklearn (erro máximo {erro:.3g} > {p['erro_max']:g})")

    linhas = [
        f"// Gerado por python/converte_joblib.py (modelo versao: {pacote.get('versao', '?')}). Não editar à mão.\n",
        "#pragma once\n#include <stdint.h>\n\n",
        f"#define ARV_N {t.node_count}\n",
    ]
    for nome in p["features_firmware"]:
        linhas.append(f"#define FEAT_{nome.upper()} {nomes.index(nome)}\n")
    linhas.append(f"#define ARV_N_FEATURES {len(nomes)}\n\n")
    linhas.append(vetor("ARV_ESQ", "int16_t", esq, lambda v: str(int(v))))
    linhas.append(vetor("ARV_DIR", "int16_t", dir_, lambda v: str(int(v))))
    linhas.append(vetor("ARV_FEAT", "int16_t", feat, lambda v: str(int(v))))
    linhas.append(vetor("ARV_LIM", "float", lim, fmt_float))
    linhas.append(vetor("ARV_PROB", "float", prob, fmt_float))

    resumo = {"nos": int(t.node_count), "folhas": folhas, "folhas_cobertas": cobertas,
              "amostras": len(X), "erro": erro, "cv": float(cv)}
    return "".join(linhas), resumo


def exportar(caminho_modelo, caminho_h, p):
    caminho_modelo, caminho_h = Path(caminho_modelo), Path(caminho_h)
    if not caminho_modelo.exists():
        falhar(f"modelo não encontrado: {caminho_modelo}")
    pacote = joblib.load(caminho_modelo)

    conteudo, r = gerar_conteudo(pacote, p)       # só chega aqui se passou nos dois gates

    caminho_h.parent.mkdir(parents=True, exist_ok=True)
    tmp = caminho_h.with_name(caminho_h.name + ".tmp")
    tmp.write_text(conteudo, encoding="utf-8")
    os.replace(tmp, caminho_h)                     # troca atômica: nunca fica .h pela metade
    log(f"OK: {r['nos']} nós, folhas cobertas {r['folhas_cobertas']}/{r['folhas']}, "
        f"{r['amostras']} amostras, erro máx vs sklearn={r['erro']:.2e}, cv_f1_macro={r['cv']:.4f} "
        f"-> {caminho_h}")


if __name__ == "__main__":
    params = carregar_params()
    p = params["exportar_h"]
    entrada = sys.argv[1] if len(sys.argv) > 1 else RAIZ / params["treinar"]["saida_modelo"]
    saida = sys.argv[2] if len(sys.argv) > 2 else RAIZ / p["saida"]
    try:
        exportar(entrada, saida, p)
    except SystemExit:
        raise
    except Exception as e:
        falhar(str(e))
