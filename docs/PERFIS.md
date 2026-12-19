# Perfis de compilação e seleção inteligente

Este guia descreve os perfis versionados em `profiles/compilation-profiles.json` e o seletor `utils/obf_profile.py`.

## Componentes disponíveis no código

| Objetivo | Implementação existente | Observação |
|---|---|---|
| Proteção de constantes | `constenc` | Materializa constantes inteiras e float suportadas com valores equivalentes em runtime. |
| Substituição de instruções | `substitution` | Reescreve operações aritméticas/lógicas elegíveis. |
| Particionamento de CFG | `split` | Divide blocos básicos; não cria funções auxiliares. |
| Diversificação da VM | `vm` | Já oferece variantes de handlers, ISA aleatória, pool de engines, engines metamórficas e engine por função. |
| Seleção de funções | `-obf-include` + `obf_profile.py` | Novo allow-list de nomes de ligação exatos, calculado a partir de métricas do LLVM. |

**Importante:** o pass `split` não é Function Partitioning no sentido de outlining. Dividir uma função em várias funções auxiliares exige mover blocos e valores entre funções, reconstruir PHIs/SSA, tratar recursão, exceções, variádicos, atributos, linkage e endereços de função. Esse pass não é anunciado como implementado nesta versão.

## Perfis

| Perfil | Uso | Seleção máxima |
|---|---|---:|
| `fast` | Menor custo de build e runtime | 160 funções |
| `balanced` | Ponto de partida recomendado | 100 funções |
| `hardened` | Funções complexas e selecionadas | 64 funções |
| `vm-diverse` | VM em um grupo pequeno de funções críticas | 24 funções |

Os limites são tetos de seleção, não metas. Uma função só entra se ultrapassar a pontuação mínima e passar pelos filtros do perfil.

## Fluxo de compilação

### 1. Gerar métricas do LLVM IR

Gere o IR da mesma unidade de tradução que será compilada:

```bash
clang++ -O1 -emit-llvm -S src.cpp -o build/src.ll
opt -passes=obf-metrics -disable-output build/src.ll > build/src.metrics.jsonl
```

### 2. Gerar argumentos para Linux/macOS

```bash
python utils/obf_profile.py --profiles
python utils/obf_profile.py --profile balanced --metrics build/src.metrics.jsonl
```

A saída contém os argumentos `-mllvm` para a compilação com Clang. Em Bash:

```bash
PROFILE_FLAGS=$(python utils/obf_profile.py --profile balanced --metrics build/src.metrics.jsonl)
eval "clang++ -O2 $PROFILE_FLAGS -c src.cpp -o build/src.o"
```

Revise a saída antes de executar comandos gerados em pipelines automatizados.

### 3. Gerar argumentos para Windows PowerShell

```powershell
python utils/obf_profile.py --profile balanced --metrics build/src.metrics.jsonl --format powershell | Invoke-Expression
clang++ -O2 @ObfProfileArgs -c src.cpp -o build/src.obj
```

Para inspecionar a seleção sem executar o compilador:

```powershell
python utils/obf_profile.py --profile vm-diverse --metrics build/src.metrics.jsonl --format json
```

## Como a seleção funciona

O seletor é determinístico. Ele lê JSON Lines do pass `obf-metrics` e calcula uma pontuação ponderada com:

- quantidade de instruções;
- blocos básicos;
- complexidade ciclomática aproximada;
- branches;
- chamadas;
- loads e stores;
- switches.

Os valores são normalizados por limites definidos no arquivo de perfis. Depois, o seletor:

1. remove funções geradas pelo compilador e pelo xOLLVM;
2. remove funções vazias, minúsculas ou acima dos limites do perfil;
3. exclui funções com `invoke` e `callbr` por padrão, reduzindo o risco em regiões EH;
4. aplica a pontuação mínima;
5. ordena por pontuação decrescente e nome como desempate;
6. limita a quantidade de funções;
7. emite `-obf-include` com nomes de ligação exatos.

O `-obf-include` afeta somente o `-obf-default`. Anotações explícitas `obf:` continuam sendo respeitadas; `noobf` e `obf: none` continuam sendo opt-out. `-obf-all` mantém sua semântica de substituição global e não é combinado com o seletor.

## Personalização

Edite `profiles/compilation-profiles.json` para ajustar:

- `default_spec`: conjunto de passes e parâmetros;
- `budget_multiplier` e `budget_max`: orçamento de crescimento do IR;
- `max_function_insts` e `max_function_blocks`: limites de segurança;
- `max_selected`: máximo de funções selecionadas;
- `min_score`: pontuação mínima;
- `weights` e `normalizers`: modelo de pontuação.

Use sementes fixas (`-obf-seed`) em builds reproduzíveis. O seletor escolhe funções a partir das métricas da unidade de tradução; não mede sensibilidade de dados, exposição de API ou criticidade de negócio. Revise o relatório antes de usar em release.

## Teste

```bash
python utils/obf_profile.py --self-test
```

O workflow `.github/workflows/validate-harness.yml` executa esse teste. Ele valida a lógica do seletor Python, não a compilação do LLVM nem a semântica dos passes gerados.
