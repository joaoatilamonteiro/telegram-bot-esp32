"""Etapa 2: features -> clustering (campeão) -> árvore de decisão destilada.

Entrada : <extrair_features.saida>      (data/processed/features_janelas.csv)
Saídas  : <treinar.saida_modelo>        (models/modelo_arvore.joblib)
          metrics/comparacao_clustering.csv, comparacao_destilacao.csv,
          resumo_clusters.json, metricas_treino.json
Parâmetros: params.yaml -> treinar. Sem gráficos, sem GPU/torch, sem barras de progresso.

Convenção: os clusters são renumerados por osc_p90 médio crescente, então o cluster 1 é
sempre o de MAIOR oscilação (movimento). O exportador usa P(classe 1) como probabilidade.
"""

import json
import sys
import time
from pathlib import Path

import joblib
import numpy as np
import pandas as pd
import sklearn
import yaml
from sklearn.cluster import KMeans
from sklearn.ensemble import IsolationForest
from sklearn.metrics import (
    calinski_harabasz_score,
    davies_bouldin_score,
    f1_score,
    make_scorer,
    silhouette_score,
)
from sklearn.mixture import GaussianMixture
from sklearn.model_selection import GridSearchCV, TimeSeriesSplit
from sklearn.neighbors import LocalOutlierFactor
from sklearn.preprocessing import StandardScaler
from sklearn.tree import DecisionTreeClassifier
from datetime import datetime

RAIZ = Path(__file__).resolve().parent.parent


def carregar_params():
    with open(RAIZ / "params.yaml", encoding="utf-8") as f:
        return yaml.safe_load(f)


def log(msg):
    print(f"[treinar_modelos] {msg}", flush=True)


# ------------------------------------------------------------------ candidatos
def candidatos_limpeza(p):
    seed = p["random_state"]
    c = {"sem_limpeza": lambda X: np.ones(len(X), dtype=bool)}
    for cont in p["isolation_forest_contaminacoes"]:
        c[f"isolation_forest_{round(cont * 100)}pct"] = lambda X, cont=cont: (
            IsolationForest(contamination=cont, random_state=seed).fit_predict(X) == 1)
    cont = p["lof_contaminacao"]
    c[f"lof_{round(cont * 100)}pct"] = lambda X: (
        LocalOutlierFactor(n_neighbors=p["lof_n_neighbors"], contamination=cont).fit_predict(X) == 1)
    return c


def candidatos_clustering(p):
    seed = p["random_state"]
    c = {}
    for k in p["k_list"]:
        c[f"kmeans_k{k}"] = (k, lambda Xn, k=k: KMeans(
            n_clusters=k, n_init=p["n_init"], random_state=seed).fit_predict(Xn))
        c[f"gmm_k{k}"] = (k, lambda Xn, k=k: GaussianMixture(
            n_components=k, random_state=seed).fit_predict(Xn))
    return c


def silhouette(X, labels, p):
    n = p["silhouette_sample_size"]
    if n is not None and n >= len(X):
        n = None
    return float(silhouette_score(X, labels, sample_size=n, random_state=p["random_state"]))


def renumerar_por_oscilacao(labels, X, idx_osc):
    """Cluster 0 = menor osc_p90 médio ... cluster k-1 = maior (movimento)."""
    ids = np.unique(labels)
    medias = np.array([X[labels == i, idx_osc].mean() for i in ids])
    lookup = np.zeros(int(ids.max()) + 1, dtype=int)
    lookup[ids[np.argsort(medias)]] = np.arange(len(ids))
    return lookup[labels]


