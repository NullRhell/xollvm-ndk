# Basic Block Duplication

O pass `bbdup` implementa uma primeira forma conservadora de duplicação de blocos básicos, inspirada nas técnicas de block duplication do Polaris. Ele não tenta clonar blocos arbitrários: só considera blocos com branch direto, sem PHIs próprios e com um conjunto restrito de operações inteiras.

## Uso

Por função:

```cpp
__attribute__((annotate("obf: bbdup(prob=25,maxSites=4)")))
uint32_t calculate(uint32_t a, uint32_t b, uint32_t c) {
    uint32_t value = a + b;
    if (a & 1u)
        value += c;
    else
        value ^= c;
    if (b & 1u)
        return value + b;
    return value ^ c;
}
```

Globalmente:

```text
-mllvm -obf-default=bbdup(prob=25,maxSites=4)
```

| Parâmetro | Padrão | Limites | Descrição |
|---|---:|---:|---|
| `prob` | 25 | 0–100 | Chance de duplicar cada bloco elegível. |
| `maxSites` | 4 | 0–10000 | Máximo de blocos duplicados por função; 0 = sem limite explícito. |

## Transformação

1. Localiza um bloco com ao menos dois predecessores distintos.
2. Exige que o bloco termine em `br` e não contenha PHIs.
3. Aceita somente operações inteiras puras e loads inteiros simples, não voláteis e não atômicos.
4. Rejeita chamadas, stores, atomics, EH, loops próprios, arestas duplicadas e usos fora do bloco ou dos PHIs dos sucessores.
5. Clona o bloco e remapeia as referências SSA locais.
6. Adiciona aos PHIs dos sucessores as entradas correspondentes à cópia.
7. Redireciona uma única aresta de um predecessor para o bloco clonado.

As atualizações de PHI são validadas antes da mutação, para evitar alterações parciais caso uma entrada não possa ser mapeada.

## Limitações intencionais

- Não duplica blocos que contenham PHIs.
- Não lida com self-loops, `invoke`, `callbr`, `indirectbr` ou EH.
- Não clona chamadas, stores, atomics, acessos volatile, operações de memória complexas ou instruções com efeitos colaterais.
- Não permite que resultados do bloco sejam usados por blocos arbitrários; somente por instruções locais, pelo terminador ou por PHIs nos sucessores diretos.
- Não é um port integral do algoritmo do Polaris.

## Ordem no pipeline

Executa depois de `split` e antes de `bcf`, `flattening` e `fpart`. Essa ordem preserva a estrutura de predecessores antes das transformações mais invasivas de CFG.

## Validação pendente

O caso `rt_bbdup_diamond` cria um fluxo de decisão com bloco de junção e um gate que procura o bloco clonado. Ainda é necessário executar o harness de equivalência/runtime e o verificador LLVM no build LLVM 21.1.8/NDK r30/AArch64. A presença do gate não substitui a validação de semântica.
