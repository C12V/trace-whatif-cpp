# trace-whatif-cpp

Motor contrafactual em C++20 para traces distribuidos (OTLP JSON e NDJSON), sem dependencias externas. Reconstroi o DAG assincrono de cada requisicao, calcula caminho critico com teto de economia por efeito sombra, estima quantis de cauda via DDSketch mesclavel em paralelo (`std::jthread`), detecta contensao oculta inter-traces e exporta visualizacao Flame-Critical-Path em SVG.

## Funcionalidades

- **Parser streaming JSON/NDJSON**: aceita spans compactos (`trace_id`, `span_id`, `parent_id`, `service`, `operation`, `start_ns`, `end_ns`, `links`) e OTLP JSON (`resourceSpans -> scopeSpans -> spans`).
- **DAG assincrono com sanitizacao**: corrige clock skew negativo preservando hierarquia, separa filhos sequenciais (mantendo self-time gap) de ondas paralelas com barreira de sync-join (`max(end)`) e aceita `links`/`follows_from` com rejeicao automatica de ciclos.
- **Caminho critico e efeito sombra**: passo topologico forward/backward em O(V+E) com calculo de slack e teto real de economia (`max_saving_ns`) antes que um ramo irmao paralelo vire o novo gargalo.
- **DDSketch denso (2048 slots)**: cobre de 1ns a 10^17ns com erro relativo alpha = 0.01, bucket zero dedicado (clamp de negativos contabilizado) e merge O(B) entre threads.
- **Contrafactual paralelo e Baseline vs Canary**: aplica regras como `db:query*=0.5,auth:verify-=20ms,cache:miss=0` (com clamp >= 0), recomputa todos os traces em `std::jthread` e compara distribuicoes p50/p95/p99/p99.9 por servico e por coorte.
- **Detector de contensao inter-traces**: sweep-line O(N log N) com desempate `-1` antes de `+1`, integral de concorrencia ponderada no tempo, correlacao de Spearman com mid-ranks e inclinacao OLS `d(latencia)/dC`.
- **Flame-Critical-Path SVG**: arquivo unico com destaque do caminho critico, contorno de ramos limitantes por efeito sombra, comparacao visual com overlay what-if e tooltips.

## Compilacao e testes

Requer apenas `g++` com suporte a C++20 e `make`.

```bash
make
make test
```

## Uso

```bash
./build/trace-whatif \
  --input examples/sample_traces.ndjson \
  --what-if "db:query*=0.5,auth:verify-=20ms,cache:miss=0" \
  --contention \
  --svg report.svg
```

Comparando dois arquivos como coortes:

```bash
./build/trace-whatif --baseline base.ndjson --canary canary.ndjson --threads 4 --json
```

Opcoes principais:

- `--input <arquivo>`: entrada NDJSON ou OTLP JSON.
- `--baseline <arquivo> --canary <arquivo>`: comparacao entre coortes separadas.
- `--what-if <regras>`: lista separada por virgula (`*=`, `-=`, `+=`, `=`). Aceita curingas `*` e `?` em servico/operacao.
- `--threads <N>`: numero de threads (`0` = automatico).
- `--eps <dur>`: tolerancia para considerar irmaos sequenciais em vez de sobrepostos.
- `--contention`: executa sweep-line inter-traces.
- `--svg <saida.svg>`: grava o SVG do trace selecionado (ou o mais lento).
- `--trace-id <id>`: fixa o trace exibido no relatorio de efeito sombra e no SVG.
- `--json`: imprime resumo em JSON.

## Licenca

MIT - 2026 Carlos.