# ------------------------------------------------------------------ principal
def main():
    params = carregar_params()
    p = params["treinar"]
    seed = p["random_state"]
    feats = p["features"]
    if "osc_p90" not in feats:
        raise ValueError("treinar.features precisa conter 'osc_p90' (usada para ordenar os clusters).")
    idx_osc = feats.index("osc_p90")
    dir_met = RAIZ / p["dir_metrics"]
    dir_met.mkdir(parents=True, exist_ok=True)

    # 1) carga
    caminho_feat = RAIZ / params["extrair_features"]["saida"]
    df_feat = pd.read_csv(caminho_feat)
    X_bruto = df_feat[feats].to_numpy(dtype=np.float32)
    log(f"{len(df_feat)} janelas carregadas ({', '.join(feats)})")

    # 2) benchmark limpeza x clustering
    t0 = time.time()
    X_pre = StandardScaler().fit_transform(X_bruto)
    resultados, melhor = [], None
    for nome_limp, fn_limp in candidatos_limpeza(p).items():
        mask_in = fn_limp(X_pre)
        X_limpo = X_bruto[mask_in]
        if len(X_limpo) < 50:
            continue
        pct_removido = 1.0 - len(X_limpo) / len(X_bruto)
        X_norm = StandardScaler().fit_transform(X_limpo)

        for nome_clu, (k, fn_clu) in candidatos_clustering(p).items():
            labels = fn_clu(X_norm)
            min_pct = np.bincount(labels, minlength=k).min() / len(labels)
            valido = bool(min_pct >= p["min_cluster_pct"])
            sil = silhouette(X_norm, labels, p)
            linha = {
                "limpeza": nome_limp, "clustering": nome_clu, "k": k,
                "pct_removido": round(pct_removido * 100, 2),
                "min_cluster_pct": round(min_pct * 100, 2),
                "valido": valido,
                "silhouette": round(sil, 4),
                "davies_bouldin": round(float(davies_bouldin_score(X_norm, labels)), 4),
                "calinski_harabasz": round(float(calinski_harabasz_score(X_norm, labels)), 2),
            }
            resultados.append(linha)
            if valido and (melhor is None or sil > melhor["silhouette"]):
                melhor = {**linha, "silhouette": sil, "mask": mask_in, "X_limpo": X_limpo, "labels": labels}

    comp_clu = pd.DataFrame(resultados).sort_values(
        ["valido", "silhouette", "davies_bouldin"], ascending=[False, False, True])
    comp_clu.to_csv(dir_met / "comparacao_clustering.csv", index=False)
    if melhor is None:
        raise RuntimeError("Nenhuma combinação válida (verifique treinar.min_cluster_pct).")
    log(f"benchmark: {len(resultados)} combinações ({int(comp_clu['valido'].sum())} válidas) "
        f"em {time.time() - t0:.0f} s | campeão {melhor['limpeza']}+{melhor['clustering']} "
        f"silhouette={melhor['silhouette']:.4f}")

    # 3) clusters (renumerados: 1 = maior oscilação) + resumo
    labels = renumerar_por_oscilacao(melhor["labels"], melhor["X_limpo"], idx_osc)
    df_cl = df_feat.loc[melhor["mask"]].reset_index(drop=True)
    df_cl["cluster"] = labels
    resumo = {}
    for cid, g in df_cl.groupby("cluster"):
        resumo[int(cid)] = {
            "janelas": int(len(g)),
            "pct": round(100.0 * len(g) / len(df_cl), 2),
            "osc_p90_media": round(float(g["osc_p90"].mean()), 4),
            "energia_media": round(float(g["energia"].mean()), 4),
            "ts_unix_min": int(g["ts_unix"].min()),
            "ts_unix_max": int(g["ts_unix"].max()),
        }
    (dir_met / "resumo_clusters.json").write_text(
        json.dumps(resumo, ensure_ascii=False, indent=2), encoding="utf-8")
    log("clusters: " + " | ".join(f"{c}={r['pct']}% (osc_p90={r['osc_p90_media']})" for c, r in resumo.items()))

    # 4) destilação: árvore imitando os clusters (TimeSeriesSplit preserva a ordem temporal)
    scorer = make_scorer(f1_score, average="macro", zero_division=0)
    gs = GridSearchCV(
        DecisionTreeClassifier(random_state=seed), p["grade"], scoring=scorer,
        cv=TimeSeriesSplit(n_splits=p["n_splits"]), n_jobs=p["n_jobs"], refit=True)
    gs.fit(melhor["X_limpo"], labels)
    res = pd.DataFrame(gs.cv_results_)[
        ["param_max_depth", "param_min_samples_leaf", "mean_test_score", "std_test_score", "rank_test_score"]
    ].sort_values("rank_test_score")
    res.to_csv(dir_met / "comparacao_destilacao.csv", index=False)
    cv_f1 = float(gs.best_score_)
    log(f"destilação: {gs.best_params_} cv_f1_macro={cv_f1:.4f} "
        f"({gs.best_estimator_.tree_.node_count} nós)")

    # 5) artefatos
    versao = (f"{melhor['limpeza']}+{melhor['clustering']}_d{gs.best_params_['max_depth']}"
              f"_l{gs.best_params_['min_samples_leaf']}")
    artefato = {
        "modelo": gs.best_estimator_,
        "features": feats,
        "versao": versao,
        "limpeza": melhor["limpeza"],
        "clustering": melhor["clustering"],
        "k": melhor["k"],
        "silhouette": melhor["silhouette"],
        "cv_f1_macro_destilacao": cv_f1,
        "resumo_clusters": resumo,
        "versao_sklearn": sklearn.__version__,
    }
    caminho_modelo = RAIZ / p["saida_modelo"]
    caminho_modelo.parent.mkdir(parents=True, exist_ok=True)
    joblib.dump(artefato, caminho_modelo)

    carimbo = datetime.now().strftime("%Y-%m-%d_%Hh%Mm%Ss")
    nome_versionado = f"modelo_arvore_{carimbo}_{versao}.joblib"
    caminho_versionado = caminho_modelo.parent / nome_versionado
    joblib.dump(artefato, caminho_versionado)
    log(f"cópia versionada salva: {caminho_versionado.name}")

    (dir_met / "metricas_treino.json").write_text(json.dumps({
        "janelas": int(len(df_feat)),
        "limpeza": melhor["limpeza"],
        "clustering": melhor["clustering"],
        "k": int(melhor["k"]),
        "silhouette": round(melhor["silhouette"], 4),
        "silhouette_sample_size": p["silhouette_sample_size"],
        "davies_bouldin": melhor["davies_bouldin"],
        "calinski_harabasz": melhor["calinski_harabasz"],
        "max_depth": int(gs.best_params_["max_depth"]),
        "min_samples_leaf": int(gs.best_params_["min_samples_leaf"]),
        "nos_arvore": int(gs.best_estimator_.tree_.node_count),
        "cv_f1_macro": round(cv_f1, 4),
        "versao_sklearn": sklearn.__version__,
    }, ensure_ascii=False, indent=2), encoding="utf-8")
    log(f"salvo: {p['saida_modelo']} + {p['dir_metrics']}/ (versão {versao})")


if __name__ == "__main__":
    try:
        main()
    except Exception as e:
        print(f"[treinar_modelos] ERRO: {e}", file=sys.stderr)
        sys.exit(1)
