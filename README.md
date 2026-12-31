# trace-whatif-cpp

[![CI](https://github.com/C12V/trace-whatif-cpp/actions/workflows/ci.yml/badge.svg)](https://github.com/C12V/trace-whatif-cpp/actions/workflows/ci.yml)

Motor contrafactual em C++20 para traces distribuídos (OTLP JSON, Jaeger JSON, Zipkin v2 e NDJSON), sem dependências externas. Reconstroi o DAG causal de cada requisicao via poset de intervalos com redução transitiva (diagrama de Hasse), calcula caminho crítico e teto de economia por efeito sombra (incluindo self-time de nos não-folha), executa simulacoes contrafactuais deterministicas e estocasticas (Monte Carlo, hedged requests e atribuicao marginal de p99), estima quantis de cauda via DDSketch auto-dimensionado e detecta contensao causal pela concorrência na chegada.

## Funcionalidades

- **Parser streaming zero-DOM (buffer 64 KiB)**: leitura SAX/pull sem árvore intermediaria, aceitando NDJSON/JSON compacto, OTLP JSON (`resourceSpans`), Jaeger JSON (`data[].spans` + `processes` resolvido mesmo após os spans) e Zipkin v2 JSON (`timestamp`/`duration` convertidos de microssegundos para nanossegundos). Válida pares substitutos UTF-16 (rejeitando surrogates orfaos), verifica `ERANGE` em inteiros e conversoes de unidade, e escapa corretamente `\r`, `\t` e caracteres de controle `< 0x20` na saída JSON.
- **DAG causal por poset de intervalos (Hasse)**: substitui agrupamento por ondas por grafo de precedencia reduzido transitivamente entre irmaos (`end(a) <= start(b) + eps`). Preserva cadeias sequenciais em paralelo com spans longos (ex.: `A=[0,100], B=[10,30], C=[35,60]` reduz para `60ms` ao zerar `A`). Separa `EdgeKind::LaunchOffset` (imutavel por regras no pai) de `EdgeKind::SelfGap`, aplica regras no pai proporcionalmente ao self-time total (soma exata via largest-remainder) e calcula efeito sombra também para o self-time de nos não-folha.
- **Simulador contrafactual e Tail at Scale**: suporta regras deterministicas (`*=`, `-=`, `+=`, `=`), `@cap=DUR`, `@scale_tail(pXX,fator)`, `~lognormal(p50=DUR,p99=DUR)` (Monte Carlo deterministico com `--mc-runs K --seed S`) e hedged requests (`@hedge=p95` ou `@hedge=25ms`), reportando ganho de p99 contra percentual extra de carga (QPS overhead).
- **Atribuicao marginal de p99 (`--attribution`)**: isola cada `service:operation`, recomputa a distribuição com a operação zerada e reduzida em 10% descontando efeito sombra e ranqueia pelo impacto real no p99.
- **DDSketch auto-dimensionado**: calcula o número de slots dinamicamente para qualquer `alpha` cobrindo `[1ns, 10^17ns]` sem overflow silencioso (ex.: `alpha=0.001` usa mais de 19 mil slots; `alpha=0.01` usa 1959 slots), com merge associativo entre `std::jthread`.
- **Detector de contensao causal na chegada**: sweep-line O(N log N) com desempate `-1` antes de `+1`, computando concorrência exata na chegada `C_arrival(t_start)` (imune ao paradoxo de inspecao) ao lado de `C_avg`. Reporta correlacao de Spearman, t-statistic, p-valor bilateral exato (função beta incompleta regularizada) e regressão piecewise linear para identificar o joelho de saturação `C*`.
- **Flame-Critical-Path SVG**: exporta SVG único com caminho crítico, contorno de limitantes por efeito sombra, overlay what-if, tooltips e propagação de `--eps`.

## Compilação e testes

Requer `g++` com suporte a C++20 e `make`. Compila com `-std=c++20 -O3 -Wall -Wextra -pthread -lm` sem warnings.

```bash
make
make test
```

A suite `tests/test_whatif.cpp` contem 38 testes unitários e adversariais cobrindo parser streaming cross-boundary (64 KiB), Jaeger/Zipkin/OTLP/NDJSON, surrogates UTF-16 malformados, `ERANGE`, escape de caracteres de controle, regressão causal `A,B,C -> 60ms`, `parent-=20ms` com múltiplos gaps, imutabilidade de `LaunchOffset`, efeito sombra em nos não-folha, Monte Carlo deterministico, hedged requests, atribuicao marginal de p99, DDSketch com `alpha=0.001` sem overflow e teste anti-vies do paradoxo de inspecao versus fila M/M/1 real.

## Benchmark embutido

Execução de `./build/trace-whatif --bench 100000` (100.000 spans / 10.000 traces sinteticos, regras `db:query*=0.5,search:find@cap=40ms`, `-O3`):

- 1 thread: `119.95 ms` (`833.68 k spans/s`)
- 4 threads: `77.70 ms` (`1287.02 k spans/s`)
- Speedup: `1.54x`
- p50 / p99: `53.25ms / 173.31ms -> 47.23ms / 118.52ms`
- Deterministico (1 vs 4 threads): `YES`

## Uso

```bash
./build/trace-whatif \
  --input examples/sample_traces.ndjson \
  --what-if "db:query@hedge=p50,auth:verify-=20ms" \
  --mc-runs 5 \
  --seed 42 \
  --eps 1ms \
  --attribution \
  --contention \
  --svg report.svg
```

Comparação de coortes em JSON e benchmark:

```bash
./build/trace-whatif --baseline base.ndjson --canary canary.ndjson --threads 4 --json
./build/trace-whatif --bench 100000 --json
```

Opcoes principais:

- `--input <arquivo>`: entrada NDJSON, OTLP JSON, Jaeger JSON ou Zipkin v2.
- `--baseline <arquivo> --canary <arquivo>`: comparação entre coortes.
- `--what-if <regras>`: `*=`, `-=`, `+=`, `=`, `@cap=DUR`, `@scale_tail(pXX,fator)`, `~lognormal(p50=DUR,p99=DUR)`, `@hedge=pXX|DUR`.
- `--mc-runs <K>` e `--seed <S>`: repeticoes e semente deterministica para regras estocasticas.
- `--threads <N>`: worker threads (`0` = automático).
- `--eps <dur>`: tolerancia de sobreposicao para ordenacao sequencial entre irmaos.
- `--attribution`: atribuicao marginal de p99 por `service:operation`.
- `--contention`: analise causal de contensao (`C_arrival`, Spearman, p-valor, `C*`).
- `--bench <N>`: benchmark sintético com `N` spans (1 vs 4 threads).
- `--svg <saida.svg>`: grava o SVG do trace selecionado (ou do mais lento).
- `--trace-id <id>`: seleciona o trace exibido no relatorio de efeito sombra e no SVG.
- `--json`: emite saída estruturada em JSON.

## Licença

Apache License 2.0 — Copyright (c) 2026 Carlos (C12V). Consulte [LICENSE](LICENSE) e [NOTICE](NOTICE).
