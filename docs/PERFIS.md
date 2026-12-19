# Perfis de compilação e seleção inteligente

Os perfis são definidos em profiles/compilation-profiles.json. O seletor utils/obf_profile.py lê métricas produzidas por opt -passes=obf-metrics e gera flags para aplicar uma política a funções selecionadas.

## 1. Recursos usados pelos perfis

| Objetivo | ID | O que faz |
|---|---|---|
| Proteção de constantes | constenc | Ofusca materializações numéricas elegíveis. |
| Substituição de instruções | substitution | Reescreve operações suportadas. |
| VM diversificada | vm | Varia handlers, ISA e engines conforme a configuração. |
| Divisão de CFG | split | Divide blocos básicos dentro da função. |
| Function Partitioning | fpart | Usa CodeExtractor para extrair um loop natural para uma função auxiliar. |
| Seleção individual | -obf-include | Limita obf-default a nomes de ligação exatos. |

**Não confunda:** split não cria funções. fpart cria uma função auxiliar e é aplicado separadamente a cada função configurada.

## 2. Perfis disponíveis

| Perfil | Objetivo | Limite superior de seleção |
|---|---|---:|
| basic | Proteção leve e baixo overhead | 160 funções |
| fast | Menor custo de compilação e código | 160 funções |
| balanced | Equilíbrio entre custo e cobertura; inclui fpart | 100 funções |
| hardened | Mais transformações; inclui fpart | 64 funções |
| strong | Proteção reforçada com BCF, flattening e passes indiretos | 64 funções |
| vm-diverse | VM diversificada em um conjunto pequeno | 24 funções |
| maximum | VM diversificada e proteção agressiva em poucas funções | 16 funções |

Os valores são tetos, não metas garantidas. Cada função ainda precisa passar pelos filtros e alcançar a pontuação mínima.

## 3. Gerar métricas

Gere LLVM IR para cada unidade de tradução que deseja analisar:

~~~bash
clang++ -O1 -emit-llvm -S src.cpp -o build/src.ll
opt -passes=obf-metrics -disable-output build/src.ll > build/src.metrics.jsonl
~~~

As métricas são específicas de cada arquivo/objeto. Em projetos com vários arquivos, repita o processo por unidade de tradução.

## 4. Gerar flags para Linux

~~~bash
python utils/obf_profile.py --profiles
python utils/obf_profile.py --profile balanced --metrics build/src.metrics.jsonl
python utils/obf_profile.py --profile strong --metrics build/src.metrics.jsonl
python utils/obf_profile.py --profile maximum --metrics build/src.metrics.jsonl
~~~

Para inspecionar a seleção como JSON:

~~~bash
python utils/obf_profile.py --profile hardened --metrics build/src.metrics.jsonl --format json
~~~

A saída shell contém pares de flags -mllvm. Revise as funções selecionadas antes de usar em release.

## 5. PowerShell

~~~powershell
python utils/obf_profile.py --profile balanced --metrics build/src.metrics.jsonl --format powershell
~~~

Use a saída para inspeção e cópia dos argumentos. Não execute automaticamente texto vindo de métricas sem revisar o comando.

## 6. Como o seletor pontua as funções

A pontuação determinística usa:
- número de instruções e blocos básicos;
- complexidade ciclomática aproximada;
- branches e switches;
- chamadas;
- loads e stores.

Depois, o seletor exclui funções geradas, funções vazias, funções acima dos limites e, por padrão, funções que contêm invoke ou callbr. A seleção é ordenada por score e nome, com limite máximo por perfil.

O seletor mede complexidade estrutural. Ele não identifica funções que tratam dados sensíveis, endpoints críticos ou rotinas importantes para o negócio. Revise o resultado manualmente.

## 7. Function Partitioning nos perfis

balanced e hardened incluem fpart. A configuração é anexada à política da função selecionada; limites e elegibilidade são avaliados separadamente para cada função.

O passe atual extrai no máximo um loop natural por função. Exige preheader e latch e aplica minBlocks, maxBlocks, minInsts e maxInsts. Regiões de EH, varargs, alloca, musttail, callbr e indirectbr são rejeitadas. O helper criado recebe noinline.

Exemplo:

~~~cpp
__attribute__((annotate(
  "obf: constenc(prob=60),fpart(minBlocks=2,minInsts=8,maxBlocks=24,maxInsts=180)"
)))
int rotina_critica(int n) {
    int result = 0;
    for (int i = 0; i < n; ++i)
        result += (i * 13) ^ (n - i);
    return result;
}
~~~

A transformação não é garantida: loops sem preheader/latch, fora dos limites ou com instruções rejeitadas permanecem na função original. A extração não substitui testes diferenciais de semântica e ABI.

## 8. Personalização

Edite o JSON para ajustar:
- default_spec: passes e parâmetros;
- budget_multiplier e budget_max: orçamento de crescimento;
- max_function_insts e max_function_blocks: limites de tamanho;
- max_selected e min_score: cobertura e limiar;
- weights e normalizers: pesos e escalas do score.

Use sementes fixas para builds reproduzíveis e mantenha um arquivo de perfil versionado por configuração de release.

## 9. Testar o seletor

~~~bash
python utils/obf_profile.py --self-test
~~~

O teste Python verifica cálculo, ordenação, limites e filtros. A validação de fpart é executada pelo workflow LLVM 21.1.8; autotestes Python não demonstram que a transformação do LLVM IR está correta.


## 10. Diferença entre strong e maximum

`strong` usa transformações de fluxo de controle e indirecionamento, sem ativar VM. `maximum` usa VM diversificada e não combina `flattening` nem `indbr`, que são incompatíveis com a virtualização no pipeline atual. `maximum` deve ser aplicado somente a poucas funções críticas e exige testes de desempenho, estabilidade e tamanho do binário no dispositivo-alvo.

Os perfis são políticas de seleção, não garantias de proteção. A pontuação estrutural não conhece a criticidade semântica da função; revise a allow-list gerada. O projeto ainda não oferece uma verificação Anti-Tamper completa: watermark identifica o binário, mas não verifica sua integridade em runtime.
